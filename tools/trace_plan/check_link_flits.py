#!/usr/bin/env python3
"""Per-link flit fidelity check for a trace-replay run.

Compares the runtime flit count of every inter-router link against the
static per-link record count in the window's ``links.csv`` (aggregate
figures are not sufficient: a fan-out that takes a wrong turn can keep the
totals while shifting flits between links).

The runtime count of a link is
``system.ruby.network.int_links<NNN>.network_link.flits`` and its endpoints
come from the ``[system.ruby.network.int_links<NNN>]`` section of the
run's ``config.ini`` (``src_node`` / ``dst_node``).  The window side is
``links.csv`` with rows ``r<row>c<col>>r<row>c<col>,records,bytes``.

The static side is rebuilt from ``records.csv`` (one row per record, with
``bytes`` and its ``next`` hop): a record occupies ``ceil(bytes/flit_bytes)``
flits on the link ``router -> next``, ``flit_bytes`` being the run's
``ni_flit_size`` (128 B here); when the run set ``data_header_flit=True``
every record additionally pays one header flit (``ceil(bytes/flit)+1``,
matching NetworkInterface::flitisizeMessage in that mode).  links.csv is
cross-checked against that rebuild first (records + bytes per link, exactly
what the plan compiler wrote), so a stale/edited links.csv cannot pass
silently.

Usage:
  python3 tools/trace_plan/check_link_flits.py <stats.txt> <config.ini> \
      <window-dir>

Exit status 0 iif every link matches exactly (and no link is present on
just one side).
"""

import csv
import math
import re
import sys


def parse_config(path):
    """{link_name: (src_router_id, dst_router_id)} + grid geometry."""
    links = {}
    num_rows = 0
    flit_bytes = 128           # fallback; overridden by ni_flit_size=
    data_header_flit = False
    cur = None
    with open(path) as f:
        for line in f:
            m = re.match(r"^\[system\.ruby\.network\.(int_links[0-9]+)\]$",
                         line.strip())
            if m:
                cur = m.group(1)
                links[cur] = [None, None]
                continue
            if line.startswith("["):
                cur = None
                continue
            m = re.match(r"^num_rows=([0-9]+)$", line.strip())
            if m:
                num_rows = int(m.group(1))
                continue
            m = re.match(r"^ni_flit_size=([0-9]+)$", line.strip())
            if m and flit_bytes == 128:
                flit_bytes = int(m.group(1))
                continue
            m = re.match(r"^data_header_flit=([Tt]rue|[Ff]alse)$", line.strip())
            if m:
                data_header_flit = (m.group(1).lower() == "true")
                continue
            if cur is None:
                continue
            m = re.match(r"^(src_node|dst_node)=(.*)$", line.strip())
            if not m:
                continue
            side = 0 if m.group(1) == "src_node" else 1
            rm = re.search(r"routers([0-9]+)$", m.group(2))
            if rm:
                links[cur][side] = int(rm.group(1))
    grid = {k: tuple(v) for k, v in links.items() if None not in v}
    n_routers = 0
    with open(path) as f:
        for line in f:
            if re.match(r"^\[system\.ruby\.network\.routers[0-9]+\]$",
                        line.strip()):
                n_routers += 1
    cols = (n_routers // num_rows) if num_rows and n_routers else 0
    return grid, cols, flit_bytes, data_header_flit


def parse_flits(path):
    """{link_name: flits} from stats.txt."""
    out = {}
    pat = re.compile(
        r"^system\.ruby\.network\.(int_links[0-9]+)\.network_link\.flits\s+"
        r"([0-9]+)")
    with open(path) as f:
        for line in f:
            m = pat.match(line)
            if m:
                out[m.group(1)] = int(m.group(2))
    return out


def parse_links_csv(path):
    """{('r0c0','r0c1'): (records, bytes)} from links.csv."""
    out = {}
    with open(path) as f:
        for row in csv.DictReader(f):
            src, dst = row["link"].split(">")
            out[(src, dst)] = (int(row["records"]), int(row["bytes"]))
    return out


def parse_records_csv(path, flit_bytes, data_header_flit=False):
    """{('r0c0','r0c1'): (records, bytes, flits)} from records.csv."""
    out = {}
    with open(path) as f:
        for row in csv.DictReader(f):
            key = (row["router"], row["next"])
            b = int(row["bytes"])
            acc = out.setdefault(key, [0, 0, 0])
            acc[0] += 1
            acc[1] += b
            flits = math.ceil(b / flit_bytes) if b else 1
            if data_header_flit:
                flits += 1
            acc[2] += flits
    return {k: tuple(v) for k, v in out.items()}


def node_name(router_id, cols):
    return "r%dc%d" % (router_id // cols, router_id % cols)


def main(stats, config, window):
    grid, cols, flit_bytes, data_header_flit = parse_config(config)
    flits = parse_flits(stats)
    links_csv = parse_links_csv("%s/links.csv" % window)
    static = parse_records_csv("%s/records.csv" % window, flit_bytes,
                               data_header_flit)

    errs = []
    # 0. internal consistency: records.csv must rebuild links.csv exactly
    if set(static) != set(links_csv):
        errs.append("records.csv link set != links.csv link set")
    for key in sorted(set(static) & set(links_csv)):
        recs, byte_sum, _ = static[key]
        if (recs, byte_sum) != links_csv[key]:
            errs.append("link %s>%s: records.csv (%d,%d) != links.csv (%d,%d)"
                        % (key[0], key[1], recs, byte_sum,
                           links_csv[key][0], links_csv[key][1]))

    # The fabric is wider than the emulated mesh (e.g. 4x8 fabric, 4x6
    # active): router ids are row-major over the FABRIC columns, while the
    # window names only the active nodes.  Inactive-mesh links carry no
    # traffic -- ignore them, but every window link must exist at runtime.
    active_names = set()
    for src, dst in static:
        active_names.add(src)
        active_names.add(dst)
    if not cols:
        print("FAIL: cannot derive the fabric column count from config")
        return 1

    got = {}
    inactive = 0
    missing_stats = []
    for name, (src, dst) in grid.items():
        sn, dn = node_name(src, cols), node_name(dst, cols)
        if sn not in active_names or dn not in active_names:
            inactive += 1
            continue
        if name not in flits:
            missing_stats.append(name)
            continue
        got[(sn, dn)] = flits[name]

    want = {k: v[2] for k, v in static.items()}
    if missing_stats:
        errs.append("no flit stat for %d links (e.g. %s)"
                    % (len(missing_stats), missing_stats[0]))
    only_stat = sorted(set(got) - set(want))
    only_csv = sorted(set(want) - set(got))
    for k in only_stat:
        errs.append("runtime-only link %s>%s (%d flits)" % (k[0], k[1], got[k]))
    for k in only_csv:
        errs.append("window-only link %s>%s (%d flits)" % (k[0], k[1], want[k]))
    for k in sorted(set(got) & set(want)):
        if got[k] != want[k]:
            errs.append("link %s>%s: runtime %d flits != window %d flits"
                        % (k[0], k[1], got[k], want[k]))

    print("flit size %d B%s; links: %d active runtime (%d inactive links "
          "ignored), %d in window; total flits %d vs %d"
          % (flit_bytes,
             " + 1 header flit per data-class message" if data_header_flit
             else "",
             len(got), inactive, len(want),
             sum(got.values()), sum(want.values())))
    if errs:
        for e in errs:
            print("  [FAIL] " + e)
        print("VERDICT: FAIL (%d differences)" % len(errs))
        return 1
    print("  [PASS] every link matches exactly")
    print("VERDICT: PASS")
    return 0


if __name__ == "__main__":
    if len(sys.argv) != 4:
        print(__doc__)
        sys.exit(2)
    sys.exit(main(*sys.argv[1:]))
