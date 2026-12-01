#!/usr/bin/env bash
# Reference runner for the DENSE trace windows (s8/s16/s32 layer-a/b).
#
# Tap shape: `branch` -- THIS RUNNER EXPLICITLY PASSES --enable-multicast,
# so this is the engine-on reference column, NOT the driver default.  The
# driver default is --enable-multicast off + --trace-fanout-reinject on +
# copybuf tap (depth 32).  Output: log/aigcic_noc/trace/dense_<win>
# (the canonical engine-on column).
#
# The dense windows keep every fan-out packet <= 2048 B (16 flits).  The
# fork buffer admits a whole packet atomically; with the 2025-11-20 engine
# defaults (multicast_buffer_capacity=128 flits, multicast_max_branches=32
# table-wide) every dense window replays losslessly in the branch shape,
# including s32-layer-b -- the old defaults (64/8) wedged it; root cause
# and probe matrix: traffic/trace/noc-trace-4x6-xy/trace-replay-spec.md
# 11.8.
#
# The published dense table was measured with router_latency=2,
# ni_out_latency=1, buffers_per_data_vc=4 (the pre-change driver defaults).
# This runner inherits the CURRENT driver defaults (3 / 2 / 8), so re-runs
# will not reproduce those makespans until the table is re-taken.
#
# TAP=copybuf reproduces the causally-free tap accounting (no out-VC, drains
# a parallel FIFO); it is the sensitivity column only, never the baseline.
# It also writes to log/aigcic_noc/trace/dense_<win>-copybuf, i.e. run it
# with e.g.: TAP=copybuf OUT=log/aigcic_noc/trace/dense_s16-layer-a-copybuf
# bash tools/run_dense_trace.sh s16-layer-a
#
# vcs_per_vnet stays at the driver default (2), so the dense windows use the
# same network configuration as the s1/s4 reference runs.
set -euo pipefail
GEM5=${GEM5:-./build/NULL_AIGCIC_NOC/gem5.opt}
DRV=${DRV:-configs/example/aigcic_noc_synth_traffic.py}
XY=${XY:-traffic/trace/noc-trace-4x6-xy}
SIM_CYCLES=${SIM_CYCLES:-200000000}   # raw ticks: 200k cycles (>=10x window estimate)
TAP=${TAP:-branch}
win=${1:?usage: $0 <window dir name, e.g. s16-layer-a> [extra gem5 args]}
shift || true
out=${OUT:-log/aigcic_noc/trace/dense_$win}
mkdir -p "$out"
"$GEM5" -d "$out" "$DRV" \
    --synthetic=trace \
    --trace-plan="$XY/$win/_plan/plan.txt" \
    --trace-repeat=1 \
    --sim-cycles="$SIM_CYCLES" \
    --enable-multicast \
    --trace-tap-copy-mode="$TAP" \
    --trace-event-log "$out/events.txt" \
    "$@" 2>&1 | tail -3
echo "WINDOW_DONE: $(grep -c WINDOW_DONE "$out/events.txt" || true)  ($out)"
