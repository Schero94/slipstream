#!/usr/bin/env bash
# Turbo lookahead-resident ("PSR mark", PGRN_STEER_LA) A/B on the current pin, app regime
# (run_arm_server.sh: llama-server, compact slots, lookahead on, NO MTP; PGRN_EVICT=decay where
# the app sets it = cache < 0.45 x PGRN). Arms: Turbo without the mark (PGRN_STEER=0.02
# PGRN_STEER_LA=0) vs Turbo as shipped (PGRN_STEER=0.02, mark default-on). Every arm starts cold
# (pagecache/evict.py), 25 s cooldown, interleaved A,B,A,B. Quality: decode-regime (ub 1) KLD +
# top-1 vs exact routing, fresh per-model bases on this binary.
# usage: scripts/heavy.sh bench/fetchwall/turbo_la.sh [all|kld|speed]
set -uo pipefail
cd "$(dirname "$0")"
PHASE=${1:-all}
QD=$HOME/Modelle/qwen3.6-35b-a3b-q4; GD=$HOME/Modelle/groot-19b-a3b-q4
QG=$QD/Qwen3.6-35B-A3B-UD-Q4_K_XL.gguf; QP=${QG%.gguf}.pgrn
GG=$GD/Groot-19B-A3B-261023-Q4_K_M.gguf; GP=${GG%.gguf}.pgrn
X="/Volumes/Crucial X10/Modelle/qwen3.6-35b-a3b-q5"
export EVICT_FILES=${EVICT_FILES:-"$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.gguf:$X/Qwen3.6-35B-A3B-UD-Q5_K_XL.pgrn"}
T="PGRN_STEER=0.02"
if [ "$PHASE" = all ] || [ "$PHASE" = kld ]; then
  export UB=1 CHUNKS=4
  # Qwen3.6: fresh base (compare with the 2026-11-26 base), arms with the app's decay at 4 GiB,
  # one repeat for determinism, one no-decay LA arm for continuity with the recorded 0.0199.
  GGUF=$QG PGRN=$QP BASE_TAG=qwen ./run_kld.sh base 4
  cmp results/kld_base_qwen_c4_ub1_n4.bin results/kld_base_c4_ub1_n4.bin && echo "KLDBASE qwen: identical to 2026-11-26 base" || echo "KLDBASE qwen: DIFFERS from 2026-11-26 base"
  GGUF=$QG PGRN=$QP BASE_TAG=qwen ./run_kld.sh qwen-turbo-la0 4 $T PGRN_STEER_LA=0 PGRN_EVICT=decay
  GGUF=$QG PGRN=$QP BASE_TAG=qwen ./run_kld.sh qwen-turbo-la1 4 $T PGRN_EVICT=decay
  GGUF=$QG PGRN=$QP BASE_TAG=qwen ./run_kld.sh qwen-turbo-la1-rep 4 $T PGRN_EVICT=decay
  GGUF=$QG PGRN=$QP BASE_TAG=qwen ./run_kld.sh qwen-turbo-la1-nodecay 4 $T
  GGUF=$GG PGRN=$GP BASE_TAG=groot ./run_kld.sh base 4
  GGUF=$GG PGRN=$GP BASE_TAG=groot ./run_kld.sh groot-turbo-la0 4 $T PGRN_STEER_LA=0 PGRN_EVICT=decay
  GGUF=$GG PGRN=$GP BASE_TAG=groot ./run_kld.sh groot-turbo-la1 4 $T PGRN_EVICT=decay
  unset UB CHUNKS
fi
if [ "$PHASE" = all ] || [ "$PHASE" = speed ]; then
  # model:cache:evict  (Groot's PGRN is 9.35 GiB: 10 GiB would hold every expert = not streamed,
  # the app would even switch MTP on; 6 GiB = 0.64 x PGRN is its upper streamed point)
  for spec in qwen:4:decay qwen:10:none groot:4:decay groot:6:none; do
    IFS=: read -r m c ev <<<"$spec"
    if [ $m = qwen ]; then G=$QG; P=$QP; else G=$GG; P=$GP; fi
    E=(); [ $ev = decay ] && E=(PGRN_EVICT=decay)
    for rep in 1 2; do
      for arm in la0 la1; do
        python3 pagecache/evict.py "$G" "$P" || { echo "evict failed"; exit 1; }
        sleep 25
        if [ $arm = la0 ]; then GGUF=$G PGRN=$P ./run_arm_server.sh "$m-turbo-la0-r$rep" "$c" $T PGRN_STEER_LA=0 ${E[@]+"${E[@]}"}
        else GGUF=$G PGRN=$P ./run_arm_server.sh "$m-turbo-la1-r$rep" "$c" $T ${E[@]+"${E[@]}"}; fi
      done
    done
  done
fi
echo TURBO_LA_DONE
