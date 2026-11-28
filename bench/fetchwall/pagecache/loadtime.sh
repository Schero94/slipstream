#!/usr/bin/env bash
# Cold model start time (start -> /health), old vs new binary, interleaved, default mode
# (F_NOCACHE). Every start is cold (evict.py). Used for the 8 MiB identity-hash change.
# usage: scripts/heavy.sh bench/fetchwall/pagecache/loadtime.sh groot|qwen REPS OLD_BIN NEW_BIN
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
M=$1; REPS=$2; OLD=$3; NEW=$4
case $M in
  groot) GGUF=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf
         PGRN=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.pgrn ;;
  qwen)  GGUF=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf
         PGRN=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.pgrn ;;
esac
X="/Volumes/Crucial X10/Modelle/qwen3.6-35b-a3b-q5"
export EVICT_FILES=${EVICT_FILES:-"$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.gguf:$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.pgrn"}
TSV="$HERE/../results/pagecache_loadtime.tsv"; PORT=18080
for r in $(seq 1 "$REPS"); do
  for arm in old new; do
    BIN=$OLD; [ $arm = new ] && BIN=$NEW
    python3 "$HERE/evict.py" "$GGUF" "$PGRN" >/dev/null || exit 1
    sleep 25
    LOG=$(mktemp); T0=$(python3 -c 'import time;print(time.time())')
    PGRN_EVICT=decay "$BIN" -m "$GGUF" --pgrn "$PGRN" --pgrn-cache-gb 4 --pgrn-io-threads 8 --pgrn-compact-slots \
      --gpu-layers 99 -c 4096 --parallel 1 -b 2048 -ub 2048 --host 127.0.0.1 --port $PORT > "$LOG" 2>&1 &
    PID=$!
    for i in $(seq 1 3000); do curl -sf "http://127.0.0.1:$PORT/health" >/dev/null && break; kill -0 $PID 2>/dev/null || break; sleep 0.2; done
    T1=$(python3 -c 'import time;print(time.time())')
    echo -e "$(date +%Y%m%d-%H%M%S)\tmodel=$M\tarm=$arm\trep=$r\tload_s=$(python3 -c "print(f'{$T1-$T0:.1f}')")\tbin=$BIN" | tee -a "$TSV"
    kill $PID; wait $PID 2>/dev/null; rm -f "$LOG"
    sleep 5
  done
done
