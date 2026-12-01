#!/bin/bash
# C1 (3ch) four-window trace matrix on Mesh_XY_3ch.
# Defaults: flit-datagram + vcs1 + write-ack (the current driver defaults).
# Usage: bash tools/run_3ch_matrix.sh [window ...]   (default: all four E1 windows)
set -u
WIN="${@:-s1-layer-a s1-layer-b s4-layer-a s4-layer-b}"
for w in $WIN; do
    OUT=log/aigcic_noc/trace/3ch_${w}
    echo "=== $w -> $OUT ==="
    ./build/NULL_AIGCIC_NOC/gem5.opt -d $OUT \
        configs/example/aigcic_noc_synth_traffic.py \
        --synthetic=trace \
        --topology=Mesh_XY_3ch \
        --trace-plan=traffic/trace/noc-trace-4x6-xy/${w}/_plan/plan.txt \
        --trace-repeat=1 --sim-cycles=8000000 \
        --trace-event-log $OUT/events.txt 2>&1 | tail -4
done
