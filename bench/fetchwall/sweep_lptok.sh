#!/usr/bin/env bash
# PGRN_LPTOK experiment (backlog 6.0 "lookahead-protect scoped to the token"), app regime:
# run_arm_server.sh (llama-server, compact slots, io 8, lookahead on, NO MTP), PGRN_LAYER_MAJOR=1
# with the logical batch = ctx (as main.rs), PGRN_EVICT=decay where the app sets it
# (cache < 0.45 x PGRN: Qwen <= 8 GiB, Groot <= 4 GiB), cold start per arm (fdrop GGUF + PGRN),
# 25 s cooldown, arms interleaved. Same binary for every arm. Run inside scripts/heavy.sh.
# usage: sweep_lptok.sh trace OUTDIR   - traced runs for the replay check (PGRN_TRACE)
#        sweep_lptok.sh ab [REPS]      - decode A/B: default vs lptok
set -uo pipefail
cd "$(dirname "$0")"
QG=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf; QP=${QG%.gguf}.pgrn
GG=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf; GP=${GG%.gguf}.pgrn
cold() { ./pagecache/fdrop "$1" "$2" >/dev/null; ./pagecache/fincore "$1" "$2" | tr '\n' ' '; echo; }
# arm LABEL MODEL(q|g) CACHE PROMPT(code|agent) [ENV=VAL ...]
arm() {
  local lbl=$1 m=$2 c=$3 p=$4; shift 4
  local g=$QG pg=$QP dmax=8 ev=()
  [ "$m" = g ] && { g=$GG; pg=$GP; dmax=4; }
  [ "$c" -le "$dmax" ] && ev=(PGRN_EVICT=decay)
  cold "$g" "$pg"
  if [ "$p" = agent ]; then
    GGUF=$g PGRN=$pg CTX=40960 B=40960 WARMUP=0 PROMPT_FILE=prompt_30k.txt \
      ./run_arm_server.sh "$lbl-$m-agent" "$c" PGRN_LAYER_MAJOR=1 ${ev[@]+"${ev[@]}"} "$@"
  else
    GGUF=$g PGRN=$pg CTX=4096 B=4096 PROMPT_FILE=prompt_code.txt \
      ./run_arm_server.sh "$lbl-$m-code" "$c" PGRN_LAYER_MAJOR=1 ${ev[@]+"${ev[@]}"} "$@"
  fi
  sleep 25
}
case ${1:-ab} in
  trace)
    OUT=$2; mkdir -p "$OUT"
    export NTOK=${NTOK:-512}
    if [ -z "${ONLY10:-}" ]; then
      arm lptok-trace-base q 4 code PGRN_TRACE="$OUT/q4_base.trace"
      arm lptok-trace-lptok q 4 code PGRN_LPTOK=1 PGRN_TRACE="$OUT/q4_lptok.trace"
    fi
    arm lptok-trace-lptok q 10 code PGRN_LPTOK=1 PGRN_TRACE="$OUT/q10_lptok.trace"
    ;;
  ab)
    REPS=${2:-2}
    export NTOK=${NTOK:-256}
    for rep in $(seq 1 "$REPS"); do
      for c in ${CACHES:-4 6 8}; do
        for p in ${PROMPTS:-code agent}; do
          arm "lptok-base-r$rep" q "$c" "$p"
          arm "lptok-on-r$rep" q "$c" "$p" PGRN_LPTOK=1
        done
      done
      if [ "${GROOT:-1}" = 1 ]; then
        for p in ${PROMPTS:-code agent}; do
          arm "lptok-base-r$rep" g 4 "$p"
          arm "lptok-on-r$rep" g 4 "$p" PGRN_LPTOK=1
        done
      fi
    done
    ;;
esac
echo LPTOK_DONE
