#!/usr/bin/env python3
"""Build a denser trace window by scaling an existing one (S -> k*S).

The xy trace family (traffic/trace/noc-trace-4x6-xy) encodes tokens-per-step as
S in the window name; s1 -> s4 is a *density* scale, not a re-timing.  This
tool reproduces the measured s1 -> s4 scaling rules so a window can be lifted
from s4 to s16 (k=4) or s32 (k=8) without hand-writing tens of thousands of
records:

  (a) REPLICATE  -- ops whose message count grew exactly x4 from s1 to s4 while
      the per-message payload stayed constant (one independent message per
      token): A16, M07, M08, and the small 12 B unicast legs of M05.  Each copy
      keeps the base payload and IDENTICAL `after` deps (same-msg deps point at
      the copy's own records, external deps at copy 0), so copies sit at the
      same lclock exactly like the 4 parallel A16 copies already present in
      s4-layer-a (verified: t001529..t001630 style shared dep lists).

  (b) SCALE_BYTES -- every other message keeps its topology/record count and
      multiplies its per-hop payload by k (M05 reduces, A03 broadcasts, A20/A21
      large unicasts, ...).  Net link bytes grow xk, matching s1 -> s4.

  (c) MULTICAST PACKETIZATION -- a multicast payload rides the in-router fork
      buffer, whose admission is `0 < flits <= multicast_max_packet_flits`
      (32 flits = 4096 B, a HARD limit: a longer packet is refused forever,
      see docs/multicast-reduction-router-impl.md 2.3).  s4 keeps every
      multicast <= 3168 B; scaled payloads above 4096 B are therefore split
      into ceil(bytes/4096) chunk messages with the same dst set, route and
      deps (payload distributed evenly).  Unicast/reduce bursts have no such
      cap (NetworkInterface sizes data-class messages by DataLength).

Everything else (XY routes, roles, joins, stage/op, per-router send order with
copies inserted right after their base record) is copied verbatim, so the plan
compiler's gates (EXACT reconciliation, adjacency, F16/F17 XY ordering, CDG
acyclicity) see a window built exactly like the shipped s4 windows.

Usage:
  python3 tools/trace_plan/scale_trace_window.py \
      --base traffic/trace/noc-trace-4x6-xy/s4-layer-a --target-s 16 \
      --out traffic/trace/noc-trace-4x6-xy/s16-layer-a
"""
import argparse
import collections
import csv
import json
import os
import re
import sys

FLIT_BYTES = 128
# Fork-buffer packet cap for fan-out (multicast) messages.
# `multicast_max_packet_flits` is 32 (4096 B) and is a HARD admission limit,
# but that is not the usable limit: the fork buffer admits a whole packet
# atomically (`multicast_admission_policy=full_packet`) into a 64-flit
# (`multicast_buffer_capacity`) buffer, so 23-flit packets leave room for only
# two residents and the third waits in the link with HOL blocking.  At dense
# (>=s16) load the reservations stop draining and the port wedges forever
# (see trace-replay-spec.md 11.7 + log probes).  16 flits (2048 B) keeps four
# residents per input port and replays losslessly with the default branch tap.
MCAST_MAX_PACKET_BYTES = 2048           # 16 flits = 1/4 of the 64-flit buffer
REPLICATE_OPS = {"A16", "M07", "M08"}   # + M05 unicast legs, see is_replicate()


def fatal(msg):
    sys.stderr.write("scale_trace_window: %s\n" % msg)
    sys.exit(1)


def load_window(window):
    with open(os.path.join(window, "records.csv")) as f:
        recs = list(csv.DictReader(f))
    with open(os.path.join(window, "messages.csv")) as f:
        msgs_raw = list(csv.DictReader(f))
    if not recs:
        fatal("%s: empty records.csv" % window)
    msgs = {}
    for m in msgs_raw:
        msgs[m["msg"]] = m
    return recs, msgs


def is_replicate(msg):
    """(a): copies x k, payload unchanged.  Everything else byte-scales."""
    if msg["op"] in REPLICATE_OPS:
        return True
    if msg["op"] == "M05" and msg["kind"] == "unicast":
        return True
    return False


def chunk_split(nbytes, limit):
    """Split nbytes into the fewest chunks of <= limit bytes, evenly."""
    n = max(1, -(-nbytes // limit))
    base, rem = divmod(nbytes, n)
    return [base + 1 if i < rem else base for i in range(n)]


def variants_for(msg, k):
    """Per base message: [(variant index, per-hop bytes)]."""
    if is_replicate(msg):
        return [(v, int(msg["bytes"])) for v in range(k)]
    payload = int(msg["bytes"]) * k
    if msg["kind"] == "multicast" and payload > MCAST_MAX_PACKET_BYTES:
        return list(enumerate(chunk_split(payload, MCAST_MAX_PACKET_BYTES)))
    return [(0, payload)]


def scale(base_dir, k, out_dir, base_s, target_s):
    recs, msgs = load_window(base_dir)
    for i, r in enumerate(recs):
        r["_idx"] = i

    # variant list per base message, in records.csv (= lclock) order
    variants = {}
    for r in recs:
        if r["msg"] not in variants and r["msg"] not in msgs:
            fatal("record %s references unknown msg %s" % (r["rec"], r["msg"]))
        variants.setdefault(r["msg"], None)
    order = []
    for r in recs:
        if r["msg"] not in order:
            order.append(r["msg"])
    for m in order:
        variants[m] = variants_for(msgs[m], k)

    mcast_chunks = sum(len(variants[m]) for m in order
                       if "multicast" in msgs[m]["kind"] and len(variants[m]) > 1)

    # new message ids, in first-record order
    new_msg_id = {}
    new_msgs = []
    for i, m in enumerate(order):
        src = msgs[m]
        for v, nbytes in variants[m]:
            mid = "m%05d" % (len(new_msgs) + 1)
            new_msg_id[(m, v)] = mid
            new_msgs.append({
                "msg": mid, "kind": src["kind"], "stage": src["stage"],
                "op": src["op"], "src": src["src"], "dst": src["dst"],
                "bytes": str(nbytes), "records": src["records"],
                "routers": src["routers"],
                "lclock_first": src["lclock_first"],
                "lclock_last": src["lclock_last"],
            })

    # base record -> (msg, variant) -> new record dict
    nvar = {m: len(variants[m]) for m in order}
    key_of = {}
    new_recs = []
    for r in recs:
        m = r["msg"]
        for v, nbytes in variants[m]:
            nr = {
                "router": r["router"], "seq": None, "rec": None,
                "msg": new_msg_id[(m, v)],
                "kind": r["kind"], "role": r["role"],
                "src": r["src"], "dst": r["dst"], "next": r["next"],
                "bytes": str(nbytes), "joins": r["joins"],
                "after": r["after"], "lclock": r["lclock"],
                "stage": r["stage"], "op": r["op"],
                "_key": (r["rec"], v),
            }
            key_of[(r["rec"], v)] = nr
            new_recs.append(nr)

    # remap deps: same-msg -> own variant, external -> copy 0 (chunk 0)
    msg_of = {r["rec"]: r["msg"] for r in recs}
    for r in recs:
        m = r["msg"]
        deps = [t for t in r["after"].split(";") if t]
        for v in range(nvar[m]):
            nr = key_of[(r["rec"], v)]
            out = []
            for d in deps:
                if d not in msg_of:
                    fatal("rec %s deps on unknown %s" % (r["rec"], d))
                tgt = (d, v) if msg_of[d] == m else (d, 0)
                if tgt not in key_of:
                    fatal("dep %s of %s has no variant %d" % (d, r["rec"], tgt[1]))
                out.append(tgt)
            nr["_deps"] = out

    # per-router send order: base seq order, copies/chunks right after the base
    by_router = collections.defaultdict(list)
    for r in recs:
        by_router[r["router"]].append(r)
    for rt, group in by_router.items():
        group.sort(key=lambda x: int(x["seq"]))
    seq_of = {}
    for rt, group in by_router.items():
        s = 0
        for r in group:
            for v in range(nvar[r["msg"]]):
                s += 1
                seq_of[(r["rec"], v)] = s
    for nr in new_recs:
        nr["seq"] = seq_of[nr["_key"]]

    # records.csv order = (lclock, router, seq); ids assigned in that order
    new_recs.sort(key=lambda x: (int(x["lclock"]), x["router"], x["seq"]))
    for i, nr in enumerate(new_recs):
        nr["rec"] = "t%06d" % (i + 1)
    for nr in new_recs:
        nr["after"] = ";".join(key_of[t]["rec"] for t in nr["_deps"])

    # ---- write the window -------------------------------------------------
    os.makedirs(os.path.join(out_dir, "routers"), exist_ok=True)

    def dump(path, header, rows, cols):
        with open(path, "w", newline="") as f:
            w = csv.writer(f, lineterminator="\n")
            w.writerow(header)
            for row in rows:
                w.writerow([row[c] for c in cols])

    rec_cols = ["router", "seq", "rec", "msg", "kind", "role", "src", "dst",
                "next", "bytes", "joins", "after", "lclock", "stage", "op"]
    dump(os.path.join(out_dir, "records.csv"),
         ["router", "seq", "rec", "msg", "kind", "role", "src", "dst", "next",
          "bytes", "joins", "after", "lclock", "stage", "op"],
         new_recs, rec_cols)

    dump(os.path.join(out_dir, "messages.csv"),
         ["msg", "kind", "stage", "op", "src", "dst", "bytes", "records",
          "routers", "lclock_first", "lclock_last"],
         new_msgs,
         ["msg", "kind", "stage", "op", "src", "dst", "bytes", "records",
          "routers", "lclock_first", "lclock_last"])

    for rt in sorted(by_router):
        rows = sorted([r for r in new_recs if r["router"] == rt],
                      key=lambda x: int(x["seq"]))
        dump(os.path.join(out_dir, "routers", rt + ".csv"),
             ["seq"] + rec_cols[2:], rows, rec_cols[1:])  # no router col

    link = collections.defaultdict(lambda: [0, 0])
    for r in new_recs:
        k2 = "%s>%s" % (r["router"], r["next"])
        link[k2][0] += 1
        link[k2][1] += int(r["bytes"])
    with open(os.path.join(out_dir, "links.csv"), "w", newline="") as f:
        w = csv.writer(f, lineterminator="\n")
        w.writerow(["link", "records", "bytes"])
        for k2, v in link.items():
            w.writerow([k2, v[0], v[1]])

    msgs_by_kind = collections.Counter(m["kind"] for m in new_msgs)
    summary = {
        "messages": len(new_msgs),
        "records": len(new_recs),
        "routers": len(by_router),
        "messages_by_kind": dict(msgs_by_kind),
        "records_by_kind": dict(collections.Counter(r["kind"] for r in new_recs)),
        "records_by_role": dict(collections.Counter(r["role"] for r in new_recs)),
        "bytes_on_links": sum(int(r["bytes"]) for r in new_recs),
        "lclock_max": max(int(r["lclock"]) for r in new_recs),
        "messages_by_stage_op": dict(collections.Counter(
            "%s/%s" % (m["stage"], m["op"]) for m in new_msgs)),
    }
    bso = collections.Counter()
    for r in new_recs:
        bso["%s/%s" % (r["stage"], r["op"])] += int(r["bytes"])
    summary["bytes_by_stage_op"] = dict(bso)
    with open(os.path.join(out_dir, "summary.json"), "w") as f:
        json.dump(summary, f, indent=2)
        f.write("\n")

    # ---- scaling report ---------------------------------------------------
    base_by_op = collections.Counter(msgs[m]["op"] for m in order)
    new_by_op = collections.Counter(m["op"] for m in new_msgs)
    rep = []
    rep.append("dense window %s: S %d -> %d (x%d), base %s"
               % (os.path.basename(out_dir.rstrip("/")), base_s, target_s, k,
                  os.path.basename(base_dir.rstrip("/"))))
    rep.append("records %d, messages %d, link bytes %d (x%.3f), lclock_max %d, "
               "multicast chunk messages %d"
               % (len(new_recs), len(new_msgs),
                  summary["bytes_on_links"],
                  summary["bytes_on_links"] / float(
                      sum(int(r["bytes"]) for r in recs)),
                  summary["lclock_max"], mcast_chunks))
    rep.append("%-6s %10s %10s  %s" % ("op", "msgs(s4)", "msgs(new)", "mode"))
    for op in sorted(base_by_op):
        modes = {("replicate" if is_replicate(msgs[m]) else "bytes")
                 for m in order if msgs[m]["op"] == op}
        rep.append("%-6s %10d %10d  %s" % (op, base_by_op[op], new_by_op[op],
                                           "+".join(sorted(modes))))
    report = "\n".join(rep) + "\n"
    with open(os.path.join(out_dir, "scale_report.txt"), "w") as f:
        f.write(report)
    sys.stdout.write(report)


def main():
    global MCAST_MAX_PACKET_BYTES, FLIT_BYTES
    ap = argparse.ArgumentParser()
    ap.add_argument("--base", required=True, help="source window dir (s4-...)")
    ap.add_argument("--target-s", type=int, required=True,
                    help="tokens-per-step of the new window (16 or 32)")
    ap.add_argument("--base-s", type=int, default=0,
                    help="tokens-per-step of the source (default: from dir name)")
    ap.add_argument("--out", required=True, help="output window dir")
    ap.add_argument("--flit-bytes", type=int, default=FLIT_BYTES)
    ap.add_argument("--mcast-max-bytes", type=int,
                    default=MCAST_MAX_PACKET_BYTES,
                    help="fan-out packet cap in bytes (default 2048 = 16 flits; "
                         "32 flits is the hard ForkBufferTable limit but "
                         "deadlocks at >=s16 under branch taps, see spec 11.7)")
    args = ap.parse_args()

    FLIT_BYTES = args.flit_bytes
    MCAST_MAX_PACKET_BYTES = args.mcast_max_bytes

    base_s = args.base_s
    if not base_s:
        m = re.search(r"(?:^|/)s(\d+)-layer-", args.base.rstrip("/"))
        if not m:
            fatal("cannot infer S from %r: pass --base-s" % args.base)
        base_s = int(m.group(1))
    if args.target_s % base_s:
        fatal("target S %d is not a multiple of base S %d"
              % (args.target_s, base_s))
    k = args.target_s // base_s
    if k < 2:
        fatal("k=%d: nothing to scale" % k)
    for w in ("records.csv", "messages.csv", "links.csv", "summary.json"):
        if not os.path.exists(os.path.join(args.base, w)):
            fatal("%s: missing %s" % (args.base, w))
    scale(args.base, k, args.out, base_s, args.target_s)


if __name__ == "__main__":
    main()
