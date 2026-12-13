#!/bin/bash
# Run one case of session_cluster once on this host and append its output to
# LOG.
#
#   run_cluster.sh BIN OUTDIR CASE RUN LOG
#
# CASE: stay, snapshot or move (step 4), or <failure>_<method> (step 5).
# Environment: MODEL, SESSIONS, REF (directory with reference.txt); optional
# ENGINES (2), SPARES (2), HPX_THREADS (3 per process), COMPUTE (6 compute
# threads per engine, one of them an HPX worker), STOP_MS (200, F4),
# CALL_LIMIT_S (60, the longest wait for one call to an engine), COORD_TIMEOUT_S
# (300, the whole run).
#
# Starts root, engines, spares and the coordinator, each on its own cores;
# injects the failure of the case; waits for the coordinator; ends the rest. Every wait is bounded. Follows
# experiments/02_stateful_stencil/run_stage2.sh.

set -u
BIN=$1 OUT=$2 CASE=$3 RUN=$4 LOG=$5
HERE=$(dirname "$0")
ENGINES=${ENGINES:-2}
SPARES=${SPARES:-2}
HPX_THREADS=${HPX_THREADS:-3}
COMPUTE=${COMPUTE:-6}
H=localhost

D=$OUT/${CASE}_run$RUN
rm -rf "$D"; mkdir -p "$D"

# Cores: engines and spares, then the coordinator, then root.
SIZES=()
for _ in $(seq $((ENGINES + SPARES))); do SIZES+=($((HPX_THREADS + COMPUTE - 1))); done
SIZES+=("$HPX_THREADS" "$HPX_THREADS")
CORES=$(lscpu -p=CPU,CORE,SOCKET,NODE | python3 "$HERE/place_cores.py" "${SIZES[@]}") \
  || { echo "RESULT case=$CASE run=$RUN exit=no_cores" >> "$LOG"; exit 1; }
mapfile -t CPUS <<< "$CORES"

port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
PIDS=()
RP=
ARGS=(--r-dir "$D" --r-case "$CASE" --r-run "$RUN" --r-engines "$ENGINES"
  --r-spares "$SPARES" --r-model "$MODEL" --r-sessions "$SESSIONS" --r-ref "$REF"
  --r-call-limit-s "${CALL_LIMIT_S:-60}"
  --hpx:bind=none --hpx:ignore-batch-env --hpx:threads="$HPX_THREADS")

start() {   # start <name> <role> <index> <cpus> [options]; sets LAST
  local name=$1 role=$2 i=$3 cpus=$4 p
  shift 4
  p=$(port)
  [ "$role" = root ] && RP=$p   # a new one if root has to start again
  "$BIN" --r-role "$role" --r-index "$i" --r-cpus "$cpus" --hpx:agas=$H:$RP \
    --hpx:hpx=$H:$p "${ARGS[@]}" "$@" > "$D/$name.log" 2>&1 &
  LAST=$!
  PIDS+=($LAST)
}

# A port picked as free can be taken before the process binds it, so a process
# that exits before it is ready is started again, up to three times.
start_ready() {   # start_ready <name> <ready file> <start arguments>
  local name=$1 rf=$2
  shift 2
  for _ in 1 2 3; do
    start "$name" "$@"
    for _ in $(seq 6000); do   # 300 s: a large model can load slowly
      [ -f "$rf" ] && return 0
      kill -0 "$LAST" 2>/dev/null || break
      sleep 0.05
    done
    [ -f "$rf" ] && return 0
    kill -9 "$LAST" 2>/dev/null
  done
  return 1
}

finish() {   # finish <exit>
  {
    grep -hE '^(===|TURN|SAVE|MOVE|CASE|RECOVER|TRIAL)' "$D"/*.log
    grep -HE '^(DIFF|PROBLEM|ERROR)|hpx::|what\(\)|terminate' "$D"/*.log | sed "s#^$OUT/#LOGLINE #" | cut -c1-400
    echo "RESULT case=$CASE run=$RUN exit=$1"
  } >> "$LOG"
  kill -9 "${PIDS[@]}" 2>/dev/null
  wait 2>/dev/null
  [ "$1" = 0 ]
  exit
}

# The coordinator says with a marker when the failure is due. The time goes to
# fault.ns just before the signal; the coordinator only measures with it.
marker() {
  for _ in $(seq 24000); do
    [ -f "$D/$1" ] && return 0
    kill -0 "$COORD" 2>/dev/null || return 1
    sleep 0.005
  done
  return 1
}
signal() { local sig=$1; shift; date +%s%N > "$D/fault.ns"; kill "-$sig" "$@"; }

inject() {
  case $CASE in
    F1_*) marker idle && { signal KILL "${EP[0]}"; touch "$D/go.on"; } ;;
    F2_*) marker mid.turn && signal KILL "${EP[0]}" ;;
    F3_*) marker mid.turn && { signal STOP "${EP[0]}"; marker fenced; kill -CONT "${EP[0]}"; } ;;
    F4_*) marker mid.turn && { signal STOP "${EP[0]}"
            sleep "$(awk "BEGIN{print ${STOP_MS:-200}/1000}")"; kill -CONT "${EP[0]}"; } ;;
    F6_*) marker snapshotting && signal KILL "${EP[0]}" ;;
    F7_*) marker mid.turn && signal KILL "${EP[0]}" "${EP[1]}" ;;
  esac
}

start_ready root "$D/root.ready" root 0 "${CPUS[$((ENGINES + SPARES + 1))]}" \
  --hpx:expect-connecting-localities || finish root_not_ready
EP=()   # process ids of the engines
for i in $(seq 0 $((ENGINES - 1))); do
  start_ready "engine$i" "$D/engine$i.ready" engine "$i" "${CPUS[$i]}" \
    || finish "engine${i}_not_ready"
  EP+=("$LAST")
done
for j in $(seq 0 $((SPARES - 1))); do
  start_ready "spare$j" "$D/spare$j.ready" spare "$j" "${CPUS[$((ENGINES + j))]}" \
    || finish "spare${j}_not_ready"
done
start_ready coord "$D/coord.started" coord 0 "${CPUS[$((ENGINES + SPARES))]}"   || finish coord_not_ready
COORD=$LAST
inject
for _ in $(seq "${COORD_TIMEOUT_S:-300}"); do
  for _ in 1 2 3 4 5; do kill -0 $COORD 2>/dev/null || break 2; sleep 0.2; done
done
if kill -0 $COORD 2>/dev/null; then finish hung; fi
wait $COORD; finish $?
