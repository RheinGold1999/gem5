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
      <window-dir> [events.txt]

The optional ``events.txt`` (--trace-event-log) enables the write-ack
expectation: when the run set ``--trace-write-ack`` every popped relay
write returns one 1-flit RELAY_ACK on vnet2 from the pop router to the
injecting (master) router.  Because ``network_link.flits`` counts all
vnets, the expected runtime count becomes forward flits (records.csv)
PLUS one flit per link of every ack's XY path (E/W before N/S -- the
deterministic min-weight route of the shared routing table).  Acks whose
pop router equals the master router never cross an inter-router link.
Without ACK_ISSUE events in the log the check is unchanged (and if the
runtime then exceeds the window counts, a hint suggests the missing
events argument for an ack-mode run).

Exit status 0 iif every link matches exactly (and no link is present on
just one side).
"""

import collections
import csv
import math
import re
import sys


def parse_config(path):
    """{link_name: (src_router_id, dst_router_id)} + grid geometry.

    3ch fabrics (Mesh_XY_3ch) carry several parallel links per
    (src, dst) pair, one per channel, told apart by supported_vnets:
    {link_name: (src, dst, frozenset(vnets))}."""
    links = {}
    num_rows = 0
    flit_bytes = 128           # fallback; overridden by ni_flit_size=
    data_header_flit = False
    protocol = ""
    cur = None
    with open(path) as f:
        for line in f:
            m = re.match(r"^\[system\.ruby\.network\.(int_links[0-9]+)\]$",
                         line.strip())
            if m:
                cur = m.group(1)
                links[cur] = [None, None, frozenset()]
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
            m = re.match(r"^type=(\w+?)_L1Cache_Controller$", line.strip())
            if m:
                protocol = m.group(1)
                continue
            if cur is None:
                continue
            m = re.match(r"^(src_node|dst_node)=(.*)$", line.strip())
            if m:
                side = 0 if m.group(1) == "src_node" else 1
                rm = re.search(r"routers([0-9]+)$", m.group(2))
                if rm:
                    links[cur][side] = int(rm.group(1))
                continue
            m = re.match(r"^supported_vnets=(.*)$", line.strip())
            if m:
                links[cur][2] = frozenset(
                    int(v) for v in m.group(1).split())
    grid = {k: tuple(v) for k, v in links.items() if None not in v[:2]}
    n_routers = 0
    with open(path) as f:
        for line in f:
            if re.match(r"^\[system\.ruby\.network\.routers[0-9]+\]$",
                        line.strip()):
                n_routers += 1
    cols = (n_routers // num_rows) if num_rows and n_routers else 0
    return grid, cols, flit_bytes, data_header_flit, protocol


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


def xy_links(src, dst, cols):
    """Directed fabric links (src_id, dst_id) on the deterministic XY
    path src -> dst: row-align first (E/W), then column-align (N/S).
    Matches the min-weight tie-break of RoutingUnit::lookupRoutingTable
    over the E/W=1, N/S=2 weight table (the only candidate at a hop that
    needs both axes is the horizontal one)."""
    links = []
    r1, c1 = divmod(src, cols)
    r2, c2 = divmod(dst, cols)
    cur = src
    while c1 != c2:
        c1 += 1 if c2 > c1 else -1
        nxt = r1 * cols + c1
        links.append((cur, nxt))
        cur = nxt
    while r1 != r2:
        r1 += 1 if r2 > r1 else -1
        nxt = r1 * cols + c1
        links.append((cur, nxt))
        cur = nxt
    return links


def parse_ack_flows(events_path):
    """{(pop_router, master_router): n_acks} from the event log.

    ACK_ISSUE lines carry the tid of the acked injected stream and the
    pop site's router; the stream's first ISSUE line names the master
    (injecting tester's router).  Returns {} when the log has no acks
    (zero-response mode)."""
    issue_router = {}
    acks = collections.Counter()
    with open(events_path) as f:
        for line in f:
            if line.startswith("#"):
                continue
            t = line.split()
            if len(t) < 8:
                continue
            ev, tid, router = t[1], int(t[2]), int(t[7])
            if ev == "ISSUE":
                issue_router.setdefault(tid, router)
            elif ev == "ACK_ISSUE":
                acks[(router, issue_router.get(tid, -1))] += 1
    if (-1, -1) in acks or any(m < 0 for (_, m) in acks):
        print("WARN: some ACK_ISSUE tids had no ISSUE line; their ack "
              "paths are not counted")
    return {k: v for k, v in acks.items() if k[0] >= 0 and k[1] >= 0}


def main(stats, config, window, events=None):
    grid, cols, flit_bytes, data_header_flit, protocol = parse_config(config)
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
    chan_got = {}          # (src_name, dst_name, frozenset(vnets)) -> flits
    pairs = collections.Counter()
    inactive = 0
    missing_stats = []
    for name, (src, dst, vnets) in grid.items():
        sn, dn = node_name(src, cols), node_name(dst, cols)
        if sn not in active_names or dn not in active_names:
            inactive += 1
            continue
        if name not in flits:
            missing_stats.append(name)
            continue
        got[(sn, dn)] = got.get((sn, dn), 0) + flits[name]
        chan_got[(sn, dn, vnets)] = flits[name]
        pairs[(sn, dn)] += 1

    want = {k: v[2] for k, v in static.items()}

    # ---- write-ack expectation (--trace-write-ack; spec 12) ----
    ack_flows = parse_ack_flows(events) if events else {}
    ack_want = collections.Counter()
    n_acks = 0
    ack_hops = 0
    for (pop, master), n in ack_flows.items():
        n_acks += n
        for a, b in xy_links(pop, master, cols):
            ack_want[(node_name(a, cols), node_name(b, cols))] += n
            ack_hops += n
    if ack_flows:
        # acks ride the WR_RSP channel (vnet2) links; the expected runtime
        # count per link-pair is the sum over its channels
        for k, v in ack_want.items():
            want[k] = want.get(k, 0) + v
        print("write-ack: %d ack(s) over %d inter-router hop(s) "
              "(pop->master XY, 1 flit each)"
              % (n_acks, ack_hops))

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
             len(chan_got), inactive, len(want),
             sum(got.values()), sum(want.values())))

    # ---- per-channel breakdown (3ch fabric: >1 parallel link/pair) ----
    # Channel roles by protocol for W-only trace replay:
    #   AIGCIC_NOC : forward (RELAY_PUTX) on vnet0, acks on vnet2,
    #                the XD set {1,3} carries nothing
    #   AIGCIC_3CH : forward on vnet1 (WIDE), acks on vnet2 (WR_RSP),
    #                vnet0 (RD_REQ) carries nothing
    multi = [p for p, n in pairs.items() if n > 1]
    if multi:
        fwd_vnet = 1 if protocol == "AIGCIC_3CH" else 0
        ack_vnet = 2
        for (sn, dn, vnets), n in sorted(chan_got.items()):
            if pairs.get((sn, dn), 0) < 2:
                continue   # shared-fabric link, already covered above
            exp = 0
            if fwd_vnet in vnets:
                exp += static.get((sn, dn), (0, 0, 0))[2]
            if ack_vnet in vnets:
                exp += ack_want.get((sn, dn), 0)
            if n != exp:
                errs.append("channel %s>%s vnets=%s: runtime %d flits != "
                            "channel-expectation %d"
                            % (sn, dn, sorted(vnets), n, exp))
        print("3ch fabric: per-channel breakdown checked on %d pair(s) "
              "(forward vnet%d, ack vnet%d, protocol %s)"
              % (len(multi), fwd_vnet, ack_vnet, protocol or "?"))
    if errs:
        for e in errs:
            print("  [FAIL] " + e)
        if not ack_flows and all(
                got.get(k, 0) > v for k, v in want.items() if k in got):
            print("HINT: runtime exceeds the window on every common link "
                  "-- was this an --trace-write-ack run? Re-check with "
                  "the events.txt argument to add the ack expectation.")
        print("VERDICT: FAIL (%d differences)" % len(errs))
        return 1
    print("  [PASS] every link matches exactly")
    print("VERDICT: PASS")
    return 0


if __name__ == "__main__":
    if len(sys.argv) not in (4, 5):
        print(__doc__)
        sys.exit(2)
    sys.exit(main(*sys.argv[1:]))
