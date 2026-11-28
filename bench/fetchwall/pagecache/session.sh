#!/usr/bin/env bash
# Page-cache experiment: one cold-start SESSION in the app regime (same server flags as
# ../run_arm_server.sh: compact slots, io 8, lookahead on, no MTP). Several consecutive
# /completion requests with distinct prompts (default 6 x 160 tokens, then 1 x 512) on ONE
# server, so the file cache (PGRN_BUFFERED=1) or Slipstream's own cache can warm up across
# requests. Per request: decode/prefill tok/s, output hash, swap delta, pressure level,
# server RSS, vm_stat file-backed GiB, PGRN residency in the file cache (fincore).
# usage: session.sh LABEL CACHE_GB [ENV=VAL ...]   (caller evicts first; wrap in scripts/heavy.sh)
set -uo pipefail
LABEL=$1; CACHE=$2; shift 2
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${BIN:-"$HERE/../../../llama.cpp-slipstream/build-static/bin/llama-server"}
GGUF=${GGUF:?GGUF}; PGRN=${PGRN:?PGRN}; PORT=${PORT:-18080}
FINCORE=${FINCORE:-"$HERE/fincore"}
NREQ=${NREQ:-6}; NTOK=${NTOK:-160}; NLONG=${NLONG:-512}
OUT="$HERE/../results"; mkdir -p "$OUT"
STAMP=$(date +%Y%m%d-%H%M%S); LOG="$OUT/$STAMP-pc-$LABEL-c$CACHE.log"; TSV="$OUT/pagecache.tsv"
swap_mb() { sysctl -n vm.swapusage | sed -E 's/.*used = ([0-9.]+)M.*/\1/'; }
swapouts() { vm_stat | awk '/Swapouts/ {gsub("\\.","",$2); print $2}'; }
file_gib() { vm_stat | awk '/File-backed pages/ {gsub("\\.","",$3); printf "%.2f", $3*16384/2^30}'; }
pres() { sysctl -n kern.memorystatus_vm_pressure_level; }
pgrn_pct() { "$FINCORE" "$PGRN" | awk '{print $3}'; }
S0=$(swap_mb); SO0=$(swapouts); T0=$(date +%s); T0F=$(python3 -c "import time;print(time.time())")
echo "# $STAMP $LABEL cache=$CACHE env=$* swap0=$S0 file_gib0=$(file_gib) pgrn_pct0=$(pgrn_pct) pressure0=$(pres)" | tee -a "$LOG"
env "$@" "$BIN" -m "$GGUF" --pgrn "$PGRN" --pgrn-cache-gb "$CACHE" --pgrn-io-threads "${IO:-8}" \
  --pgrn-compact-slots --gpu-layers 99 -c "${CTX:-4096}" --parallel 1 -b "${UB:-2048}" -ub "${UB:-2048}" \
  ${SPEC_ARGS:-} --host 127.0.0.1 --port "$PORT" >> "$LOG" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null; sleep 1; kill -9 $PID 2>/dev/null' EXIT INT TERM
for i in $(seq 1 3000); do curl -sf "http://127.0.0.1:$PORT/health" >/dev/null && break; kill -0 $PID 2>/dev/null || break; sleep 0.2; done
kill -0 $PID 2>/dev/null || { echo "session: server exited before healthy, see $LOG" >&2; exit 1; }
LOAD_S=$(python3 -c "import time;print(f'{time.time()-$T0F:.1f}')")   # start -> /health, 0.2 s polling
req() { python3 -c 'import json,sys
p=open(sys.argv[1]).read().splitlines()[int(sys.argv[2])]
print(json.dumps({"prompt": "<|im_start|>user\n"+p+"<|im_end|>\n<|im_start|>assistant\n<think>\n\n</think>\n\n",
 "n_predict": int(sys.argv[3]), "temperature": 0, "seed": 1, "cache_prompt": False, "ignore_eos": True}))' "$HERE/prompts.txt" "$1" "$2"; }
for k in $(seq 0 "$NREQ"); do
  n=$NTOK; [ "$k" = "$NREQ" ] && n=$NLONG
  R=$(curl -s "http://127.0.0.1:$PORT/completion" -d "$(req "$k" "$n")")
  echo "$R" > "$LOG.r$k.json"
  RSS=$(ps -o rss= -p $PID | awk '{printf "%.0f", $1/1024}')
  python3 - "$LOG.r$k.json" "$STAMP" "$LABEL" "$CACHE" "$k" "$n" "$(echo "$(swap_mb) - $S0" | bc)" "$(( $(swapouts) - SO0 ))" \
      "$(pres)" "$RSS" "$(file_gib)" "$(pgrn_pct)" "$LOAD_S" "$*" <<'PY' | tee -a "$TSV"
import json, sys, hashlib
a = sys.argv; r = json.load(open(a[1])); t = r.get("timings", {})
h = hashlib.sha256(r.get("content", "").encode()).hexdigest()[:12]
print(f"{a[2]}\tlabel={a[3]}\tcache={a[4]}\treq={a[5]}\tntok={a[6]}\tdecode_tps={t.get('predicted_per_second', 0):.2f}\tprefill_tps={t.get('prompt_per_second', 0):.1f}"
      f"\tprompt_n={t.get('prompt_n')}\tswap_delta_mb={a[7]}\tswapouts_delta={a[8]}\tpressure={a[9]}\trss_mb={a[10]}\tfile_gib={a[11]}\tpgrn_cached_pct={a[12]}\tload_s={a[13]}\tout={h}\tenv={a[14]}")
PY
done
kill $PID; wait $PID 2>/dev/null
