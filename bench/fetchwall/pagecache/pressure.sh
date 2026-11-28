#!/usr/bin/env bash
# Memory-pressure test: decode continuously (160-token requests, distinct prompts) on a
# server with a WARM file cache while hog.py allocates incompressible memory stepwise until
# memory_pressure leaves "normal" (warn) or swap grows > SWAP_GUARD_MB; then hold, release.
# Logs per-request decode tok/s with timestamps and the hog's per-step memory state.
# usage: pressure.sh LABEL CACHE_GB [ENV=VAL ...]   (GGUF/PGRN in env; wrap in scripts/heavy.sh)
set -uo pipefail
LABEL=$1; CACHE=$2; shift 2
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${BIN:-"$HERE/../../../llama.cpp-slipstream/build-static/bin/llama-server"}
GGUF=${GGUF:?GGUF}; PGRN=${PGRN:?PGRN}; PORT=${PORT:-18080}
OUT="$HERE/../results"; STAMP=$(date +%Y%m%d-%H%M%S); LOG="$OUT/$STAMP-pressure-$LABEL-c$CACHE.log"
TSV="$OUT/pagecache_pressure.tsv"
env "$@" "$BIN" -m "$GGUF" --pgrn "$PGRN" --pgrn-cache-gb "$CACHE" --pgrn-io-threads "${IO:-8}" \
  --pgrn-compact-slots --gpu-layers 99 -c "${CTX:-4096}" --parallel 1 -b 2048 -ub 2048 \
  --host 127.0.0.1 --port "$PORT" >> "$LOG" 2>&1 &
PID=$!
trap 'kill $DEC 2>/dev/null; kill $PID 2>/dev/null; sleep 1; kill -9 $PID 2>/dev/null' EXIT INT TERM
for i in $(seq 1 600); do curl -sf "http://127.0.0.1:$PORT/health" >/dev/null && break; kill -0 $PID 2>/dev/null || break; sleep 1; done
kill -0 $PID 2>/dev/null || { echo "pressure: server exited, see $LOG" >&2; exit 1; }
req() { python3 -c 'import json,sys
p=open(sys.argv[1]).read().splitlines()[int(sys.argv[2])%7]
print(json.dumps({"prompt": "<|im_start|>user\n"+p+"<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n",
 "n_predict": 160, "temperature": 0, "seed": 1, "cache_prompt": False, "ignore_eos": True}))' "$HERE/prompts.txt" "$1"; }
dec() { python3 -c 'import json,sys; t=json.load(sys.stdin).get("timings",{}); print("%.2f" % t.get("predicted_per_second",0))'; }
# warm-up: two requests (and the file cache, if WARM_CAT=1, by reading the PGRN once)
[ "${WARM_CAT:-0}" = 1 ] && cat "$PGRN" > /dev/null
for k in 0 1; do curl -s "http://127.0.0.1:$PORT/completion" -d "$(req $k)" >/dev/null; done
echo "# $STAMP $LABEL env=$* pgrn_cached=$("$HERE/fincore" "$PGRN" | awk '{print $3}')%" | tee -a "$TSV"
( k=2; while true; do
    v=$(curl -s "http://127.0.0.1:$PORT/completion" -d "$(req $k)" | dec)
    echo -e "$(date +%H:%M:%S)\t$LABEL\treq=$k\tdecode_tps=$v\trss_mb=$(ps -o rss= -p $PID | awk '{printf "%.0f",$1/1024}')\tpgrn_cached=$("$HERE/fincore" "$PGRN" | awk '{print $3}')\tpc_off=$(grep -c "buffered reads OFF" "$LOG")\tpc_on=$(grep -c "buffered reads ON (" "$LOG")" | tee -a "$TSV"
    k=$((k+1)); done ) &
DEC=$!
sleep 30                                   # baseline decode before the hog starts
echo "# hog start" | tee -a "$TSV"
python3 "$HERE/hog.py" "$TSV" | sed "s/^/hog\t$LABEL\t/"
echo "# hog end" | tee -a "$TSV"
grep "\[PGRN\] page cache" "$LOG" | sed "s/^/# engine: /" | tee -a "$TSV"
sleep 30                                   # recovery decode after release
kill $DEC 2>/dev/null; wait $DEC 2>/dev/null
kill $PID; wait $PID 2>/dev/null
