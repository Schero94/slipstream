#!/usr/bin/env bash
# Driver: interleaved cold-start sessions, default (F_NOCACHE) vs buffered ($BUF_ENV, default
# PGRN_BUFFERED=auto = what the app sends; 2026-11-28 runs used PGRN_BUFFERED=1 without fallback).
# Every session starts cold: evict.py first (reads other big files until GGUF+PGRN are < 2 %
# resident), 25 s cooldown, then session.sh. Arms alternate A,B,A,B.
# usage: scripts/heavy.sh bench/fetchwall/pagecache/run.sh groot|qwen REPS [CACHE_GB]
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
[ -x "$HERE/fincore" ] || cc -O2 -o "$HERE/fincore" "$HERE/fincore.c" || exit 1
M=$1; REPS=${2:-2}; CACHE=${3:-4}
case $M in
  groot) export GGUF=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.gguf
         export PGRN=$HOME/Modelle/groot-19b-a3b-q4/Groot-19B-A3B-261023-Q4_K_M.pgrn ;;
  qwen)  export GGUF=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf
         export PGRN=$HOME/Modelle/qwen3.6-35b-a3b-q4/Qwen3.6-35B-A3B-UD-Q4_K_XL.pgrn ;;
  *) echo "model?"; exit 1 ;;
esac
X="/Volumes/Crucial X10/Modelle/qwen3.6-35b-a3b-q5"
export EVICT_FILES=${EVICT_FILES:-"$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.gguf:$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.pgrn"}
EV="PGRN_EVICT=decay"   # the app sets decay for streamed runs with cache < 0.45 x PGRN
for r in $(seq 1 "$REPS"); do
  for arm in default buffered; do
    python3 "$HERE/evict.py" "$GGUF" "$PGRN" || { echo "evict failed"; exit 1; }
    sleep 25
    if [ $arm = buffered ]; then "$HERE/session.sh" "$M-buffered-r$r" "$CACHE" $EV ${BUF_ENV:-PGRN_BUFFERED=auto}
    else "$HERE/session.sh" "$M-default-r$r" "$CACHE" $EV; fi
    sleep 5
  done
done
