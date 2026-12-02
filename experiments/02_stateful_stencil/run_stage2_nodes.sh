#!/bin/bash
# Run one stage 2 scenario TRIALS times across the nodes of the current Slurm
# allocation and print its R: lines.
#
#   run_stage2_nodes.sh BIN OUTDIR SCENARIO TRIALS [extra --r-* options]
#
# The first node of the allocation (the one this script runs on) holds the
# root and the coordinator. Hosts and spares go round-robin over the other
# nodes, so with two worker nodes every boundary exchange crosses nodes.
#
# Across nodes, files written on one node can appear late on another
# (langX: about 30 s), so nothing here waits on a file written remotely:
# the coordinator finds hosts and spares through AGAS, and every marker the
# runner waits on is written by the coordinator on this node. Remote
# processes pick their port on their own node, are signalled with
# srun --overlap ... pkill, and are stopped with SIGTERM to srun (which
# forwards it) and then pkill -9 on each node. A fault marker holds the
# wall-clock time taken just before the remote signal, so detection times
# do not include srun's start-up.
#
# Follows run_stage2.sh and langX python/src/langx/island.py.

set -u
BIN=$1 OUT=$2 SCENARIO=$3 TRIALS=$4
shift 4
EXTRA="$*"
COMMON="--hpx:bind=none --hpx:ignore-batch-env --hpx:threads=4"
HOSTS=${HOSTS:-4}
SPARES=${SPARES:-2}
K=${K:-40}
FAULT_SEG=${FAULT_SEG:-3}
KILL_AFTER=${KILL_AFTER:-0.1}
STOP_MS=${STOP_MS:-200}

mapfile -t NODES < <(scontrol show hostnames "$SLURM_JOB_NODELIST")
N0=${NODES[0]}
WORKERS=("${NODES[@]:1}")
W=${#WORKERS[@]}
if [ "$W" -lt 1 ]; then echo "need at least 2 nodes"; exit 2; fi
H0=$(hostname)
node_of_host() { echo "${WORKERS[$(($1 % W))]}"; }
node_of_spare() { echo "${WORKERS[$((($1 + 1) % W))]}"; }

port() { python3 -c 'import socket; s=socket.socket(); s.bind(("",0)); print(s.getsockname()[1])'; }
wait_f() { for _ in $(seq 1200); do [ -f "$1" ] && return 0; sleep 0.05; done; return 1; }
now_ns() { date +%s%N; }

echo "=== placement: root and coordinator on $N0; workers ${WORKERS[*]}"
for i in $(seq 0 $((HOSTS - 1))); do echo "=== host$i on $(node_of_host $i)"; done
for j in $(seq 0 $((SPARES - 1))); do echo "=== spare$j on $(node_of_spare $j)"; done

for TRIAL in $(seq 1 "$TRIALS"); do
  D=$OUT/${SCENARIO}_trial$TRIAL
  rm -rf "$D"; mkdir -p "$D"
  RP=$(port)
  ARGS="--r-dir $D --r-scenario $SCENARIO --r-hosts $HOSTS --r-spares $SPARES --r-k $K --r-fault-seg $FAULT_SEG $EXTRA"
  echo "== $SCENARIO trial $TRIAL"

  # Remote start: the port is picked on the node that binds it.
  rstart() {
    local name=$1 node=$2 r=$3 i=$4
    shift 4
    srun --overlap --nodes=1 --ntasks=1 --nodelist="$node" --export=ALL \
      bash -c 'P=$(python3 -c "import socket; s=socket.socket(); s.bind((\"\",0)); print(s.getsockname()[1])"); exec "$0" "$@" --hpx:hpx=$(hostname):$P' \
      "$BIN" --r-role "$r" --r-index "$i" --hpx:agas=$H0:$RP $COMMON $ARGS "$@" \
      > "$D/$name.log" 2>&1 &
    LAST=$!
  }
  # Signal a remote role by its command line.
  rsig() {
    srun --overlap --nodes=1 --ntasks=1 --nodelist="$2" \
      pkill "-$1" -f "r-role $3 --r-index $4 --hpx"
  }

  "$BIN" --r-role root --hpx:agas=$H0:$RP --hpx:hpx=$H0:$RP \
    --hpx:expect-connecting-localities $COMMON $ARGS > "$D/root.log" 2>&1 &
  ROOT=$!
  if ! wait_f "$D/root.ready"; then echo "RESULT $SCENARIO trial $TRIAL: root did not start"; kill -9 $ROOT; continue; fi

  declare -A PID NODE ROLE IDX
  for i in $(seq 0 $((HOSTS - 1))); do
    X=()
    if [ "$SCENARIO" = F6 ] && [ "$i" = 0 ]; then
      X=(--r-snap-delay-ms 5000 --r-snap-at $((FAULT_SEG * K)))
    fi
    n=host$i; NODE[$n]=$(node_of_host $i); ROLE[$n]=host; IDX[$n]=$i
    rstart $n "${NODE[$n]}" host $i "${X[@]}"; PID[$n]=$LAST
  done
  for j in $(seq 0 $((SPARES - 1))); do
    n=spare$j; NODE[$n]=$(node_of_spare $j); ROLE[$n]=spare; IDX[$n]=$j
    rstart $n "${NODE[$n]}" spare $j; PID[$n]=$LAST
  done

  # A remote role that exits early (for example a port taken after it was
  # picked) is started again, up to twice.
  sleep 3
  for n in "${!PID[@]}"; do
    for attempt in 1 2; do
      kill -0 ${PID[$n]} 2>/dev/null && break
      echo "RESULT $SCENARIO trial $TRIAL: $n exited early, restart $attempt"
      X=()
      [ "${ROLE[$n]}" = host ] && [ "${IDX[$n]}" = 0 ] && [ "$SCENARIO" = F6 ] && \
        X=(--r-snap-delay-ms 5000 --r-snap-at $((FAULT_SEG * K)))
      rstart $n "${NODE[$n]}" "${ROLE[$n]}" "${IDX[$n]}" "${X[@]}"; PID[$n]=$LAST
      sleep 3
    done
  done

  "$BIN" --r-role coord --r-index 0 --hpx:agas=$H0:$RP --hpx:hpx=$H0:$(port) \
    $COMMON $ARGS > "$D/coord.log" 2>&1 &
  COORD=$!
  wait_f "$D/coord.ready" || echo "RESULT $SCENARIO trial $TRIAL: coordinator not ready"

  SEG="$D/seg.$FAULT_SEG.started"
  N_A=${NODE[host0]}; N_B=${NODE[host1]}
  case $SCENARIO in
    F1) wait_f "$D/idle" && { T=$(now_ns); rsig 9 $N_A host 0; echo $T > "$D/host.killed"; touch "$D/go.on"; } ;;
    F2) wait_f "$SEG" && { sleep "$KILL_AFTER"; T=$(now_ns); rsig 9 $N_A host 0; echo $T > "$D/host.killed"; } ;;
    F3) wait_f "$SEG" && { sleep "$KILL_AFTER"; T=$(now_ns); rsig STOP $N_A host 0; echo $T > "$D/host.stopped"
          wait_f "$D/fenced" || echo "RESULT $SCENARIO trial $TRIAL: coordinator never saw the fence"
          rsig CONT $N_A host 0; touch "$D/host.resumed"; } ;;
    F4) wait_f "$SEG" && { sleep "$KILL_AFTER"; T=$(now_ns); rsig STOP $N_A host 0; echo $T > "$D/host.stopped"
          sleep "$(awk "BEGIN{print $STOP_MS/1000}")"
          rsig CONT $N_A host 0; touch "$D/host.resumed"; } ;;
    F6) wait_f "$D/snap.window" && { T=$(now_ns); rsig 9 $N_A host 0; echo $T > "$D/host.killed"; } ;;
    F7) wait_f "$SEG" && { sleep "$KILL_AFTER"; T=$(now_ns)
          rsig 9 $N_A host 0 & K1=$!
          rsig 9 $N_B host 1 & K2=$!
          wait $K1 $K2 2>/dev/null
          echo $T > "$D/host.killed"; } ;;
  esac

  # Bounded wait for the coordinator.
  for _ in $(seq 3000); do kill -0 $COORD 2>/dev/null || break; sleep 0.1; done
  if kill -0 $COORD 2>/dev/null; then EXIT=hung; else wait $COORD; EXIT=rc$?; fi
  grep -h '^R:' "$D"/*.log
  echo "RESULT $SCENARIO trial $TRIAL: client exit=$EXIT done=$([ -f "$D/coord.done" ] && echo yes || echo no)"

  # Cleanup: SIGTERM to each srun (it forwards), then pkill -9 on every node.
  kill -9 $ROOT $COORD 2>/dev/null
  for n in "${!PID[@]}"; do kill -TERM ${PID[$n]} 2>/dev/null; done
  sleep 1
  for node in "${WORKERS[@]}"; do
    srun --overlap --nodes=1 --ntasks=1 --nodelist="$node" pkill -9 -f "r-dir $D " 2>/dev/null
  done
  for n in "${!PID[@]}"; do kill -9 ${PID[$n]} 2>/dev/null; done
  unset PID NODE ROLE IDX
  wait 2>/dev/null
done
