#!/usr/bin/env bash
# Driver for the memory-pressure test: Groot (or Qwen), cache 4 GiB, PGRN_EVICT=decay,
# arms buffered vs default interleaved, each after an eviction and 25 s cooldown.
# usage: scripts/heavy.sh bench/fetchwall/pagecache/run_pressure.sh groot|qwen REPS
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -x "$HERE/fincore" ] || cc -O2 -o "$HERE/fincore" "$HERE/fincore.c" || exit 1
M=$1; REPS=${2:-1}; CACHE=${CACHE:-4}
case $M in
  groot) export GGUF=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf
         export PGRN=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.pgrn ;;
  qwen)  export GGUF=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf
         export PGRN=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.pgrn ;;
esac
X="/Volumes/Crucial X10/Modelle/qwen3.6-35b-a3b-q5"
export EVICT_FILES=${EVICT_FILES:-"$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.gguf:$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.pgrn"}
export STEP_GB=${STEP_GB:-1} MAX_GB=${MAX_GB:-24} HOLD_S=${HOLD_S:-20} SWAP_GUARD_MB=${SWAP_GUARD_MB:-256}
for r in $(seq 1 "$REPS"); do
  for arm in ${ORDER:-buffered default}; do   # buffered = $BUF_ENV (since 2026-11-28 evening: PGRN_BUFFERED=auto, with the pressure fallback)
    python3 "$HERE/evict.py" "$GGUF" "$PGRN" || exit 1
    sleep 25
    if [ $arm = buffered ]; then "$HERE/pressure.sh" "$M-buffered-p$r" "$CACHE" PGRN_EVICT=decay ${BUF_ENV:-PGRN_BUFFERED=auto}
    else "$HERE/pressure.sh" "$M-default-p$r" "$CACHE" PGRN_EVICT=decay; fi
    sleep 25
  done
done
