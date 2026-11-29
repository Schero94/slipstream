#!/usr/bin/env bash
# MTP single-draft experiment (backlog "MTP single draft, confidence >= 0.6", Colibri #2302):
# does a 1-token (or 2-token) MTP draft beat no-MTP in the streamed app regime, now that the
# verify step only adds one extra token's experts? Arms interleaved per (cache, prompt, rep),
# cold start each (fdrop GGUF + PGRN), 25 s cooldown, 256 tokens greedy.
# App regime: run_arm_server.sh (lookahead on), PGRN_LAYER_MAJOR=1, PGRN_EVICT=decay at 4 GiB
# (app: cache < 0.45 x PGRN). Run inside scripts/heavy.sh.  usage: sweep_mtp_single.sh [qwen|groot]
cd "$(dirname "$0")"
WHAT=${1:-qwen}
export NTOK=${NTOK:-256}
cold() { ./pagecache/fdrop "$GGUF" "$PGRN" >/dev/null; ./pagecache/fincore "$GGUF" "$PGRN" | tr '\n' ' '; echo; }
arm() {  # label spec cache prompt
  local lbl=$1 spec=$2 c=$3 p=$4 ev=()
  [ "$c" -le "$DECAY_MAX" ] && ev=(PGRN_EVICT=decay)
  cold
  PROMPT_FILE=$p SPEC_ARGS="$spec" ./run_arm_server.sh "$lbl-$(basename "$p" .txt)" "$c" PGRN_LAYER_MAJOR=1 "${ev[@]}"
  sleep 25
}
M="--spec-type draft-mtp"
if [ "$WHAT" = qwen ]; then
  export GGUF=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf
  export PGRN=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.pgrn
  DECAY_MAX=8   # 0.45 x 18.75 GiB
  for c in 4 10; do for p in prompt_code.txt prompt_prose.txt; do for rep in 1 2; do
    arm none   " "                                        $c $p
    arm mtp1   "$M --spec-draft-n-max 1"                  $c $p
    arm mtp2   "$M --spec-draft-n-max 2"                  $c $p
    arm mtp1p6 "$M --spec-draft-n-max 1 --spec-draft-p-min 0.6" $c $p
  done; done; done
else
  export GGUF=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf
  export PGRN=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.pgrn
  DECAY_MAX=4   # 0.45 x 9.35 GiB
  for rep in 1 2; do
    arm groot-none " "                       4 prompt_code.txt
    arm groot-mtp1 "$M --spec-draft-n-max 1" 4 prompt_code.txt
  done
fi
echo MTP_SINGLE_DONE
