#!/bin/bash
# Run one case of session_cluster once across three nodes of the Slurm
# allocation and append its output to LOG. Same interface and output as
# run_cluster.sh:
#
#   run_cluster_nodes.sh BIN OUTDIR CASE RUN LOG
#
# Placement: root and coordinator on the node this script runs on (the first
# node of the allocation), the engines on the second node, the spares on the
# third. Every token (engine to coordinator) and every snapshot (engine to
# spare) crosses the network.
#
# Across nodes a file written on one node can appear late on another (langX:
# about 30 s), so the runner waits only on markers written on its own node:
# root and coordinator are local, and the coordinator finds the engines and
# spares through AGAS. Remote processes start through srun --overlap and pick
# their port on their own node. Failures go through one signal helper per
# engine, started before the run, so a signal costs a write to a pipe and not
# a new srun. The time written to fault.ns is taken just before that write.
#
# Environment: as run_cluster.sh (MODEL, SESSIONS, REF, ENGINES, SPARES,
# HPX_THREADS, COMPUTE, STOP_MS, CALL_LIMIT_S, COORD_TIMEOUT_S). The nodes are
# assumed to have the same core layout. Follows
# experiments/02_stateful_stencil/run_stage2_nodes.sh.

set -u
BIN=$1 OUT=$2 CASE=$3 RUN=$4 LOG=$5
HERE=$(dirname "$0")
ENGINES=${ENGINES:-2}
SPARES=${SPARES:-2}
HPX_THREADS=${HPX_THREADS:-3}
COMPUTE=${COMPUTE:-6}

D=$OUT/${CASE}_run$RUN
rm -rf "$D"; mkdir -p "$D"

H0=$(hostname)
mapfile -t OTHERS < <(scontrol show hostnames "$SLURM_JOB_NODELIST" | grep -vx "${H0%%.*}")
if [ "${#OTHERS[@]}" -lt 2 ]; then
  echo "RESULT case=$CASE run=$RUN exit=need_3_nodes" >> "$LOG"; exit 1
fi
NE=${OTHERS[0]}   # engines
NS=${OTHERS[1]}   # spares

# Cores, from this node's layout: engines on one node, spares on another, root
# and coordinator here.
place() { lscpu -p=CPU,CORE,SOCKET,NODE | python3 "$HERE/place_cores.py" "$@"; }
SIZE=$((HPX_THREADS + COMPUTE - 1))
no_cores() { echo "RESULT case=$CASE run=$RUN exit=no_cores" >> "$LOG"; exit 1; }
C=$(place $(for _ in $(seq "$ENGINES"); do echo $SIZE; done)) || no_cores
mapfile -t ECPU <<< "$C"
C=$(place $(for _ in $(seq "$SPARES"); do echo $SIZE; done)) || no_cores
mapfile -t SCPU <<< "$C"
C=$(place "$HPX_THREADS" "$HPX_THREADS") || no_cores
mapfile -t LCPU <<< "$C"   # coordinator, root

port() { python3 -c 'import socket; s=socket.socket(); s.bind(("",0)); print(s.getsockname()[1])'; }
RP=
ARGS=(--r-dir "$D" --r-case "$CASE" --r-run "$RUN" --r-engines "$ENGINES"
  --r-spares "$SPARES" --r-model "$MODEL" --r-sessions "$SESSIONS" --r-ref "$REF"
  --r-call-limit-s "${CALL_LIMIT_S:-60}"
  --hpx:bind=none --hpx:ignore-batch-env --hpx:threads="$HPX_THREADS")
LOCAL=()    # local process ids
declare -A RPID RNODE RROLE RIDX RCPU AFD APID

# A local process, started again until its ready file appears (a port picked
# as free can be taken before it is bound).
start_ready() {   # start_ready <name> <ready file> <role> <cpus> [options]
  local name=$1 rf=$2 role=$3 cpus=$4 p
  shift 4
  for _ in 1 2 3; do
    p=$(port)
    [ "$role" = root ] && RP=$p
    "$BIN" --r-role "$role" --r-index 0 --r-cpus "$cpus" --hpx:agas="$H0:$RP" \
      --hpx:hpx="$H0:$p" "${ARGS[@]}" "$@" > "$D/$name.log" 2>&1 &
    LAST=$!
    LOCAL+=($LAST)
    for _ in $(seq 6000); do
      [ -f "$rf" ] && return 0
      kill -0 "$LAST" 2>/dev/null || break
      sleep 0.05
    done
    [ -f "$rf" ] && return 0
    kill -9 "$LAST" 2>/dev/null
  done
  return 1
}

# A remote process; the port is picked on the node that binds it. The step
# gets every CPU of the node, because the program sets its own core list.
rstart() {   # rstart <name>
  local n=$1
  srun --overlap --nodes=1 --ntasks=1 --nodelist="${RNODE[$n]}" \
    --cpus-per-task="${SLURM_CPUS_ON_NODE:-1}" --cpu-bind=none --export=ALL \
    bash -c 'P=$(python3 -c "import socket; s=socket.socket(); s.bind((\"\",0)); print(s.getsockname()[1])"); exec "$0" "$@" --hpx:hpx=$(hostname):$P' \
    "$BIN" --r-role "${RROLE[$n]}" --r-index "${RIDX[$n]}" --r-cpus "${RCPU[$n]}" \
    --hpx:agas="$H0:$RP" "${ARGS[@]}" > "$D/$n.log" 2>&1 &
  RPID[$n]=$!
}

# One signal helper per engine. It prints "ready", then signals its engine
# each time a signal name arrives on its input. Its own command line does not
# hold the pattern it signals.
agent() {   # agent <engine index>
  local n=engine$1 fd
  mkfifo "$D/$n.sigin"
  exec {fd}<>"$D/$n.sigin"
  srun --overlap --nodes=1 --ntasks=1 --nodelist="$NE" \
    bash -c 'echo ready; while read s; do pkill -"$s" -f "r-role engine --r-index $0 --r-cpus"; echo "$s $(date +%s%N)"; done' "$1" \
    < "$D/$n.sigin" > "$D/$n.sigout" 2>&1 &
  AFD[$n]=$fd
  APID[$n]=$!
}
asig() { echo "$2" >&"${AFD[$1]}"; }   # asig <engine name> <signal>

finish() {   # finish <exit>
  {
    grep -hE '^(===|TURN|SAVE|MOVE|CASE|RECOVER|TRIAL)' "$D"/*.log
    grep -HE '^(DIFF|PROBLEM|ERROR)|hpx::|what\(\)|terminate' "$D"/*.log | sed "s#^$OUT/#LOGLINE #" | cut -c1-400
    # From the time in fault.ns to the helper's signal, including any clock
    # offset between the two nodes.
    T=$(cat "$D/fault.ns" 2>/dev/null)
    for n in "${!AFD[@]}"; do
      S=$(awk 'NF == 2 {print $2; exit}' "$D/$n.sigout" 2>/dev/null)
      [ -n "$T" ] && [ -n "$S" ] && echo "SIGNAL case=$CASE run=$RUN engine=$n lag_ms=$(awk "BEGIN{printf \"%.1f\", ($S - $T) / 1e6}")"
    done
    echo "RESULT case=$CASE run=$RUN exit=$1"
  } >> "$LOG"
  kill -9 "${LOCAL[@]}" 2>/dev/null
  for n in "${!AFD[@]}"; do fd=${AFD[$n]}; exec {fd}>&-; kill -TERM "${APID[$n]}" 2>/dev/null; done
  for n in "${!RPID[@]}"; do kill -TERM "${RPID[$n]}" 2>/dev/null; done
  sleep 1
  for node in "$NE" "$NS"; do
    srun --overlap --nodes=1 --ntasks=1 --nodelist="$node" pkill -9 -f "r-dir $D " 2>/dev/null
  done
  for n in "${!RPID[@]}"; do kill -9 "${RPID[$n]}" 2>/dev/null; done
  wait 2>/dev/null
  [ "$1" = 0 ]
  exit
}

echo "=== placement: root and coordinator on ${H0%%.*}, engines on $NE, spares on $NS" > "$D/placement.log"

start_ready root "$D/root.ready" root "${LCPU[1]}" --hpx:expect-connecting-localities \
  || finish root_not_ready

for i in $(seq 0 $((ENGINES - 1))); do
  n=engine$i; RNODE[$n]=$NE; RROLE[$n]=engine; RIDX[$n]=$i; RCPU[$n]=${ECPU[$i]}
  rstart $n
done
for j in $(seq 0 $((SPARES - 1))); do
  n=spare$j; RNODE[$n]=$NS; RROLE[$n]=spare; RIDX[$n]=$j; RCPU[$n]=${SCPU[$j]}
  rstart $n
done
# A remote process that exits within seconds lost its port; start it again.
sleep 5
for n in "${!RPID[@]}"; do
  for _ in 1 2; do
    kill -0 "${RPID[$n]}" 2>/dev/null && break
    echo "=== restart $n" >> "$D/placement.log"
    rstart $n
    sleep 5
  done
  kill -0 "${RPID[$n]}" 2>/dev/null || finish "${n}_not_ready"
done

for i in $(seq 0 $((ENGINES - 1))); do agent "$i"; done
for n in "${!AFD[@]}"; do
  for _ in $(seq 600); do grep -q ready "$D/$n.sigout" 2>/dev/null && break; sleep 0.05; done
  grep -q ready "$D/$n.sigout" 2>/dev/null || finish "${n}_signal_helper_not_ready"
done

# The coordinator waits for the engines through AGAS while they load the model.
start_ready coord "$D/coord.started" coord "${LCPU[0]}" || finish coord_not_ready
COORD=$LAST

marker() {
  for _ in $(seq 120000); do   # 10 min, polled every 5 ms
    [ -f "$D/$1" ] && return 0
    kill -0 "$COORD" 2>/dev/null || return 1
    sleep 0.005
  done
  return 1
}
signal() { local sig=$1; shift; date +%s%N > "$D/fault.ns"; for n in "$@"; do asig "$n" "$sig"; done; }

case $CASE in
  F1_*) marker idle && { signal KILL engine0; touch "$D/go.on"; } ;;
  F2_*) marker mid.turn && signal KILL engine0 ;;
  F3_*) marker mid.turn && { signal STOP engine0; marker fenced; asig engine0 CONT; } ;;
  F4_*) marker mid.turn && { signal STOP engine0
          sleep "$(awk "BEGIN{print ${STOP_MS:-200}/1000}")"; asig engine0 CONT; } ;;
  # Engine 0 stalls 10 s in that snapshot, after the export; 1 s in, it is
  # inside the stall.
  F6_*) marker snapshot.started && { sleep 1; signal KILL engine0; } ;;
  F7_*) marker mid.turn && signal KILL engine0 engine1 ;;
esac

for _ in $(seq "${COORD_TIMEOUT_S:-300}"); do
  for _ in 1 2 3 4 5; do kill -0 "$COORD" 2>/dev/null || break 2; sleep 0.2; done
done
if kill -0 "$COORD" 2>/dev/null; then finish hung; fi
wait "$COORD"; finish $?
