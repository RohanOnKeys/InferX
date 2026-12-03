#!/bin/bash
# Run one stage 2 scenario TRIALS times on this host and print its R: lines.
#
#   run_stage2.sh BIN OUTDIR SCENARIO TRIALS [extra --r-* options]
#
# Each trial: fresh directory and ports; root, hosts, spares and the
# coordinator in that order; the scenario's fault on host 0 (and host 1 in
# F7) during segment FAULT_SEG; then the R: lines. Every wait is bounded and a
# hang is reported.
#
# Follows experiments/01_stateful_component/run_stage1.sh.

set -u
BIN=$1 OUT=$2 SCENARIO=$3 TRIALS=$4
shift 4
EXTRA="$*"
COMMON="--hpx:bind=none --hpx:ignore-batch-env --hpx:threads=4"
H=localhost
HOSTS=${HOSTS:-4}
SPARES=${SPARES:-2}
K=${K:-40}                 # steps per segment
FAULT_SEG=${FAULT_SEG:-3}  # segment in which the fault is injected
KILL_AFTER=${KILL_AFTER:-0.1}   # seconds into that segment
STOP_MS=${STOP_MS:-200}    # F4: freeze shorter than one poll window (500 ms)

port() { python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])'; }
wait_f() { for _ in $(seq 1200); do [ -f "$1" ] && return 0; sleep 0.05; done; return 1; }
# Polls every 5 ms, for the segment marker: with k = 10 a segment lasts about
# 55 ms, so a 50 ms poll could put the fault into the next segment.
wait_fast() { for _ in $(seq 12000); do [ -f "$1" ] && return 0; sleep 0.005; done; return 1; }

for TRIAL in $(seq 1 "$TRIALS"); do
  D=$OUT/${SCENARIO}_trial$TRIAL
  rm -rf "$D"; mkdir -p "$D"
  RP=$(port)
  ARGS="--r-dir $D --r-scenario $SCENARIO --r-hosts $HOSTS --r-spares $SPARES --r-k $K --r-fault-seg $FAULT_SEG $EXTRA"
  start() {
    local name=$1 r=$2 i=$3
    shift 3
    "$BIN" --r-role "$r" --r-index "$i" --hpx:agas=$H:$RP --hpx:hpx=$H:$(port) \
      $COMMON $ARGS "$@" > "$D/$name.log" 2>&1 &
  }
  # Starts a role and waits for its ready file. A port picked as free can be
  # taken before the role binds it (job 227426, F4 trial 14), so a role that
  # exits before it is ready is started again, up to three times.
  start_ready() {
    local name=$1 r=$2 i=$3 rf=$4
    shift 4
    for attempt in 1 2 3; do
      start "$name" "$r" "$i" "$@"; LAST=$!
      for _ in $(seq 1200); do
        [ -f "$rf" ] && return 0
        kill -0 $LAST 2>/dev/null || break
        sleep 0.05
      done
      [ -f "$rf" ] && return 0
      echo "RESULT $SCENARIO trial $TRIAL: $name failed to start, attempt $attempt"
      kill -9 $LAST 2>/dev/null
    done
    return 1
  }
  echo "== $SCENARIO trial $TRIAL"

  "$BIN" --r-role root --hpx:agas=$H:$RP --hpx:hpx=$H:$RP \
    --hpx:expect-connecting-localities $COMMON $ARGS > "$D/root.log" 2>&1 &
  ROOT=$!
  if ! wait_f "$D/root.ready"; then echo "RESULT $SCENARIO trial $TRIAL: root did not start"; kill -9 $ROOT; continue; fi

  HP=()
  for i in $(seq 0 $((HOSTS - 1))); do
    X=()
    if [ "$SCENARIO" = F6 ] && [ "$i" = 0 ]; then
      X=(--r-snap-delay-ms 3000 --r-snap-at $((FAULT_SEG * K)))
    fi
    start_ready host$i host $i "$D/host$i.ready" "${X[@]}"; HP[$i]=$LAST
  done
  SP=()
  for j in $(seq 0 $((SPARES - 1))); do
    start_ready spare$j spare $j "$D/spare$j.ready"; SP[$j]=$LAST
  done
  start coord coord 0; COORD=$!
  wait_f "$D/coord.ready" || echo "RESULT $SCENARIO trial $TRIAL: coordinator not ready"

  SEG="$D/seg.$FAULT_SEG.started"
  case $SCENARIO in
    F1) wait_f "$D/idle" && { kill -9 ${HP[0]}; touch "$D/host.killed"; touch "$D/go.on"; } ;;
    F2) wait_fast "$SEG" && { sleep "$KILL_AFTER"; kill -9 ${HP[0]}; touch "$D/host.killed"; } ;;
    F3) wait_fast "$SEG" && { sleep "$KILL_AFTER"; kill -STOP ${HP[0]}; touch "$D/host.stopped"
          wait_f "$D/fenced" || echo "RESULT $SCENARIO trial $TRIAL: coordinator never saw the fence"
          kill -CONT ${HP[0]}; touch "$D/host.resumed"; } ;;
    F4) wait_fast "$SEG" && { sleep "$KILL_AFTER"; kill -STOP ${HP[0]}; touch "$D/host.stopped"
          sleep "$(awk "BEGIN{print $STOP_MS/1000}")"
          kill -CONT ${HP[0]}; touch "$D/host.resumed"; } ;;
    F6) wait_f "$D/snap.window" && { kill -9 ${HP[0]}; touch "$D/host.killed"; } ;;
    F7) wait_fast "$SEG" && { sleep "$KILL_AFTER"; kill -9 ${HP[0]} ${HP[1]}; touch "$D/host.killed"; } ;;
  esac

  # Bounded wait for the coordinator.
  for _ in $(seq 3000); do kill -0 $COORD 2>/dev/null || break; sleep 0.1; done
  if kill -0 $COORD 2>/dev/null; then EXIT=hung; else wait $COORD; EXIT=rc$?; fi
  grep -h '^R:' "$D"/*.log
  echo "RESULT $SCENARIO trial $TRIAL: client exit=$EXIT done=$([ -f "$D/coord.done" ] && echo yes || echo no)"
  kill -9 $ROOT $COORD "${HP[@]}" "${SP[@]}" 2>/dev/null
  wait 2>/dev/null
done
