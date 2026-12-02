#!/usr/bin/env python3
"""Generate AI-workload traffic tables for `--synthetic=table`.

Each scenario distills the *steady-state network traffic* of a real,
published AI system into per-(src,dst) flows.  Table v2 (payload-real,
2025-12-02): every flow carries a `bytes` column = the flow's payload
size per event; the pir column is the *event* rate (one event = one
block-sized burst), so the on-wire request rate of a W flow is
pir * bytes/128 flits/cyc.

Tester semantics for bytes > cacheline (aigcic_noc_synth_traffic.py,
table v2):
  * W flow: the burst is split AT THE STIMULUS SIDE into bytes/128
    single-line writes issued as a DMA-paced stream at one line per
    cycle; each line is its own PUTX message and gets its own 1-flit
    WB_ACK response (AXI-like B-per-burst, per-line here).
  * R flow: ONE burst read request (a single control flit; the length
    rides in extraData like --burst-size); the dir replies with one
    DataLength = bytes DATA message whose beats arbitrate independently
    under flit-datagram (equivalent to HEAD_TAIL single-flit packets).

Two table sets are emitted:
  * <scenario>.tbl      -- v2, payload-realistic bytes + recalibrated
                          event pirs (same wire utilization as the v1
                          tables' intent, see each scenario's notes).
  * <scenario>_b128.tbl -- legacy: v1 pirs with bytes = 128 (single
                          line), reproducing the pre-v2 tables exactly
                          (back-compat with existing baselines).

Mesh mapping (driver defaults): logical 4x6 active mesh on a 4x8 fabric,
router ids row-major with numColumns = 8:

      col:  0   1   2   3   4   5
    row 0:  0   1   2   3   4   5
    row 1:  8   9  10  11  12  13
    row 2: 16  17  18  19  20  21
    row 3: 24  25  26  27  28  29

Ids 6,7,14,15,22,23 (columns 6-7 of the fabric) are inactive and must
never appear in a table.

Every generated table is validated the same way the gem5 tester
validates it (active ids, no self-loops, no duplicate pairs, pir in
[0,1], per-source pir sum <= 1, bytes a positive multiple of 128 within
the 16 MiB cap) and a load summary (event rate + wire flit rate) is
printed.

Usage:  python3 gen_ai_traffic_tables.py [output_dir]
"""
import os
import sys
from collections import defaultdict

FABRIC_COLS = 8
ROWS, COLS = 4, 6  # active region
LINE = 128  # cacheline / flit payload bytes


def nid(row, col):
    assert 0 <= row < ROWS and 0 <= col < COLS
    return row * FABRIC_COLS + col


ACTIVE = sorted(nid(r, c) for r in range(ROWS) for c in range(COLS))

# ---------------------------------------------------------------------------
# Scenario definitions.  Each takes `v2` and returns (flows, note_lines)
# where a flow is (src_id, dst_id, pir, bytes): v2=True emits the
# payload-realistic rates/sizes, v2=False the legacy single-line rates
# (bytes=128).  The v2 event pir is calibrated so the flow's REQUEST-side
# wire rate (pir * bytes/LINE for W, pir for R) matches the intended
# per-link utilization noted in the docstring.
# ---------------------------------------------------------------------------


def ring_edges(order):
    """Directed ring edges over `order` (closed)."""
    n = len(order)
    return [(order[i], order[(i + 1) % n]) for i in range(n)]


def snake_ring():
    """Single snake ring over all 24 active nodes.

    Ring edges are 1 hop except the wrap 24 -> 0 (3 hops up column 0).
    """
    order = []
    for r in range(ROWS):
        row = [nid(r, c) for c in range(COLS)]
        order += row if r % 2 == 0 else row[::-1]
    assert len(order) == ROWS * COLS
    return order


def sc_dp_ring_allreduce(v2):
    """Data-parallel ring all-reduce, one global ring of 24 GPUs.

    Real system: Baidu ring all-reduce / NCCL ring (Patarasuk & Yuan
    2009; Baidu 2017) as used in plain data-parallel SGD.  Each step
    every worker streams one S/N gradient chunk to its ring successor.
    v2: chunk = 64 KiB (512 lines) per event; event pir ~1.07e-3 keeps
    the request wire (PUTX stream) near 0.55 flit/cyc on each ring link
    (plus the same rate of WB_ACK on the response side).
    """
    r, nbytes = (0.001074, 65536) if v2 else (0.30, LINE)
    flows = [(s, d, r, nbytes) for s, d in ring_edges(snake_ring())]
    note = [
        "DP ring all-reduce, single global ring of 24 nodes (snake order).",
        "Anchor: Baidu ring all-reduce / NCCL ring; data-parallel SGD.",
        "Per-pair: event PIR %.6f x %d B (%d lines => %.2f flit/cyc"
        " request wire per link)." % (r, nbytes, nbytes // LINE,
                                      r * nbytes / LINE),
    ]
    return flows, note


def sc_tp3_local_allreduce(v2):
    """Tensor-parallel all-reduce inside 8 local groups of 3.

    Real system: Megatron-LM (Shoeybi et al., 2019): 2 all-reduces per
    layer within the TP group sized to one NVLink domain.  Here a TP
    group = 3 adjacent tiles of a row segment (8 groups).  v2: chunk =
    64 KiB; pir ~1.27e-3 => ~0.65 flit/cyc per intra-group link.
    """
    r, nbytes = (0.00127, 65536) if v2 else (0.40, LINE)
    flows = []
    for row in range(ROWS):
        for half in (0, 1):
            g = [nid(row, 3 * half + c) for c in range(3)]
            flows += [(s, d, r, nbytes) for s, d in ring_edges(g)]
    note = [
        "TP=3 tensor-parallel ring all-reduce, 8 groups (row segments).",
        "Anchor: Megatron-LM 2 all-reduces per layer within the TP group.",
        "Per-pair: event PIR %.6f x %d B (%d lines => %.2f flit/cyc"
        " intra-group request wire); vertical links idle."
        % (r, nbytes, nbytes // LINE, r * nbytes / LINE),
    ]
    return flows, note


def sc_pp4_1f1b_pipeline(v2):
    """Pipeline-parallel activations/gradients, PP=4 stages x DP=6.

    Real system: Megatron-LM 1F1B (PipeDream-Flush) / GPipe: each stage
    boundary streams forward activations (i -> i+1) and backward
    activation-gradients (i+1 -> i) for a train of microbatches.  v2:
    one activation tensor = 128 KiB (1024 lines); pir ~3.4e-4 => ~0.35
    flit/cyc per stage boundary in each direction.
    """
    r, nbytes = (0.000342, 131072) if v2 else (0.20, LINE)
    flows = []
    for c in range(COLS):
        for row in range(ROWS - 1):
            flows.append((nid(row, c), nid(row + 1, c), r, nbytes))
            flows.append((nid(row + 1, c), nid(row, c), r, nbytes))
    note = [
        "PP=4 pipeline (stage = mesh row) x DP=6 (column = replica), 1F1B.",
        "Anchor: Megatron-LM 1F1B / PipeDream-Flush.",
        "Per-boundary: event PIR %.6f x %d B (%d lines => %.2f flit/cyc"
        " each way)." % (r, nbytes, nbytes // LINE, r * nbytes / LINE),
        "Pure vertical column traffic; horizontal links idle.",
    ]
    return flows, note


def sc_moe_alltoall_uniform(v2):
    """MoE / DLRM all-to-all, balanced.

    Real systems: Switch Transformer & GShard expert-parallel all-to-all
    (token dispatch), Meta DLRM embedding shuffle.  Every EP rank splits
    its token batch over all 23 other ranks.  v2: one dispatch = 16 KiB
    (128 lines) per peer; per-flow pir ~1.02e-4 keeps each source's
    total request wire near 0.30 flit/cyc (23 peers).
    """
    total, nbytes = (0.30, 16384) if v2 else (0.40, LINE)
    p = round(total * LINE / nbytes / (len(ACTIVE) - 1), 6)
    flows = []
    for s in ACTIVE:
        for d in ACTIVE:
            if d != s:
                flows.append((s, d, p, nbytes))
    note = [
        "MoE expert-parallel all-to-all (dispatch), balanced routing.",
        "Anchor: Switch Transformer / GShard all-to-all; Meta DLRM",
        "embedding all-to-all. %d flows per source, event PIR %.6f x"
        " %d B each." % (len(ACTIVE) - 1, p, nbytes),
        "Per-source request wire: %.2f flit/cyc (combine doubles it:"
        " --table-scale=2)." % (p * (len(ACTIVE) - 1) * nbytes / LINE),
    ]
    return flows, note


def sc_moe_alltoall_hot_experts(v2):
    """MoE all-to-all with hot experts (measured load imbalance).

    Real systems: DeepSeek-V3 / Mixtral-style MoE: a small fraction of
    experts absorbs a disproportionate share of tokens.  Model: 75% of
    each source's dispatch spread uniformly over the 23 peers, 25%
    concentrated on 4 hot expert ranks (hot receive ~2.2x the mean
    rank's rate).  v2: one dispatch = 16 KiB per peer; per-source total
    request wire 0.20 flit/cyc.
    """
    total, nbytes = (0.20, 16384) if v2 else (0.20, LINE)
    hot_frac = 0.25
    hot = [nid(0, 2), nid(1, 5), nid(2, 2), nid(3, 3)]
    base = round(total * (1 - hot_frac) * LINE / nbytes /
                 (len(ACTIVE) - 1), 6)
    extra = round(total * hot_frac * LINE / nbytes / len(hot), 6)
    flows = []
    for s in ACTIVE:
        for d in ACTIVE:
            if d == s:
                continue
            flows.append((s, d, round(base + (extra if d in hot else 0), 6),
                          nbytes))
    note = [
        "MoE all-to-all with hot experts (dispatch), per-source request"
        " wire %.2f flit/cyc." % total,
        "Anchor: DeepSeek-V3 / Mixtral expert load imbalance.",
        "Hot expert ranks %s: base %.6f + extra %.6f; others %.6f;"
        " %d B per dispatch." % (hot, base, extra, base, nbytes),
    ]
    return flows, note


def sc_dp_hierarchical_allreduce(v2):
    """Two-level hierarchical all-reduce (intra-row + leader ring).

    Real systems: NCCL hierarchical all-reduce, BlueConnect (Cai et al.,
    2019), Horovod hierarchical.  Mapping: level 1 = ring within each
    row of 6; level 2 = ring over the 4 column-0 leaders.  v2: 64 KiB
    chunks; local pir ~1.17e-3 (0.60 flit/cyc per intra-row link),
    leader pir ~2.93e-4 (0.15 flit/cyc per leader link; 4:1 ratio).
    """
    r_loc, r_glob, nbytes = (0.00117, 0.000293, 65536) if v2 \
        else (0.30, 0.075, LINE)
    flows = []
    for row in range(ROWS):
        rowring = [nid(row, c) for c in range(COLS)]
        flows += [(s, d, r_loc, nbytes) for s, d in ring_edges(rowring)]
    leaders = [nid(r, 0) for r in range(ROWS)]
    flows += [(s, d, r_glob, nbytes) for s, d in ring_edges(leaders)]
    note = [
        "Two-level hierarchical DP all-reduce.",
        "Anchor: NCCL hierarchical / BlueConnect / Horovod.",
        "Local ring (row of 6): PIR %.6f x %d B => %.2f flit/cyc per"
        " link; leader ring (column 0): PIR %.6f => %.2f flit/cyc."
        % (r_loc, nbytes, r_loc * nbytes / LINE,
           r_glob, r_glob * nbytes / LINE),
    ]
    return flows, note


def sc_llama3_4d_composite(v2):
    """Composite 4D-parallel training snapshot (TP + PP + DP).

    Real system: LLaMA 3 pretraining ("The Llama 3 Herd of Models",
    2024): TP x CP x PP x DP.  Per layer TP runs 2 all-reduces (most
    frequent), each PP boundary streams activations/gradients per
    microbatch, DP all-reduces once per optimizer step (lowest rate).
    Scaled snapshot on 24 tiles: TP=3 (row segments), PP=4 (rows),
    DP=2 (row pairs 0-1 vs 2-3), CP=1.  v2 sizes: TP 64 KiB (0.45
    flit/cyc), PP 128 KiB (0.12), DP 128 KiB (0.03) per link.
    """
    r_tp, r_pp, r_dp = (0.000879, 0.000117, 0.0000293) if v2 \
        else (0.25, 0.06, 0.02)
    tp_bytes = 65536 if v2 else LINE
    pp_bytes = 131072 if v2 else LINE
    flows = []
    # TP: ring all-reduce inside each row segment of 3 (2 ARs per layer).
    for row in range(ROWS):
        for half in (0, 1):
            g = [nid(row, 3 * half + c) for c in range(3)]
            flows += [(s, d, r_tp, tp_bytes) for s, d in ring_edges(g)]
    # PP: activations down, gradients up, between adjacent rows.
    for c in range(COLS):
        for row in range(ROWS - 1):
            flows.append((nid(row, c), nid(row + 1, c), r_pp, pp_bytes))
            flows.append((nid(row + 1, c), nid(row, c), r_pp, pp_bytes))
    # DP: pairwise gradient exchange between the 2 replica groups.
    for c in range(COLS):
        for row in (0, 1):
            flows.append((nid(row, c), nid(row + 2, c), r_dp, pp_bytes))
            flows.append((nid(row + 2, c), nid(row, c), r_dp, pp_bytes))
    note = [
        "4D-parallel training composite: TP=3 + PP=4 + DP=2 on 24 tiles.",
        "Anchor: LLaMA 3 pretraining parallelism mix (TP x CP x PP x DP).",
        "Wire rates: TP %.2f flit/cyc (%d B), PP %.2f each way (%d B),"
        " DP %.2f (%d B)." % (
            r_tp * tp_bytes / LINE, tp_bytes,
            r_pp * pp_bytes / LINE, pp_bytes,
            r_dp * pp_bytes / LINE, pp_bytes),
    ]
    return flows, note


def sc_pd_disagg_kv_push(v2):
    """Disaggregated prefill/decode inference: KV-cache transfer (push).

    Real systems: Mooncake (Moonshot/Kimi KVCache-centric
    disaggregation), DistServe / vLLM split-prefill-decode: long prompts
    are prefilled on a prefill pool, the KV cache is WRITTEN across the
    fabric to the decode instance that continues the request.  Mapping:
    rows 0-1 = prefill pool, rows 2-3 = decode pool; each prefill node
    spreads its KV stream uniformly over the 12 decode nodes.  v2: one
    KV block = 256 KiB (2048 lines) per (src,dst) event; per-source
    request wire ~0.22 flit/cyc (southbound PUTX stream + equal
    northbound WB_ACK).
    """
    total, nbytes = (0.22, 262144) if v2 else (0.20, LINE)
    prefill = [nid(r, c) for r in (0, 1) for c in range(COLS)]
    decode = [nid(r, c) for r in (2, 3) for c in range(COLS)]
    p = round(total * LINE / nbytes / len(decode), 6)
    flows = [(s, d, p, nbytes) for s in prefill for d in decode]
    note = [
        "Disaggregated inference (push): prefill(rows 0-1) --KV write-->"
        " decode(rows 2-3).",
        "Anchor: Mooncake (Kimi), DistServe split prefill/decode.",
        "Per (src,dst): event PIR %.6f x %d B (%d lines); per-source"
        " request wire %.2f flit/cyc southbound, same WB_ACK rate"
        " northbound." % (p, nbytes, nbytes // LINE, total),
    ]
    return flows, note


def sc_pd_disagg_kv_pull(v2):
    """Disaggregated prefill/decode inference: KV-cache transfer (pull).

    Same geometry as the push variant, but the decode side READS its KV
    blocks from the prefill-side memory (DistServe-style KV reader, or
    a decode node resuming a migrated session): one burst READ request
    per KV block (single GETX control flit) and the dir streams the
    DataLength = 256 KiB DATA reply back (2048 beats, each beat
    arbitrating independently under flit-datagram).  Exercises the v2
    R-flow path: request wire = pir (1 flit/event), response wire =
    pir * 2048 flits/cyc per flow.
    """
    total, nbytes = (0.22, 262144) if v2 else (0.20, LINE)
    decode = [nid(r, c) for r in (2, 3) for c in range(COLS)]
    prefill = [nid(r, c) for r in (0, 1) for c in range(COLS)]
    p = round(total * LINE / nbytes / len(prefill), 6)
    flows = [(s, d, p, nbytes) for s in decode for d in prefill]
    note = [
        "Disaggregated inference (pull): decode(rows 2-3) --KV read-->"
        " prefill(rows 0-1).",
        "Anchor: DistServe / vLLM KV reader; same pool geometry as the"
        " push variant.",
        "Per (src,dst): event PIR %.6f x %d B; per-source request wire"
        " %.6f flit/cyc northbound (GETX), response wire %.2f flit/cyc"
        " southbound (2048-beat DATA streams)."
        % (p, nbytes, p * len(prefill), p * len(prefill) * nbytes / LINE),
    ]
    return flows, note


SCENARIOS = {
    "dp_ring_allreduce_24.tbl": sc_dp_ring_allreduce,
    "tp3_local_allreduce.tbl": sc_tp3_local_allreduce,
    "pp4_1f1b_pipeline.tbl": sc_pp4_1f1b_pipeline,
    "moe_alltoall_uniform.tbl": sc_moe_alltoall_uniform,
    "moe_alltoall_hot_experts.tbl": sc_moe_alltoall_hot_experts,
    "dp_hierarchical_allreduce.tbl": sc_dp_hierarchical_allreduce,
    "llama3_4d_composite.tbl": sc_llama3_4d_composite,
    "pd_disagg_kv_push.tbl": sc_pd_disagg_kv_push,
    "pd_disagg_kv_pull.tbl": sc_pd_disagg_kv_pull,
}
# Legacy single-line companions (v1 pirs, bytes = 128) for back-compat
# with the pre-v2 baselines.  pd_disagg_kv_transfer.tbl keeps its old
# name so existing commands keep working.
SCENARIOS_B128 = {
    "dp_ring_allreduce_24_b128.tbl": sc_dp_ring_allreduce,
    "tp3_local_allreduce_b128.tbl": sc_tp3_local_allreduce,
    "pp4_1f1b_pipeline_b128.tbl": sc_pp4_1f1b_pipeline,
    "moe_alltoall_uniform_b128.tbl": sc_moe_alltoall_uniform,
    "moe_alltoall_hot_experts_b128.tbl": sc_moe_alltoall_hot_experts,
    "dp_hierarchical_allreduce_b128.tbl": sc_dp_hierarchical_allreduce,
    "llama3_4d_composite_b128.tbl": sc_llama3_4d_composite,
    # v1 name preserved: the old push table, single-line payload.
    "pd_disagg_kv_transfer.tbl": sc_pd_disagg_kv_push,
}

# Transaction type per table, written as the 'rw' column of every flow
# line.  "W" = write: fire-and-forget (one PUTX carrying the line + the
# dir's WB_ACK completes it; v2: the burst is DMA-split into
# single-line writes, each with its own WB_ACK).  "R" = read: fetch-only
# (GETX + DATA; v2: one burst GETX + a DataLength = bytes DATA reply).
RW_TYPES = {fname: "R" if "pull" in fname else "W"
            for fname in list(SCENARIOS) + list(SCENARIOS_B128)}


def validate(flows, fname):
    seen = set()
    src_sum = defaultdict(float)
    dst_sum = defaultdict(float)
    for s, d, p, b in flows:
        for n in (s, d):
            if n not in ACTIVE:
                raise ValueError("%s: id %d inactive" % (fname, n))
        if s == d:
            raise ValueError("%s: self-loop %d" % (fname, s))
        if (s, d) in seen:
            raise ValueError("%s: duplicate (%d,%d)" % (fname, s, d))
        if not 0.0 <= p <= 1.0:
            raise ValueError("%s: pir %g outside [0,1]" % (fname, p))
        if b % LINE != 0 or b < LINE or b > (16 << 20):
            raise ValueError("%s: bytes %d not a multiple of %d in"
                             " [%d, 16MiB]" % (fname, b, LINE, LINE))
        seen.add((s, d))
        src_sum[s] += p
        dst_sum[d] += p
    for s, tot in src_sum.items():
        if tot > 1.0 + 1e-9:
            raise ValueError("%s: src %d pir sum %g > 1" % (fname, s, tot))
    return src_sum, dst_sum


def wire_rates(flows, rw):
    """(max src request wire, max dst request wire, max dst response
    wire) in flits/cyc.  W: request = pir * lines (PUTX stream), the
    response (WB_ACK) mirrors it.  R: request = pir (GETX), response =
    pir * lines (DATA beats)."""
    src_req = defaultdict(float)
    dst_req = defaultdict(float)
    dst_rsp = defaultdict(float)
    for s, d, p, b in flows:
        lines = b // LINE
        if rw == "W":
            src_req[s] += p * lines
            dst_req[d] += p * lines
        else:
            src_req[s] += p
            dst_rsp[d] += p * lines
    return (max(src_req.values()),
            max(dst_req.values()) if dst_req else 0.0,
            max(dst_rsp.values()) if dst_rsp else 0.0)


def emit(outdir, fname, gen, v2):
    flows, note = gen(v2)
    src_sum, dst_sum = validate(flows, fname)
    rw = RW_TYPES[fname]
    path = os.path.join(outdir, fname)
    with open(path, "w") as f:
        f.write("# %s\n" % fname)
        for line in note:
            f.write("# %s\n" % line)
        f.write("# rw column: R = read (burst GETX + DATA reply);"
                " W = write (DMA-split single lines, PUTX + WB_ACK each)\n")
        f.write("# src dst rw pir [bytes]\n")
        for s, d, p, b in flows:
            f.write("%d %d %s %.6f %d\n" % (s, d, rw, p, b))
    srq, drq, drs = wire_rates(flows, rw)
    print("%-36s %4d flows | event PIR/src max %.6f | wire flit/cyc:"
          " src-req %.2f dst-req %.2f dst-rsp %.2f" % (
              fname, len(flows), max(src_sum.values()), srq, drq, drs))


def main():
    outdir = sys.argv[1] if len(sys.argv) > 1 else os.path.dirname(
        os.path.abspath(__file__))
    os.makedirs(outdir, exist_ok=True)
    print("active mesh: %d nodes, ids %s" % (len(ACTIVE), ACTIVE))
    print("== table v2 (payload-real) ==")
    for fname, gen in sorted(SCENARIOS.items()):
        emit(outdir, fname, gen, v2=True)
    print("== legacy single-line (v1 pirs, bytes = 128) ==")
    for fname, gen in sorted(SCENARIOS_B128.items()):
        emit(outdir, fname, gen, v2=False)


if __name__ == "__main__":
    main()
