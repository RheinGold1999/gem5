#!/usr/bin/env python3
"""Summarize the AI-workload reference runs into a markdown table.

The offered load is read from the scenario's traffic table (next to this
script) and reported in TWO calibers:
  offered peak/src : pir sum of the BUSIEST source. The per-source rate of
                     the design anchor; in non-uniform scenarios (pp4,
                     dp_hier, llama3, moe_hot) sources inject at different
                     rates, and pd_disagg only has 12 injecting sources.
  offered avg/node : total pir / 24 active nodes -- the same denominator as
                     the accepted columns, so offer vs accepted is directly
                     comparable (they are equal iff every source is uniform).

Usage: python3 summarize_ai_runs.py [log/aigcic_noc/ai_workloads]
"""
import collections
import os
import re
import subprocess
import sys

BASE = sys.argv[1] if len(sys.argv) > 1 else "log/aigcic_noc/ai_workloads"
TABLE_DIR = os.path.dirname(os.path.abspath(__file__))
ACTIVE_NODES = 24
SCENARIOS = [
    "dp_ring_allreduce_24",
    "tp3_local_allreduce",
    "pp4_1f1b_pipeline",
    "moe_alltoall_uniform",
    "moe_alltoall_hot_experts",
    "dp_hierarchical_allreduce",
    "llama3_4d_composite",
    "pd_disagg_kv_transfer",
]
NODE_CYCLES = ACTIVE_NODES * 200000.0


def offered_load(name):
    """(peak per-source pir sum, avg per-node pir) from <name>.tbl."""
    path = os.path.join(TABLE_DIR, name + ".tbl")
    if not os.path.exists(path):
        return None, None
    per_src = collections.defaultdict(float)
    total = 0.0
    for ln in open(path):
        f = ln.split("#")[0].split()
        if len(f) < 4:          # comments / the header line
            continue
        per_src[int(f[0])] += float(f[3])
        total += float(f[3])
    if not per_src:
        return None, None
    return max(per_src.values()), total / ACTIVE_NODES

rows = []
for name in SCENARIOS:
    offered = offered_load(name)
    d = os.path.join(BASE, name)
    st = os.path.join(d, "stats.txt")
    if not os.path.exists(st):
        rows.append((name, "MISSING"))
        continue
    txt = open(st).read()

    def val(pattern):
        m = re.search(pattern, txt)
        return float(m.group(1)) if m else float("nan")

    def val0(pattern):
        # Message counters that may be entirely absent (gem5 omits
        # all-zero stats, e.g. GETX in an all-write table).
        m = re.search(pattern, txt)
        return float(m.group(1)) if m else 0.0

    # Accepted accesses: reads issue GETX, writes issue PUTX directly
    # (fire-and-forget, no fetch), so both counters must be summed.
    getx = val0(r"Directory_Controller\.GETX::total\s+(\S+)") \
        + val0(r"Directory_Controller\.GETX_XD::total\s+(\S+)")
    putx = val0(r"Directory_Controller\.PUTX::total\s+(\S+)") \
        + val0(r"Directory_Controller\.PUTX_XD::total\s+(\S+)")
    acc = getx + putx
    pkts = val(r"network\.packets_injected::total\s+(\S+)")
    ana = subprocess.run(
        ["python3", "perf_analysis/analyze_mesh_bw.py", st],
        capture_output=True, text=True).stdout
    hot = re.findall(r"(\d+\.\d+)% \(\s*\d+\.\d+ flits/cycle\)",
                     ana.split("10 busiest internal links")[1])
    netmed = re.search(r"network part MEDIAN\s*:\s*(\d+)", ana)
    med = re.search(r"flit lifetime MEDIAN\s*:\s*(\d+)", ana)
    p75 = re.search(r"flit lifetime P75\s*:\s*(\d+)", ana)
    rows.append((
        name, offered,
        acc / NODE_CYCLES, pkts / NODE_CYCLES,
        int(netmed.group(1)) if netmed else -1,
        int(med.group(1)) if med else -1,
        int(p75.group(1)) if p75 else -1,
        max(float(h) for h in hot) if hot else float("nan"),
    ))
    top = re.search(r"10 busiest internal links.*?\n  (.+)\n", ana)
    if top:
        rows[-1] = rows[-1] + (top.group(1).strip(),)

hdr = ("| scenario | offered peak/src | offered avg/node | "
       "acc. access (pkts/cyc/node) | "
       "acc. msgs (pkts/cyc/node) | NoC-lat p50 | lifetime p50 | "
       "lifetime p75 | hottest link |")
print(hdr)
print("|---|---|---|---|---|---|---|---|---|")
for r in rows:
    if len(r) == 2:
        print("| %s | %s |" % (r[0], r[1]))
        continue
    name, offered, acc, msgs, nmed, med, p75, hot = r[:8]
    peak, avgnode = offered
    top = r[8] if len(r) > 8 else ""
    print("| %s | %s | %s | %.3f | %.3f | %d | %d | %d | %.1f%% |"
          % (name,
             "n/a" if peak is None else "%.3f" % peak,
             "n/a" if avgnode is None else "%.3f" % avgnode,
             acc, msgs, nmed, med, p75, hot))
    if top:
        print("|  └ hottest: `%s` |" % top)
