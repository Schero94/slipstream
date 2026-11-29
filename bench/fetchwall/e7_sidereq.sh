#!/usr/bin/env bash
# E7: does a short editor side request (session title / commit message) between two turns of the
# SAME agent conversation evict the agent's context on --parallel 1? Same request shape as E6
# (system with <env>, 12 tools, ~29k-token tool result), app regime flags.
#   T1 = turn 1 (cold) -> TITLE = OpenCode-style title request (own system prompt, no tools)
#   T2 = T1 + answer + new user message (after the title request)  -> should reuse ~all of T1
#   T3 = T2 + answer + new user message (no side request = control) -> the plain follow-up cost
# usage: CACHE_RAM=2048|1024 [CTX=40960 FILE_CHARS=110000] GGUF=... e7_sidereq.sh LABEL   (wrap in scripts/heavy.sh)
set -uo pipefail
LABEL=$1; CACHE=${CACHE:-4}; CACHE_RAM=${CACHE_RAM:-2048}; CTX=${CTX:-40960}; FILE_CHARS=${FILE_CHARS:-110000}
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${BIN:-"$HERE/../../llama.cpp-slipstream/build-static/bin/llama-server"}
G=${GGUF:-"$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf"}; P=${PGRN:-${G%.gguf}.pgrn}
case "$G" in "$HOME/Modelle/"*) ;; *) echo "e7: models only from ~/Modelle" >&2; exit 2;; esac
PORT=18088; OUT="$HERE/results"; STAMP=$(date +%Y%m%d-%H%M%S); LOG="$OUT/$STAMP-e7-$LABEL.log"
swap_mb() { sysctl -n vm.swapusage | sed -E 's/.*used = ([0-9.]+)M.*/\1/'; }
S0=$(swap_mb)
if [ "${LM:-1}" = 1 ]; then UB=2048; BB=$(( CTX < 40960 ? CTX : 40960 )); export PGRN_LAYER_MAJOR=1; else UB=4096; BB=4096; fi
export PGRN_EVICT=${PGRN_EVICT:-decay}   # the app sets decay for cache < 0.45 x PGRN (Groot @4 GiB)
"$BIN" -m "$G" --pgrn "$P" --pgrn-cache-gb "$CACHE" --pgrn-io-threads 8 --pgrn-compact-slots --gpu-layers 99 \
  -c "$CTX" --parallel 1 -b "$BB" -ub "$UB" -fa on --jinja --no-warmup --metrics --cache-ram "$CACHE_RAM" ${EXTRA_ARGS:-} \
  --host 127.0.0.1 --port $PORT > "$LOG" 2>&1 &
PID=$!
trap 'kill $PID 2>/dev/null; sleep 1; kill -9 $PID 2>/dev/null' EXIT INT TERM
for i in $(seq 1 600); do curl -sf http://127.0.0.1:$PORT/health >/dev/null && break; kill -0 $PID 2>/dev/null || break; sleep 1; done
kill -0 $PID 2>/dev/null || { echo "e7: server not healthy, see $LOG" >&2; exit 1; }
PEAK=$(mktemp); echo 0 > "$PEAK"
( while kill -0 $PID 2>/dev/null; do r=$(ps -o rss= -p $PID 2>/dev/null | tr -d ' '); [ -n "$r" ] && [ "$r" -gt "$(cat "$PEAK")" ] && echo "$r" > "$PEAK"; sleep 1; done ) &
MON=$!
python3 - "$HERE/prompt_30k.txt" "$PORT" "$LABEL" "$STAMP" "$CACHE_RAM" "$FILE_CHARS" "$LOG" <<'PY' | tee -a "$OUT/summary.tsv"
import json, sys, urllib.request, hashlib
pf, port, label, stamp, cram, fchars, logf = sys.argv[1:8]
import re, urllib.error
raw = open(pf).read()
files = raw.split("<|im_start|>user\n", 1)[1].rsplit("\n\nTask:", 1)[0][:int(fchars)]
rules = ("You are an interactive coding agent running in the user's terminal. Follow the repository's "
         "conventions, read files before editing them, keep changes minimal, run the tests after edits, "
         "and explain briefly what you changed. Never invent file paths; use the tools to look. ") * 12
system = (rules + "\n\n<env>\n  Working directory: /Users/dev/projects/slipstream\n  Is directory a git repo: yes\n"
          "  Platform: darwin\n  Today's date: Sun Nov 29 2026\n</env>")
def tool(name, desc, props):
    return {"type": "function", "function": {"name": name, "description": desc + " " + ("Use absolute paths. Prefer this tool over shell commands when it fits. Results are truncated to 2000 lines; ask for a range if you need more. " * 6),
            "parameters": {"type": "object", "properties": {k: {"type": "string", "description": f"The {k} for {name}."} for k in props}, "required": props[:1]}}}
tools = [tool(n, d, p) for n, d, p in [
    ("bash", "Run a shell command in a persistent shell.", ["command", "timeout", "description"]),
    ("read", "Read a file from the local filesystem.", ["file_path", "offset", "limit"]),
    ("edit", "Replace an exact string in a file.", ["file_path", "old_string", "new_string"]),
    ("write", "Write a file, overwriting it.", ["file_path", "content"]),
    ("glob", "Find files by glob pattern.", ["pattern", "path"]),
    ("grep", "Search file contents with a regex.", ["pattern", "path", "include"]),
    ("list", "List a directory.", ["path", "ignore"]),
    ("todowrite", "Write the session todo list.", ["todos"]),
    ("todoread", "Read the session todo list.", ["session"]),
    ("webfetch", "Fetch a URL and return markdown.", ["url", "format"]),
    ("task", "Launch a sub-agent for a multi-step task.", ["description", "prompt"]),
    ("patch", "Apply a unified diff to the repository.", ["patch_text"])]]
def chat(msgs, n=48, with_tools=True):
    body = {"messages": msgs, "max_tokens": n, "temperature": 0, "seed": 1, "cache_prompt": True,
            "chat_template_kwargs": {"enable_thinking": False}}
    if with_tools: body["tools"] = tools
    r = urllib.request.Request(f"http://127.0.0.1:{port}/v1/chat/completions", data=json.dumps(body).encode(),
                               headers={"Content-Type": "application/json"})
    try:
        j = json.load(urllib.request.urlopen(r, timeout=3600))
    except urllib.error.HTTPError as e:
        # e.g. a tool call cut off by max_tokens fails to parse (500) after the prompt was read:
        # take the prompt timing of the last task from the server log, mark the output "ERR<code>"
        last = re.findall(r"n_prompt = (\d+), n_cached = (\d+), n_processed = \d+, t = (\d+) ms", open(logf).read())[-1]
        return int(last[0]) - int(last[1]), int(last[1]), int(last[2]) / 1000, f"ERR{e.code}", {"role": "assistant", "content": ""}
    t = j["timings"]; m = j["choices"][0]["message"]
    out = (m.get("content") or "") + json.dumps([c["function"] for c in (m.get("tool_calls") or [])])
    reply = {"role": "assistant", "content": m.get("content") or ""}
    # send back only complete tool calls (a call cut off by max_tokens has non-JSON arguments and the
    # server rejects the next request carrying it — this caused the old T3 ERR500)
    def complete(c):
        try: json.loads(c["function"]["arguments"]); return True
        except Exception: return False
    calls = [c for c in (m.get("tool_calls") or []) if complete(c)]
    if calls: reply["tool_calls"] = calls
    return t["prompt_n"], t.get("cache_n", 0), t["prompt_ms"] / 1000, hashlib.sha256(out.encode()).hexdigest()[:12], reply
task1 = "Where is the PGRN cache hit-rate computed for the UI? Read the relevant files."
conv = [{"role": "system", "content": system}, {"role": "user", "content": task1},
        {"role": "assistant", "content": "", "tool_calls": [{"id": "call_1", "type": "function", "function": {"name": "read", "arguments": json.dumps({"file_path": "/Users/dev/projects/slipstream/app/src-tauri/src/main.rs"})}}]},
        {"role": "tool", "tool_call_id": "call_1", "content": files},
        {"role": "user", "content": "Explain in two sentences how the hit-rate flows from the engine to the app."}]
r1 = chat(conv)
# OpenCode-style title request: its own short system prompt, the first user message, no tools.
title = chat([{"role": "system", "content": "You are a title generator. You output ONLY a thread title of at most 50 characters, nothing else."},
              {"role": "user", "content": "Generate a title for this conversation:\n" + task1}], 16, with_tools=False)
conv += [r1[4], {"role": "user", "content": "Now name the function that formats the hit-rate for the cockpit."}]
r2 = chat(conv)
conv += [r2[4], {"role": "user", "content": "And where is it refreshed?"}]
r3 = chat(conv)
print(f"{stamp}\te7\tlabel={label}\tcache_ram={cram}\tT1_prompt_n={r1[0]}\tT1_ttft_s={r1[2]:.1f}\t"
      f"TITLE_prompt_n={title[0]}\tTITLE_ttft_s={title[2]:.2f}\t"
      f"T2_prompt_n={r2[0]}\tT2_cache_n={r2[1]}\tT2_ttft_s={r2[2]:.2f}\tT3_prompt_n={r3[0]}\tT3_cache_n={r3[1]}\tT3_ttft_s={r3[2]:.2f}\t"
      f"T1_out={r1[3]}\tT2_out={r2[3]}\tT3_out={r3[3]}")
PY
kill $PID; wait $PID 2>/dev/null; kill $MON 2>/dev/null
echo "e7 $LABEL cache_ram=$CACHE_RAM swap_delta_mb=$(echo "$(swap_mb) - $S0" | bc) peak_rss_mb=$(( $(cat "$PEAK") / 1024 ))" | tee -a "$OUT/summary.tsv"
rm -f "$PEAK"
