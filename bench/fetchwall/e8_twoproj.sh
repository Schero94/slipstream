#!/usr/bin/env bash
# E8 follow-up: a coding agent alternating two projects on --parallel 1, with title requests in
# between. Same request shape as E7 (system with <env>, 12 tools, a ~28k-token tool result); project
# B has another working directory and another slice of the file. Sequence (SEQ, default
# "A t B A B A t B A"): A/B = next turn of that project (previous turns + answer + a new user message),
# t = OpenCode-style title request. Reports every turn's re-read tokens / cached tokens / TTFT and hash.
# usage: CACHE_RAM=1536 [CTX=32768 FILE_CHARS=80000 SEQ="A t B A B"] e8_twoproj.sh LABEL   (wrap in scripts/heavy.sh)
set -uo pipefail
LABEL=$1; CACHE=${CACHE:-4}; CACHE_RAM=${CACHE_RAM:-1536}; CTX=${CTX:-32768}; FILE_CHARS=${FILE_CHARS:-80000}; SEQ=${SEQ:-"A t B A B A t B A"}
HERE=$(cd "$(dirname "$0")" && pwd)
BIN=${BIN:-"$HERE/../../llama.cpp-slipstream/build-static/bin/llama-server"}
G=${GGUF:-"$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf"}; P=${PGRN:-${G%.gguf}.pgrn}
case "$G" in "$HOME/Modelle/"*) ;; *) echo "e8: models only from ~/Modelle" >&2; exit 2;; esac
PORT=18088; OUT="$HERE/results"; STAMP=$(date +%Y%m%d-%H%M%S); LOG="$OUT/$STAMP-e8tp-$LABEL.log"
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
kill -0 $PID 2>/dev/null || { echo "e8: server not healthy, see $LOG" >&2; exit 1; }
PEAK=$(mktemp); echo 0 > "$PEAK"
( while kill -0 $PID 2>/dev/null; do r=$(ps -o rss= -p $PID 2>/dev/null | tr -d ' '); [ -n "$r" ] && [ "$r" -gt "$(cat "$PEAK")" ] && echo "$r" > "$PEAK"; sleep 1; done ) &
MON=$!
python3 - "$HERE/prompt_30k.txt" "$PORT" "$LABEL" "$STAMP" "$CACHE_RAM" "$FILE_CHARS" "$LOG" "$SEQ" <<'PY' | tee -a "$OUT/summary.tsv"
import json, sys, urllib.request, hashlib, re, urllib.error
pf, port, label, stamp, cram, fchars, logf, seq = sys.argv[1:9]
raw = open(pf).read()
body = raw.split("<|im_start|>user\n", 1)[1].rsplit("\n\nTask:", 1)[0]
n = int(fchars)
slices = {"A": body[:n], "B": body[len(body) - n:]}
rules = ("You are an interactive coding agent running in the user's terminal. Follow the repository's "
         "conventions, read files before editing them, keep changes minimal, run the tests after edits, "
         "and explain briefly what you changed. Never invent file paths; use the tools to look. ") * 12
def system(wd):
    return (rules + f"\n\n<env>\n  Working directory: {wd}\n  Is directory a git repo: yes\n"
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
    pat = r"n_prompt = (\d+), n_cached = (\d+), n_processed = \d+, t = (\d+) ms"
    n_before = len(re.findall(pat, open(logf).read()))
    try:
        j = json.load(urllib.request.urlopen(r, timeout=3600))
    except urllib.error.HTTPError as e:
        # a tool call cut off by max_tokens fails to parse (500) after the prompt was read: take the
        # prompt timing of this task from the server log (only if it logged one), output "ERR<code>"
        done = re.findall(pat, open(logf).read())
        if len(done) <= n_before:
            return -1, -1, 0.0, f"REQERR{e.code}", {"role": "assistant", "content": ""}
        last = done[-1]
        return int(last[0]) - int(last[1]), int(last[1]), int(last[2]) / 1000, f"ERR{e.code}", {"role": "assistant", "content": ""}
    t = j["timings"]; m = j["choices"][0]["message"]
    out = (m.get("content") or "") + json.dumps([c["function"] for c in (m.get("tool_calls") or [])])
    reply = {"role": "assistant", "content": m.get("content") or ""}
    # send back only complete tool calls: a call cut off by max_tokens has arguments that are not
    # JSON, and the server rejects the next request that carries it in the history
    def complete(c):
        try: json.loads(c["function"]["arguments"]); return True
        except Exception: return False
    calls = [c for c in (m.get("tool_calls") or []) if complete(c)]
    if calls: reply["tool_calls"] = calls
    return t["prompt_n"], t.get("cache_n", 0), t["prompt_ms"] / 1000, hashlib.sha256(out.encode()).hexdigest()[:12], reply
proj = {}
for p, wd in (("A", "/Users/dev/projects/slipstream"), ("B", "/Users/dev/projects/webshop")):
    task1 = f"Where is the main state of the project in {wd} kept? Read the relevant files."
    proj[p] = {"task1": task1, "turn": 0, "conv": [
        {"role": "system", "content": system(wd)}, {"role": "user", "content": task1},
        {"role": "assistant", "content": "", "tool_calls": [{"id": "call_1", "type": "function", "function": {"name": "read", "arguments": json.dumps({"file_path": wd + "/src/main.rs"})}}]},
        {"role": "tool", "tool_call_id": "call_1", "content": slices[p]},
        {"role": "user", "content": "Explain in two sentences what this file does."}]}
follow = ["Name the function that formats the cache hit-rate.", "Where is it refreshed?", "Which test covers it?",
          "What would break if it returned NaN?", "Summarize the call chain in one line."]
fields = []; last_p = "A"; n_t = 0; reread = 0; ttft = 0.0
for ev in seq.split():
    if ev == "t":
        n_t += 1
        r = chat([{"role": "system", "content": "You are a title generator. You output ONLY a thread title of at most 50 characters, nothing else."},
                  {"role": "user", "content": "Generate a title for this conversation:\n" + proj[last_p]["task1"]}], 16, with_tools=False)
        fields.append(f"t{n_t}={r[0]}/{r[1]}/{r[2]:.2f}s/{r[3]}")
        continue
    st = proj[ev]; st["turn"] += 1; last_p = ev
    r = chat(st["conv"])
    st["conv"] += [r[4], {"role": "user", "content": follow[(st["turn"] - 1) % len(follow)]}]
    fields.append(f"{ev}{st['turn']}={r[0]}/{r[1]}/{r[2]:.2f}s/{r[3]}")
    if st["turn"] > 1:
        reread += r[0]; ttft += r[2]
print(f"{stamp}\te8tp\tlabel={label}\tcache_ram={cram}\tseq={seq.replace(' ', '')}\tlater_turns_reread_tok={reread}\tlater_turns_ttft_s={ttft:.1f}\t" + "\t".join(fields))
PY
kill $PID; wait $PID 2>/dev/null; kill $MON 2>/dev/null
echo "e8tp $LABEL cache_ram=$CACHE_RAM swap_delta_mb=$(echo "$(swap_mb) - $S0" | bc) peak_rss_mb=$(( $(cat "$PEAK") / 1024 ))" | tee -a "$OUT/summary.tsv"
rm -f "$PEAK"
