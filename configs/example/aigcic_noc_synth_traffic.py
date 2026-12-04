# Copyright (c) 2016 Georgia Institute of Technology
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
#
# Author: Tushar Krishna

import argparse
import math
import os
import sys

import m5
from m5.defines import buildEnv
from m5.objects import *
from m5.util import addToPath, fatal, warn
from m5.util.convert import toMemorySize

addToPath("../")

from common import Options
from ruby import Ruby


def reduction_trees_from_plan(plan_path):
    """One root reduction tree per merge-owner router of a compiled plan.

    A trace merge group (F record with more than one contributor) is reduced
    by the engine at the merge owner; the input unit there feeds the members
    as contributors.  The root's contributor slots are the four mesh input
    directions of that router, and the per-operation contributor count comes
    from the plan (via ReductionPacketMeta), so one tree serves 2- and
    3-member merges alike.  Returns the ';'-separated tree config string.
    """
    owners = set()
    with open(plan_path) as plan:
        for line in plan:
            if not line or line[0] in ("#", "M"):
                continue
            tok = line.split()
            if len(tok) < 9 or tok[1] != "F":
                continue
            n_ups = int(tok[8])
            n_abs = int(tok[9 + n_ups])
            if n_ups + n_abs > 1:
                owners.add(int(tok[2]))
    return ";".join(
        "tree=%d,router=%d,rank=0,parent=-,parent_router=-,"
        "children=*,local=0" % (r, r)
        for r in sorted(owners)
    )

# This script is tuned for the NULL_AIGCIC_NOC / NULL_AIGCIC_3CH builds
# (NULL/ISA-free, Ruby, PROTOCOL="AIGCIC_NOC" or "AIGCIC_3CH"). Its
# defaults (4x6 active mesh on a 4x8 fabric, xor_low_bit, ...) assume
# those binaries; refuse to run otherwise.
if buildEnv["PROTOCOL"] not in ("AIGCIC_NOC", "AIGCIC_3CH") \
        or not buildEnv["RUBY"] or any(
    buildEnv[k] for k in buildEnv if k.startswith("USE_") and k.endswith("_ISA")
):
    fatal(
        "aigcic_noc_synth_traffic.py requires a NULL_AIGCIC_NOC or "
        "NULL_AIGCIC_3CH build (Ruby enabled, no ISA). "
        "This binary has PROTOCOL=%s, RUBY=%s. "
        "Build with: scons build/NULL_AIGCIC_NOC/gem5.opt "
        "(or scons build/NULL_AIGCIC_3CH/gem5.opt)"
        % (buildEnv["PROTOCOL"], buildEnv["RUBY"])
    )

# Get paths we might need.  It's expected this file is in m5/configs/example.
config_path = os.path.dirname(os.path.abspath(__file__))
config_root = os.path.dirname(config_path)
m5_root = os.path.dirname(config_root)

parser = argparse.ArgumentParser()
Options.addNoISAOptions(parser)

parser.add_argument(
    "--synthetic",
    default="uniform_random",
    choices=[
        "uniform_random",
        "table",
        "trace",
        "tornado",
        "bit_complement",
        "bit_reverse",
        "bit_rotation",
        "neighbor",
        "shuffle",
        "transpose",
    ],
)

parser.add_argument(
    "--trace-plan",
    default=None,
    help="Compiled trace-replay plan for --synthetic=trace: the plan.txt "
         "produced by tools/trace_plan/compile_trace_plan.py from a trace "
         "window (e.g. traffic/trace/noc-trace-4x6/s1-layer-a/_plan/). "
         "Each tester injects the records it owns; the network hook "
         "relays bursts in-network; the scheduler owns the after/seq "
         "causality and chains window repetitions (--trace-repeat).",
)

parser.add_argument(
    "--trace-event-log",
    metavar="PATH",
    help="Optional per-record event log (ISSUE/ARRIVE/RELAY/TAP/LEG per "
         "line) for msg-granularity reconciliation "
         "(tools/trace_plan/reconcile_event_log.py).",
)
parser.add_argument(
    "--allow-unsafe-vcs1",
    action="store_true",
    default=False,
    help=argparse.SUPPRESS,
)
parser.add_argument(
    "--trace-tap-real",
    action="store_true",
    default=True,
    help="Deliver tap copies for real: a copy of the stream is ejected "
         "through the router's Local output port into the NI and the dir "
         "(the dir pops RELAY_PUTX silently).  With --no-trace-tap-real "
         "the delivery stays virtual (a scheduler event only).",
)
parser.add_argument(
    "--no-trace-tap-real",
    dest="trace_tap_real",
    action="store_false",
    help=argparse.SUPPRESS,
)
parser.add_argument(
    "--trace-tap-copy-mode",
    choices=["copybuf", "branch"],
    default="copybuf",
    help="Shape of a real tap copy at the router's Local output port.  "
         "'copybuf' (default): the copy is cloned into a "
         "PER-INPUT-PORT buffer at hook time and read by the local out NI at "
         "one flit per buffer per cycle, IN PARALLEL with the ordinary "
         "1 flit/cycle Local port -- the copy takes no out-VC, SA grant or "
         "credit (no-tap makespan is reproduced bit for bit), but it is "
         "causally free accounting.  'branch': the copy rides the in-router "
         "multicast engine "
         "as an extra LOCAL branch of the tapped packet (requires "
         "--enable-multicast): it shares the fork buffer with the other "
         "legs, then sends a real multi-flit packet through the Local output "
         "port with its own out-VC / credit / unified-arbitration turn -- "
         "the copy is a first-class packet, visible to the NI and to every "
         "network stat.  Both shapes require --trace-tap-real.",
)
parser.add_argument(
    "--trace-tap-copybuf-depth",
    type=int,
    default=32,
    metavar="FLITS",
    help="Depth of each per-input-port tap-copy buffer in "
         "--trace-tap-copy-mode=copybuf (default 32 flits).  A copy that "
         "finds its buffer full is dropped (counted in "
         "trace_tap_copy_buf_dropped): a pending copy never back-pressures "
         "the primary stream.",
)
parser.add_argument(
    "--trace-discipline",
    choices=["after-only", "burst-group"],
    default="after-only",
    help="Trace replay injection discipline (spec A3, "
         "trace-replay-spec.md 5.3): 'after-only' (DEFAULT, normative) -- "
         "every send record issues as soon as its own external after deps "
         "clear; seq order is a scan order only and there is no in-flight "
         "accounting. 'burst-group' (diagnostic, the pre-A3 behavior) "
         "additionally holds a READY record while another msg's burst "
         "group is in flight (rule b: same-msg groups pipeline, other "
         "msgs wait for the group to land; measured cost 1548/1349/4792/"
         "4666 held heads per window, median 35/52/100/105 cyc -- spec "
         "A3). Only valid with --synthetic=trace.",
)
parser.add_argument(
    "--trace-fanout-reinject",
    dest="trace_fanout_reinject",
    action="store_true",
    default=None,
    help="Replay plan fan-outs by ejecting at the fork router and having "
         "the owning tester re-inject every non-straight leg as its own "
         "stream (the legacy multicast-off semantics), instead of the "
         "in-router multicast engine.  DEFAULT ON when --enable-multicast "
         "is off; --enable-multicast switches the fan-out to the in-router "
         "fork engine and takes precedence.  The tap copy then takes the "
         "copybuf shape (branch requires the engine).",
)
parser.add_argument(
    "--no-trace-fanout-reinject",
    dest="trace_fanout_reinject",
    action="store_false",
    help=argparse.SUPPRESS,
)
parser.add_argument(
    "--trace-write-ack",
    action="store_true",
    default=None,
    help="Trace-replay write responses (trace-replay-spec.md 12): every "
         "popped UNICAST relay write returns one RELAY_ACK "
         "(control class, 1 flit, vnet2) to the stream's injecting L1 "
         "-- the default 'unicast' ack domain; --trace-ack-domain=all "
         "restores the v1 every-pop behavior (multicast/reduce/allreduce "
         "pops included). "
         "Multicast / reduce / allreduce records are fire-and-forget "
         "(no B response, counted by trace_ack_suppressed; spec 12.4). "
         "Not-wait semantics: the replay is never gated on acks; the "
         "final exit is held until every ack arrived (ACK_DRAIN). "
         "DEFAULT ON for --synthetic=trace (write-back traffic is part of "
         "the replayed workload), under both wormhole and datagram "
         "arbitration (the datagram combination is validated on all four "
         "windows, spec 12.7). Auto-disabled with a warning under "
         "--enable-multicast / --enable-reduction (fatal if asked there). "
         "Disable with --no-trace-write-ack (the frozen zero-response "
         "semantics, F9).",
)
parser.add_argument(
    "--no-trace-write-ack",
    dest="trace_write_ack",
    action="store_false",
    help=argparse.SUPPRESS,
)
parser.add_argument(
    "--trace-ack-domain",
    choices=["unicast", "all"],
    default="unicast",
    help="Write-ack domain (trace-replay-spec.md 12.4): 'unicast' "
         "(default) = only unicast records answer their popped relay "
         "write with a RELAY_ACK (multicast/reduce/allreduce are "
         "fire-and-forget, counted by trace_ack_suppressed); 'all' = "
         "EVERY popped relay write answers, multicast and reduce "
         "included (the pre-12.4 v1 semantics). Only meaningful with "
         "--trace-write-ack on; only valid with --synthetic=trace.",
)
parser.add_argument(
    "--trace-repeat",
    type=int,
    default=1,
    help="How many times to replay the trace window (repetitions never "
         "overlap: the next starts after every record of the previous one "
         "reached arrival completion, plus --inter-layer-cycles)",
)

parser.add_argument(
    "--inter-layer-cycles",
    type=int,
    default=0,
    help="Idle gap (cycles) between window repetitions, modelling "
         "inter-layer compute time",
)

parser.add_argument(
    "--traffic-table",
    default=None,
    help="Traffic-pattern table for --synthetic=table: each line "
         "'src_id dst_id [R|W] pir' (whitespace separated, '#' comments, "
         "one optional header line). The 3rd column picks the transaction "
         "type: R = read (fetch-only, GETX+Data; the clean line is dropped "
         "silently on replacement), W = write (fire-and-forget: PUTX carries "
         "the write, then WB_ACK; no fetch, no cached line); the legacy "
         "3-column format 'src_id dst_id pir' is still accepted and means "
         "W. pir in [0,1] is that (src,dst) pair's per-cycle packet "
         "injection probability; each source's pir sum must not exceed 1. "
         "In table mode --injectionrate is ignored. IDs are router ids and "
         "must lie inside the active region when --num-active-columns/rows "
         "is used.",
)

parser.add_argument(
    "--traffic-read-ratio",
    type=float,
    default=0.5,
    help="Probability that a generated access is a read (non-table modes "
         "only; table mode takes each flow's type from the table's 4th "
         "'rw' column instead). Reads are fetch-only (GETX + Data; the "
         "clean line is dropped silently on replacement, no PUTX/WB_ACK); "
         "writes additionally write the line back on replacement (GETX + "
         "Data + PUTX + WB_ACK). Default 0.5. Use 0 to reproduce the "
         "pre-r/w-split §6-era load (every access writes back).",
)

parser.add_argument(
    "--table-scale",
    type=float,
    default=1.0,
    help="Multiply every pir of --traffic-table by this factor (table "
         "mode only). This is the table-mode equivalent of sweeping "
         "--injectionrate: the scaled table is validated (pir <= 1 and "
         "per-source pir sum <= 1, fatal otherwise) and written to "
         "<outdir>/traffic_table_scaled.tbl so the simulated pattern is "
         "kept with the results. Default 1.0 (table used as-is).",
)

parser.add_argument(
    "-i",
    "--injectionrate",
    type=float,
    default=0.1,
    metavar="I",
    help="Injection rate in packets per cycle per node. \
                        Takes decimal value between 0 to 1 (eg. 0.225). \
                        Number of digits after 0 depends upon --precision.",
)

parser.add_argument(
    "--precision",
    type=int,
    default=3,
    help="Number of digits of precision after decimal point\
                        for injection rate",
)

parser.add_argument(
    "--sim-cycles", type=int, default=1000, help="Number of simulation cycles"
)

parser.add_argument(
    "--num-packets-max",
    type=int,
    default=-1,
    help="Stop injecting after --num-packets-max.\
                        Set to -1 to disable.",
)

parser.add_argument(
    "--single-sender-id",
    type=int,
    default=-1,
    help="Only inject from this sender.\
                        Set to -1 to disable.",
)

parser.add_argument(
    "--single-dest-id",
    type=int,
    default=-1,
    help="Only send to this destination.\
                        Set to -1 to disable.",
)

parser.add_argument(
    "--inj-vnet",
    type=int,
    default=0,
    choices=[-1, 0, 1, 2, 3],
    help="Only inject in this vnet. AIGCIC_NOC vnet usage: 0 = request "
                        "internal-die (default), 1 = request cross-die "
                        "(reserved), 2 = response internal-die, 3 = response "
                        "cross-die (reserved). Only vnet 0 has a receiving "
                        "agent (the DRAM controllers); -1 injects randomly "
                        "across all vnets.",
)

parser.add_argument(
    "--addr-layout",
    choices=["legacy", "mpu52"],
    default="mpu52",
    help="Address layout. mpu52 (default): MPU-Die "
         "52-bit node addressing (see below). legacy: [line_sel | dest | "
         "offset] "
         "with XOR-hash channel selection (xor_low_bit). mpu52: MPU-Die "
         "52-bit layout; the node field [36:32] = (node_y << 2) | node_x "
         "with node_x = mesh row, node_y = mesh column; each node owns a "
         "contiguous 4GiB window routed by directory range lookup (no "
         "XOR); line-select bits sit inside the node's local space right "
         "above the block offset. Memory is backed by zero-allocation "
         "stubs, so host RAM does not scale with the 32 x 4GiB space.",
)

parser.add_argument(
    "--mpu-id",
    type=int,
    default=0,
    help="mpu_id of the simulated die (MPU-52 layout, bits [39:37])",
)
parser.add_argument(
    "--gpu-id",
    type=int,
    default=0,
    help="gpu_id of the simulated die (MPU-52 layout, bits [50:41])",
)
parser.add_argument(
    "--cross-die-ratio",
    type=float,
    default=0.0,
    help="Fraction of requests addressed to a remote die: the tester "
         "stamps a remote mpu_id (!= --mpu-id) into bits [39:37]; the L1 "
         "issues those requests on the cross-die vnets (vnet1 request / "
         "vnet3 response). mpu52 layout only.",
)

parser.add_argument(
    "--lines-per-dest",
    type=int,
    default=None,
    help="Number of distinct cache lines used per destination.\
                        Spreads traffic over many lines to reduce\
                        same-line conflicts when a real coherence\
                        protocol is used. Set to 1 for the legacy\
                        one-line-per-destination encoding. Must keep\
                        block_offset(6) + log2(num-dirs) +\
                        log2(lines-per-dest) below Ruby's xor_low_bit\
                        (default 20). Default: 1024 (legacy) or 2**25 =\
                        the full 4GiB node space (mpu52).",
)

parser.add_argument(
    "--burst-size",
    type=int,
    default=0,
    help="Network burst payload in bytes stamped on every synthetic "
         "request (0 = protocol default, one data message at "
         "--data-msg-size). A burst is sized per message, not globally: "
         "a write PUTX carries ceil(burst/flit) flits and its WB_ACK one "
         "control flit; a read GETX is one control flit and its DATA "
         "reply ceil(burst/flit) flits. E.g. --burst-size 2048 with "
         "--link-width-bits 1024 (128 B flits) gives 16-flit write "
         "requests and 16-flit read replies, 1-flit read requests/acks.",
)
parser.add_argument(
    "--data-msg-size",
    type=int,
    default=64,
    help="Data-message payload size in bytes for the network (default 64).")

parser.add_argument(
    "--data-header-flit",
    action="store_true",
    default=False,
    help="Count the message header as its own flit for data-class messages: \
                        a data packet occupies ceil(data_msg_size/flit_size)+1 \
                        flits (stock-gem5 style) instead of the default \
                        payload-only ceil(data_msg_size/flit_size). Control \
                        packets are always 1 flit. With the default \
                        data_msg_size=128/flit_size=128 this makes a 128 B \
                        data packet 2 flits instead of 1; a --burst-size \
                        2048 write goes from 16 to 17 flits.",
)

parser.add_argument(
    "--flit-datagram",
    action="store_true",
    default=None,
    help="Arbitrate the network at single-flit granularity: every flit is "
                        "typed HEAD_TAIL and does its own route compute and "
                        "switch arbitration (multi-flit transfers stream as "
                        "independent datagram flits). Requires --vcs-per-vnet=1: "
                        "the vnet's single VC is a shared credit-gated channel "
                        "-- a flit is accepted whenever the downstream VC buffer "
                        "has a free slot, so one VC buffer can hold flits of "
                        "several packets at once (no per-packet out-VC "
                        "allocation). The endpoints still deliver whole "
                        "messages: the receiving NI counts the flits per "
                        "message and ejects the transfer when the last flit "
                        "lands. DEFAULT ON for every mode (trace replay "
                        "engine-off, uniform_random/neighbor/table); "
                        "--no-flit-datagram restores stock wormhole behavior. "
                        "--vcs-per-vnet auto-resolves to 1 when not given "
                        "explicitly (an explicit conflicting value is fatal). "
                        "Auto-disabled with a warning under "
                        "--enable-multicast / --enable-reduction (the engines "
                        "assume in-order wormhole streams).",
)
parser.add_argument(
    "--no-flit-datagram",
    dest="flit_datagram",
    action="store_false",
    help=argparse.SUPPRESS,
)

parser.add_argument(
    "--vc-slot-sharing-packet-interleave",
    dest="vc_slot_sharing_packet_interleave",
    action="store_true",
    default=None,
    help="Wormhole arbitration with SHARED VC buffer slots, per-message "
         "VC continuity kept: the NI door admits a message whenever the "
         "out-VC FIFO can accept it and every flit of the message then "
         "rides that one out-VC; a router head flit allocates an out-VC "
         "on credit availability (any VC of the vnet with a free slot, "
         "most credits first) and its body/tail keep it. Several "
         "messages may be in flight on one VC simultaneously: each stays "
         "an in-order (FIFO) stream on its VC, but different messages' "
         "flits INTERLEAVE on the wire (a later message's head/body can "
         "slip between an earlier message's body flits) -- hence the "
         "name; the endpoints recover each message's framing from the "
         "flit's own head/tail flags. Removes the "
         "free-signal round-trip serialization of stock wormhole while "
         "keeping message-granular (not per-flit) arbitration -- the "
         "control experiment between --no-flit-datagram (stock) and the "
         "default flit-datagram. Mutually exclusive with "
         "--flit-datagram (an explicit --vc-slot-sharing-packet-interleave "
         "turns the datagram default off); works with any "
         "--vcs-per-vnet. Renamed 2025-12-03 from --vc-slot-sharing.",
)
parser.add_argument(
    "--no-vc-slot-sharing-packet-interleave",
    dest="vc_slot_sharing_packet_interleave",
    action="store_false",
    help=argparse.SUPPRESS,
)

parser.add_argument(
    "--vc-slot-sharing-packet-continuous",
    dest="vc_slot_sharing_packet_continuous",
    action="store_true",
    default=None,
    help="Wormhole arbitration with SHARED VC buffer slots AND "
         "per-packet CONTIGUITY: same admission family as "
         "--vc-slot-sharing-packet-interleave (space-driven NI door, "
         "per-message out-VC continuity), but a message OWNS its "
         "out-VC from its head grant to its tail grant -- no other "
         "message's flit is sent on that VC in between, so every "
         "packet's flits stay a CONTIGUOUS block in each VC buffer "
         "they occupy (and in the NI out-VC FIFOs, which queue whole "
         "messages back-to-back). A new packet's head may still enter "
         "the shared VC buffer whenever a slot is free -- right behind "
         "the previous message's tail, no free-signal round trip. "
         "Sits between --no-flit-datagram (stock wormhole: contiguous "
         "but one-message-per-VC occupancy) and "
         "--vc-slot-sharing-packet-interleave (shared and interleaved): "
         "this mode removes only the turnaround bubble while keeping "
         "packet-granular arbitration AND per-packet contiguity. At "
         "--vcs-per-vnet=1 it is the pure turnaround-elimination "
         "experiment. Mutually exclusive with --flit-datagram (an "
         "explicit --vc-slot-sharing-packet-continuous turns the "
         "datagram default off) and with "
         "--vc-slot-sharing-packet-interleave.",
)
parser.add_argument(
    "--no-vc-slot-sharing-packet-continuous",
    dest="vc_slot_sharing_packet_continuous",
    action="store_false",
    help=argparse.SUPPRESS,
)

parser.add_argument(
    "--open-loop",
    action="store_true",
    default=None,
    help="Injection-rate-test integrity mode (synthetic traffic only; "
         "DEFAULT ON since 2025-12-02): "
         "raises sequencer outstanding + controller TBE caps to 1e6 so "
         "the tester's offered rate is never throttled, and makes any "
         "upstream block a fatal error instead of silent backpressure "
         "(a hit on the outstanding cap fatals in Sequencer::makeRequest; "
         "a low-associativity L1 whose in-flight reads set-conflict and "
         "head-of-line stall the mandatory queue is rejected up front). "
         "Requires --l1d_assoc>=256 (measured: assoc=2 adds ~386 cyc/msg "
         "of .sm-side upstream stall at saturation; assoc=256 reduces it "
         "to ~11). Keep --sim-cycles bounded when sweeping above the "
         "saturation knee: excess offered load queues without bound "
         "(memory grows with the window). Revert to the closed-loop "
         "system (256 outstanding, silent backpressure) with "
         "--no-open-loop.",
)

parser.add_argument(
    "--no-open-loop",
    dest="open_loop",
    action="store_false",
    help=argparse.SUPPRESS,
)

parser.add_argument(
    "--num-active-columns",
    type=int,
    default=0,
    help="Only nodes in the first N columns send/receive. 0 disables. Emulates "
                        "a narrower mesh on a wider fabric, e.g. --mesh-rows 4 "
                        "--num-dirs 32 --num-active-columns 6 --num-active-rows 4 "
                        "-> a 4x6 mesh on a 4x8 fabric. Default is 6.",
)

parser.add_argument(
    "--num-active-rows",
    type=int,
    default=0,
    help="Only nodes in the first N rows send/receive. 0 disables. Default is 4.",
)

# NOTE: --topology comes from configs/network/Network.py define_options
# (free string, default Crossbar); the AIGCIC default Mesh_XY is installed
# by set_defaults below. Mesh_XY_3ch (three parallel links per direction,
# one per channel WIDE/RD_REQ/WR_RSP) is the 3ch study fabric,
# docs/gem5-garnet3-3ch-sim-design.md.

# NOTE: the fork-buffer/deadlock knobs already exist in
# configs/network/Network.py and are wired there:
#   --garnet-deadlock-threshold (raise it to let the TraceScheduler stall
#    watchdog dump the dependency frontier before the NI panic),
#   --multicast-buffer-capacity, --multicast-max-packet-flits.

#
# Add the ruby specific and protocol specific options
#
Ruby.define_options(parser)

# AIGCIC_NOC defaults: logical 4x6 mesh (active sub-mesh) on a 4x8
# fabric. num_dirs must stay a power of two for check_address_encoding,
# so the fabric keeps 32 routers/dirs and traffic is masked to the
# top-left 4x6. Override with --num-active-columns=0 --num-active-rows=0.
# 1024-bit links -> 128B flits: control messages (8B) and default data
# messages (128B, payload only) are a single flit. For burst traffic
# raise the payload together with the line size, e.g.
#   --cacheline-size 1024 --data-msg-size 1024
# (they must be passed together: data_msg_size <= cacheline_size is
# enforced by the Ruby core). Burst flits = ceil(data_length / 128B);
# the 8B header is NOT counted (see Network::Network).
parser.set_defaults(
    network="garnet",
    topology="Mesh_XY",
    num_cpus=32,
    num_dirs=32,
    mesh_rows=4,
    num_active_columns=6,
    num_active_rows=4,
    # Ideal DRAM: fixed 1-cycle latency, unlimited bandwidth (see
    # setup_memory_controllers in configs/ruby/Ruby.py) so the NoC is
    # the only bottleneck.
    mem_type="SimpleMemory",
    link_width_bits=1024,
    # None = follow the arbitration mode: 1 with the (default) datagram
    # arbitration (its hard requirement), 2 (the historical default) with
    # wormhole. An explicit --vcs-per-vnet is used as given and checked
    # against the mode.
    vcs_per_vnet=None,
    # 3-stage router pipeline: flit waits (latency-1) cycles in the input VC
    # before SA (see InputUnit::wakeup); the pre-[A3] default was 1.
    router_latency=3,
    # NI egress pipeline: cycles a flit waits in the NI out VC after
    # flitization before the out-link event (1 = flitization -> wire in 1
    # cycle; 2 models a 2-stage NI). First-hop credit-loop window =
    # L+N+3 cycles (router-hop window = L+4): keep
    # buffers_per_data_vc >= L+N+3 for a bubble-free single-VC stream.
    ni_out_latency=2,
    # Per-VC input-buffer depth (credit count). 8 >= the first-hop window
    # L+N+3 = 3+2+3 = 8, so one VC's 16-flit burst streams back-to-back
    # with no credit-loop bubbles at the current L/N defaults.
    buffers_per_data_vc=8,
    # 128 B data payload: with 1024-bit links a DATA/PUTX packet is
    # still exactly 1 flit (ceil(128B/128B)); the Ruby line size must
    # be raised together with it (data_msg_size <= cacheline_size).
    cacheline_size=128,
    data_msg_size=128,
    # 32 dirs -> 5 dest bits above the block offset; with the default
    # --lines-per-dest=1024 (10 line-select bits) and 128 B lines the
    # address bits reach bit 22, so the XOR-hash low bit sits at 22.
    xor_low_bit=22,
)

args = parser.parse_args()

# Table-driven traffic: fail fast on option misuse before anything else
# is set up (the table itself is parsed and validated by the tester).
if args.synthetic == "table":
    if not args.traffic_table:
        fatal("--synthetic=table requires --traffic-table=<file>.")
    if args.burst_size:
        print("WARNING: --burst-size is ignored in table mode: the "
              "table's bytes column governs the payload (table v2; "
              "--burst-size=%d)" % args.burst_size)
    print("Traffic table mode: --injectionrate is ignored; per-pair PIRs "
          "govern injection.")
elif args.traffic_table:
    fatal("--traffic-table is only valid with --synthetic=table.")

# 3ch fabric (Mesh_XY_3ch, docs/gem5-garnet3-3ch-sim-design.md): three
# parallel links per direction, one per channel (WIDE / RD_REQ / WR_RSP).
# Scope gates for the study: engine-off (the fork engines' fan-out branch
# port pick is first-match, not channel-aware) and no cross-die (the XD
# vnets ride the RD_REQ links; the 4-vnet XD isolation is gone).
# The AIGCIC_3CH protocol has no XD vnets at all: cross-die is fatal
# regardless of topology.
if buildEnv["PROTOCOL"] == "AIGCIC_3CH" and args.cross_die_ratio > 0:
    fatal("the AIGCIC_3CH protocol has no cross-die vnets: "
          "--cross-die-ratio > 0 needs the 4-vnet AIGCIC_NOC build.")
if args.topology == "Mesh_XY_3ch":
    if args.cross_die_ratio > 0:
        fatal("--topology=Mesh_XY_3ch does not model cross-die traffic: "
              "the XD vnets ride the RD_REQ links, so the 4-vnet XD "
              "isolation of the shared fabric is gone.")
    if args.enable_multicast or args.enable_reduction:
        fatal("--topology=Mesh_XY_3ch requires the engine-off "
              "configuration: the fork/reduction engines' fan-out branch "
              "port pick (Router::traceOutportForNext) is not "
              "channel-aware.")

# VC slot-sharing / packet-interleave (added 2025-12-02; renamed
# 2025-12-03): explicit request wins over the flit-datagram default;
# both explicitly set is fatal. The mode keeps message-granular
# arbitration (per-message out-VC continuity end to end) and only
# removes the one-message-per-VC occupancy gates (NI door ACTIVE
# handshake, router head free-VC gate) -- messages interleave on the
# wire; only per-VC FIFO order is kept.
if args.vc_slot_sharing_packet_interleave and args.flit_datagram is None:
    args.flit_datagram = False
    print("Flit-datagram default yields to the explicit "
          "--vc-slot-sharing-packet-interleave "
          "request: wormhole arbitration with shared VC buffers in "
          "effect.")
if args.vc_slot_sharing_packet_interleave and args.flit_datagram:
    fatal("--vc-slot-sharing-packet-interleave and --flit-datagram are "
          "mutually exclusive: "
          "slot-sharing arbitrates per message on per-message VCs, "
          "datagram arbitrates every flit independently.")
if args.vc_slot_sharing_packet_interleave and (args.enable_multicast or
                             args.enable_reduction):
    fatal("--vc-slot-sharing-packet-interleave requires the in-router "
          "engines off: "
          "--enable-multicast / --enable-reduction assume exclusive "
          "one-record-per-VC wormhole streams, while slot-sharing lets "
          "several messages share a VC buffer.")

# VC slot-sharing, packet-continuous variant (added 2025-12-03): same
# yield/mutex discipline. Keeps per-packet contiguity on the wire (the
# out-VC is owned head-grant..tail-grant) while the VC buffers stay
# shared (a new head enters whenever a slot is free).
if args.vc_slot_sharing_packet_continuous and args.flit_datagram is None:
    args.flit_datagram = False
    print("Flit-datagram default yields to the explicit "
          "--vc-slot-sharing-packet-continuous "
          "request: wormhole arbitration with shared VC buffers and "
          "per-packet contiguity in effect.")
if args.vc_slot_sharing_packet_continuous and args.flit_datagram:
    fatal("--vc-slot-sharing-packet-continuous and --flit-datagram are "
          "mutually exclusive: "
          "the continuous variant arbitrates per message on owned VCs, "
          "datagram arbitrates every flit independently.")
if (args.vc_slot_sharing_packet_continuous and
        args.vc_slot_sharing_packet_interleave):
    fatal("--vc-slot-sharing-packet-continuous and "
          "--vc-slot-sharing-packet-interleave are mutually exclusive: "
          "interleave lets other messages' flits slip between a "
          "packet's body flits, continuous forbids it (contiguous "
          "per-packet blocks in every VC buffer).")
if args.vc_slot_sharing_packet_continuous and (args.enable_multicast or
                             args.enable_reduction):
    fatal("--vc-slot-sharing-packet-continuous requires the in-router "
          "engines off: "
          "--enable-multicast / --enable-reduction assume exclusive "
          "one-record-per-VC wormhole streams, while slot-sharing lets "
          "several messages share a VC buffer.")

# Flit-datagram default (2025-12-01): ON for every mode. Explicit user
# flags always win; the default steps aside only for the in-router
# engines (--enable-multicast / --enable-reduction assume in-order
# wormhole streams on one VC per record) -- auto-off with a printed
# warning, never silently.
if args.flit_datagram is None:
    if args.enable_multicast or args.enable_reduction:
        args.flit_datagram = False
        print("Flit-datagram auto-disabled: the in-router engines "
              "(--enable-multicast / --enable-reduction) assume in-order "
              "wormhole streams; wormhole arbitration in effect.")
    else:
        args.flit_datagram = True

# vcs_per_vnet follows the resolved arbitration mode unless it was given
# explicitly (set_defaults installs a None sentinel).
if args.vcs_per_vnet is None:
    if args.vc_slot_sharing_packet_continuous:
        args.vcs_per_vnet = 1
        print("vcs_per_vnet auto-resolved to 1 for "
              "--vc-slot-sharing-packet-continuous: with >=2 VCs per "
              "vnet the head-grant..tail-grant out-VC ownership plus the "
              "shared input VC FIFOs can close a message-granularity "
              "wait cycle (observed freeze at vcs=2 under saturated "
              "multi-flit traffic); vcs=1 keeps a single in-flight "
              "message per (port, vnet) and is deadlock-free.")
    else:
        args.vcs_per_vnet = 1 if args.flit_datagram else 2

# flit-datagram mode is defined on a single shared (credit-gated) VC per
# vnet; the gem5 side fatals too (GarnetNetwork::init), this is the
# friendly early message.
if args.flit_datagram and args.vcs_per_vnet != 1:
    fatal("--flit-datagram requires --vcs-per-vnet=1 (got %d): the mode "
          "arbitrates every flit independently on the vnet's single, "
          "shared credit-gated VC.", args.vcs_per_vnet)

# --vc-slot-sharing-packet-continuous is likewise defined on a single
# VC per vnet (see the auto-resolve note above): >=2 VCs per vnet
# DEADLOCK (out-VC ownership + shared input FIFOs close a
# message-granularity wait cycle; reproduced under saturated 16-flit
# uniform-random at vcs=2).  Friendly early message, same idiom.
if (args.vc_slot_sharing_packet_continuous and args.vcs_per_vnet > 1):
    fatal("--vc-slot-sharing-packet-continuous requires vcs_per_vnet=1: "
          "with >=2 VCs per vnet the out-VC ownership "
          "(head-grant..tail-grant) lets two messages of a vnet be in "
          "flight per port on different paths; their tails can end up "
          "queued behind each other's blockers and the wait graph closes "
          "a cycle (reproduced: saturated 16-flit uniform-random freezes "
          "at ~cycle 1800 with every top flit SA-ready). Use "
          "--vc-slot-sharing-packet-interleave for vcs>=2 sharing.")

if args.synthetic == "trace":
    if not args.trace_plan:
        fatal("--synthetic=trace requires --trace-plan=<plan.txt>.")
    if args.vcs_per_vnet < 1:
        fatal("--synthetic=trace requires --vcs-per-vnet >= 1.")
    if args.addr_layout != "mpu52":
        fatal("--synthetic=trace requires --addr-layout=mpu52 (relay "
              "addresses target the per-node dir windows).")
    if args.cross_die_ratio > 0:
        fatal("--synthetic=trace does not model cross-die traffic.")
    if args.flit_datagram and (args.enable_multicast or
                               args.enable_reduction):
        fatal("--flit-datagram with --synthetic=trace requires the default "
              "engine-off replay: the in-router fork (--enable-multicast) "
              "and reduction (--enable-reduction) engines assume in-order "
              "wormhole streams on one VC per record, while datagram flits "
              "arbitrate independently on the shared VC.")
    # Default fan-out realization: eject + owning-tester re-inject with the
    # multicast engine OFF and copybuf tap.  --enable-multicast switches the
    # fan-out to the in-router fork engine and takes precedence over (the
    # now-default) reinject.
    if args.enable_multicast:
        args.trace_fanout_reinject = False
    elif args.trace_fanout_reinject is None:
        args.trace_fanout_reinject = True
    if args.trace_tap_real and args.trace_tap_copy_mode == "copybuf":
        if args.trace_tap_copybuf_depth < 1:
            fatal("--trace-tap-copybuf-depth=%d must be >= 1 flit.",
                  args.trace_tap_copybuf_depth)
    if args.trace_tap_real and args.trace_tap_copy_mode == "branch":
        if not args.enable_multicast:
            fatal("--trace-tap-copy-mode=branch requires --enable-multicast "
                  "(the tap copy is an extra LOCAL branch of the fork "
                  "buffer); use copybuf for a tap without the engine.")
    # Write-ack default (spec 12): ON for every engine-off replay -- under
    # both wormhole and datagram arbitration (the datagram combination is
    # validated on all four windows, spec 12.7).  Only the in-router engines
    # are incompatible (auto-off with a warning unless explicitly asked,
    # then fatal, loudly).
    if args.trace_write_ack is None:
        if args.enable_multicast or args.enable_reduction:
            args.trace_write_ack = False
            print("Trace write-ack auto-disabled (the in-router engines own "
                  "the stream realization; spec 12.4): zero-response "
                  "semantics in effect.")
        else:
            args.trace_write_ack = True
    if args.trace_write_ack:
        if args.enable_multicast or args.enable_reduction:
            fatal("--trace-write-ack is an engine-off feature "
                  "(trace-replay-spec.md 12): with the in-router engines "
                  "the fork/merge machinery owns the stream realization "
                  "and the ack semantics would differ (spec 12.6).")
    print("Trace replay mode: plan %s, repeat %d, inter-layer %d cycles; "
          "--injectionrate is ignored."
          % (args.trace_plan, args.trace_repeat, args.inter_layer_cycles))
    if args.trace_discipline != "after-only":
        print("Trace injection discipline: %s (diagnostic mode: rule b "
              "burst-group wait active; spec A3)" % args.trace_discipline)
    if args.trace_write_ack:
        if args.trace_ack_domain == "all":
            print("Trace write-ack mode ON (spec 12, ack domain ALL = v1 "
                  "every-pop semantics): every popped relay write -- "
                  "multicast and reduce records included -- returns a "
                  "1-flit RELAY_ACK on vnet2 (not-wait; ACK_DRAIN holds "
                  "the exit). Budget --sim-cycles for the drain.")
        else:
            print("Trace write-ack mode ON (spec 12, ack domain "
                  "unicast): every popped UNICAST relay write returns a "
                  "1-flit RELAY_ACK on vnet2 (multicast/reduce/allreduce: "
                  "no response, spec 12.4; not-wait; ACK_DRAIN holds the "
                  "exit). Budget --sim-cycles for the drain.")
elif args.trace_plan:
    fatal("--trace-plan is only valid with --synthetic=trace.")
if args.trace_discipline != "after-only" and args.synthetic != "trace":
    fatal("--trace-discipline=%s is only valid with --synthetic=trace."
          % args.trace_discipline)

if args.synthetic != "trace":
    # The acks ride RELAY_PUTX pops, which only trace replay generates;
    # an explicit request elsewhere is an error, the default is a no-op.
    if args.trace_write_ack:
        fatal("--trace-write-ack is only valid with --synthetic=trace "
              "(the acks ride RELAY_PUTX pops, which only trace replay "
              "generates; elsewhere the switch would be a silent no-op).")
    args.trace_write_ack = False

if args.trace_ack_domain != "unicast" and args.synthetic != "trace":
    fatal("--trace-ack-domain=%s is only valid with --synthetic=trace "
          "(the acks ride RELAY_PUTX pops, which only trace replay "
          "generates; elsewhere the switch would be a silent no-op)."
          % args.trace_ack_domain)

if not 0.0 <= args.traffic_read_ratio <= 1.0:
    fatal("--traffic-read-ratio %g outside [0, 1]."
          % args.traffic_read_ratio)

if args.synthetic == "table" and args.table_scale != 1.0:
    # Scale every pir of the user table (table-mode load sweep). The
    # scaled table is validated up front (clear message before the system
    # is built) and written into the outdir so the actually-simulated
    # pattern is archived with the results; the C++ tester re-validates
    # it anyway (active ids, duplicates, rw tokens, ...).
    if args.table_scale <= 0.0:
        fatal("--table-scale must be > 0.")
    scaled_rows, src_sums = [], {}
    with open(args.traffic_table) as tf:
        for lineno, raw in enumerate(tf, 1):
            line = raw.strip()
            if not line or line.startswith("#"):
                continue
            fields = line.split()
            if len(fields) in (3, 4, 5):
                try:
                    src, dst = int(fields[0]), int(fields[1])
                    if len(fields) >= 4:
                        # New format 'src dst rw pir [bytes]': the 3rd
                        # column is the transaction type, pir comes 4th,
                        # the optional 5th is the payload bytes (table
                        # v2; unchanged by scaling).
                        rw = fields[2].upper()
                        if rw not in ("R", "W"):
                            fatal("--table-scale: %s:%d: transaction type "
                                  "must be R or W (got '%s')"
                                  % (args.traffic_table, lineno, fields[2]))
                        pir = float(fields[3])
                    else:
                        # Legacy 3-column 'src dst pir' means W.
                        pir = float(fields[2])
                        rw = "W"
                    bytes_col = (" %d" % int(fields[4])) \
                                 if len(fields) == 5 else ""
                except ValueError:
                    src = None
                else:
                    scaled_rows.append((src, dst, pir * args.table_scale,
                                        rw, bytes_col))
                    src_sums[src] = src_sums.get(src, 0.0) + \
                        pir * args.table_scale
                    continue
            # Tolerate one non-numeric header line (mirrors the tester).
            if not scaled_rows and not any(c.isdigit() for c in line):
                continue
            fatal("--table-scale: %s:%d: expected "
                  "'src_id dst_id [R|W] pir [bytes]' (or legacy "
                  "'src_id dst_id pir')" % (args.traffic_table, lineno))
    if not scaled_rows:
        fatal("--table-scale: table '%s' has no (src, dst, pir) entries."
              % args.traffic_table)
    for src, dst, pir, _rw, _b in scaled_rows:
        if pir > 1.0:
            fatal("--table-scale: pair (%d,%d) pir %.6f exceeds 1 after "
                  "scaling by %g." % (src, dst, pir, args.table_scale))
    worst_src = max(src_sums, key=src_sums.get)
    if src_sums[worst_src] > 1.0 + 1e-9:
        fatal("--table-scale: source %d pir sum %.6f exceeds 1 after "
              "scaling by %g; lower --table-scale."
              % (worst_src, src_sums[worst_src], args.table_scale))
    scaled_path = os.path.join(m5.options.outdir,
                               "traffic_table_scaled.tbl")
    with open(scaled_path, "w") as sf:
        sf.write("# scaled from %s by --table-scale=%g\n"
                 % (args.traffic_table, args.table_scale))
        sf.write("# src dst rw pir [bytes]\n")
        for src, dst, pir, rw, bytes_col in scaled_rows:
            sf.write("%d %d %s %.6f%s\n" % (src, dst, rw, pir, bytes_col))
    print("Traffic table scaled by %g: %d pairs, max source pir sum "
          "%.4f (source %d); simulated table: %s"
          % (args.table_scale, len(scaled_rows), src_sums[worst_src],
             worst_src, scaled_path))
    args.traffic_table = scaled_path


def check_address_encoding(args):
    """Validate the synthetic-traffic address encoding.

    Two layouts are supported (--addr-layout):

    legacy (default): the tester encodes the destination directory in
    the address bits right above the block offset, and --lines-per-dest
    adds random line-select bits above the destination bits:

        [ ... | line_sel | destination | block offset ]

    These random bits must stay below the directory mapping's XOR-hash
    bits (--xor-low-bit) and within the memory size, otherwise packets are
    silently routed to a different directory than the traffic pattern
    intended (uniform_random still looks uniform, but transpose/neighbor/
    single-dest etc. get distorted and per-destination stats become wrong).

    mpu52: the MPU-Die 52-bit layout. The node field [36:32] is
    (node_y << 2) | node_x with node_x = mesh row (2 bits) and node_y =
    mesh column (3 bits); each node owns a contiguous 4GiB window
    [(field << 32), +4GiB). Line-select bits live inside the node's local
    space, right above the block offset, so they must stay below bit 32.
    Directory routing is purely range-based (no XOR hashing).
    """
    block_offset_bits = int(math.log2(args.cacheline_size))
    dest_bits = max(1, math.ceil(math.log2(args.num_dirs)))
    line_bits = math.ceil(math.log2(args.lines_per_dest))

    if args.lines_per_dest < 1:
        fatal(
            "--lines-per-dest=%d is invalid: must be >= 1 "
            "(1 = legacy one-line-per-destination encoding).",
            args.lines_per_dest,
        )

    if 2 ** int(math.log2(args.num_dirs)) != args.num_dirs:
        fatal(
            "--num-dirs=%d is not a power of two: the destination cannot "
            "be encoded in dedicated address bits, so packets would not "
            "map one-to-one onto directories. Choose a power of two.",
            args.num_dirs,
        )

    if args.addr_layout == "mpu52":
        addr_bits_used = block_offset_bits + line_bits
        if addr_bits_used > 32:
            max_lines = 2 ** (32 - block_offset_bits)
            fatal(
                "--lines-per-dest=%d needs line-select bits up to bit %d, "
                "but the MPU-52 layout keeps them inside the node's local "
                "4GiB space (bits [%d, 32)). Reduce --lines-per-dest to "
                "<= %d.",
                args.lines_per_dest, addr_bits_used, block_offset_bits,
                max_lines,
            )
        if dest_bits > 5:
            fatal(
                "--num-dirs=%d does not fit the MPU-52 node field: only "
                "5 bits are available at [36:32] (node_y 3 bits x node_x "
                "2 bits = 32 nodes).",
                args.num_dirs,
            )
        if int(math.log2(toMemorySize(args.mem_size))) < 37:
            fatal(
                "--mem-size=%s is too small for the MPU-52 layout: the "
                "address space spans 32 nodes x 4GiB = 128GiB (37 bits).",
                args.mem_size,
            )
        return

    addr_bits_used = block_offset_bits + dest_bits + line_bits
    mem_bits = int(math.log2(toMemorySize(args.mem_size)))

    if args.xor_low_bit > 0 and addr_bits_used > args.xor_low_bit:
        max_lines = 2 ** (args.xor_low_bit - block_offset_bits - dest_bits)
        fatal(
            "--lines-per-dest=%d needs address bits [0, %d), but the "
            "directory mapping XOR-hashes bits [%d, %d) into the "
            "destination-select bits (dir = addr[%d:%d] ^ addr[%d:%d]). "
            "The random line-select bits would spill into the hash bits "
            "and packets would be silently routed to the wrong directory. "
            "Fix one of:\n"
            "  1. reduce --lines-per-dest to <= %d;\n"
            "  2. raise --xor-low-bit to >= %d (must stay <= %d for "
            "--mem-size=%s);\n"
            "  3. set --xor-low-bit=0 to disable XOR hashing entirely.",
            args.lines_per_dest,
            addr_bits_used,
            args.xor_low_bit,
            args.xor_low_bit + dest_bits,
            block_offset_bits + dest_bits - 1,
            block_offset_bits,
            args.xor_low_bit + dest_bits - 1,
            args.xor_low_bit,
            max_lines,
            addr_bits_used,
            mem_bits - dest_bits,
            args.mem_size,
        )

    if addr_bits_used > mem_bits:
        max_lines = 2 ** (mem_bits - block_offset_bits - dest_bits)
        fatal(
            "--lines-per-dest=%d needs address bits [0, %d), which "
            "exceeds --mem-size=%s (%d address bits): generated addresses "
            "would fall outside memory. Fix one of:\n"
            "  1. reduce --lines-per-dest to <= %d;\n"
            "  2. increase --mem-size to >= %s.",
            args.lines_per_dest,
            addr_bits_used,
            args.mem_size,
            mem_bits,
            max_lines,
            f"{2 ** addr_bits_used // 2 ** 20}MB",
        )

    working_set = args.num_dirs * args.lines_per_dest * args.cacheline_size
    l1_size = toMemorySize(args.l1d_size)
    if l1_size < working_set:
        warn(
            "L1 size %s is smaller than the synthetic-traffic working set "
            "(%d dirs x %d lines x %dB = %dKiB): capacity/set-conflict "
            "replacements will add PUTX writeback traffic to the network. "
            "For replacement-free traffic use --l1d_size=%dKiB (with "
            "--l1d_assoc>=2 the dense address encoding then maps exactly "
            "assoc lines to every set).",
            args.l1d_size,
            args.num_dirs,
            args.lines_per_dest,
            args.cacheline_size,
            working_set // 1024,
            working_set // 1024,
        )


if args.open_loop is None:
    # Default resolution (nothing explicit on the command line):
    # open-loop ON for synthetic traffic, OFF for trace replay. An
    # explicit --l1d-assoc<256 (the global default is 256) also turns
    # the default off -- explicit beats the other option's default,
    # same idiom as --flit-datagram / --trace-write-ack.
    if args.synthetic == "trace":
        args.open_loop = False
        print("Open-loop injection auto-disabled (trace replay): "
              "scheduler-paced, closed-loop by construction.")
    elif args.l1d_assoc < 256:
        args.open_loop = False
        print("Open-loop injection auto-disabled (--l1d-assoc<256): low "
              "associativity would head-of-line stall the L1 upstream "
              "of the network (see --open-loop help).")
    else:
        args.open_loop = True
elif args.synthetic == "trace" and args.open_loop:
    fatal(
        "--open-loop is for synthetic injection-rate testing only; "
        "trace replay is scheduler-paced and its closed-loop "
        "semantics is part of the measurement."
    )
elif args.open_loop and args.l1d_assoc < 256:
    fatal(
        "--open-loop requires --l1d-assoc>=256: with low "
        "associativity, in-flight reads (IS lines) set-conflict in "
        "the L1 and the Replacement z_stall head-of-line blocks the "
        "mandatory queue -- exactly the upstream 'pending' this mode "
        "exists to prevent (measured at assoc=2: ~386 cyc/msg "
        "average stall, queue depth 96-117; assoc=256: ~11 cyc/msg)."
    )
if args.open_loop:
    print(
        "Open-loop injection: outstanding/TBE caps raised to 1e6; any "
        "upstream block (outstanding cap hit) is fatal. Bound "
        "--sim-cycles above the saturation knee -- queues grow with "
        "the window."
    )

if args.reduction_tree_from_plan:
    if args.reduction_tree_config:
        fatal("--reduction-tree-from-plan conflicts with "
              "--reduction-tree-config.")
    if not args.trace_plan:
        fatal("--reduction-tree-from-plan requires --trace-plan.")
    args.reduction_tree_config = reduction_trees_from_plan(args.trace_plan)
    if not args.reduction_tree_config:
        fatal("--reduction-tree-from-plan: %s has no merge groups to "
              "reduce." % args.trace_plan)
    print("Reduction trees from plan: %d merge-owner router(s)"
          % len(args.reduction_tree_config.split(";")))

if args.enable_reduction and not args.reduction_tree_config:
    # Every reduction contributor is a child port of a configured tree node;
    # without a tree no flit can ever be a contributor, so enabling the engine
    # without one is a silent no-op rather than a feature.
    fatal("--enable-reduction requires --reduction-tree-config "
          "(no reduction tree means no child port can contribute).")

if args.cross_die_ratio > 0 and args.addr_layout != "mpu52":
    fatal(
        "--cross-die-ratio requires --addr-layout=mpu52: the legacy "
        "layout's address space does not cover remote-die addresses."
    )
if args.cross_die_ratio > 0 and not (0 <= args.mpu_id <= 7):
    fatal("--mpu-id must be within the 3-bit MPU-52 field [39:37] (0..7).")

# --- --addr-layout-specific defaults (after parse, before the checks) ---
if args.addr_layout == "mpu52":
    # Full per-node 4GiB space: 4GiB / block size lines per destination.
    if args.lines_per_dest is None:
        args.lines_per_dest = (4 * 1024 * 1024 * 1024) // args.cacheline_size
    # The node field replaces the XOR-hash channel selection.
    if args.xor_low_bit != 0:
        print("addr-layout=mpu52: forcing --xor-low-bit=0 "
              "(routing is range-based, no XOR hashing)")
        args.xor_low_bit = 0
    # The space spans 32 nodes x 4GiB = 128GiB regardless of --mem-size.
    if toMemorySize(args.mem_size) < (1 << 37):
        args.mem_size = "128GiB"
else:
    if args.lines_per_dest is None:
        args.lines_per_dest = 1024

dest_shift = 32 if args.addr_layout == "mpu52" else 0
print("Address layout: %s (dest field at bit %d, lines_per_dest=%d)"
      % (args.addr_layout, dest_shift, args.lines_per_dest))

check_address_encoding(args)


cpus = [
    GarnetSyntheticTraffic(
        num_packets_max=args.num_packets_max,
        single_sender=args.single_sender_id,
        single_dest=args.single_dest_id,
        sim_cycles=args.sim_cycles,
        traffic_type=args.synthetic,
        num_columns=args.num_dirs // args.mesh_rows,
        active_columns=args.num_active_columns,
        active_rows=args.num_active_rows,
        inj_rate=args.injectionrate,
        traffic_table=args.traffic_table or "",
        traffic_read_ratio=args.traffic_read_ratio,
        burst_size=args.burst_size,
        inj_vnet=args.inj_vnet,
        precision=args.precision,
        num_dest=args.num_dirs,
        lines_per_dest=args.lines_per_dest,
        block_offset=int(math.log2(args.cacheline_size)),
        dest_shift=dest_shift,
        mpu_id=args.mpu_id,
        gpu_id=args.gpu_id,
        cross_die_ratio=args.cross_die_ratio,
        trace_plan_file=args.trace_plan or "",
        trace_router_id=(i if args.synthetic == "trace" else -1),
        trace_discipline=args.trace_discipline,
    )
    for i in range(args.num_cpus)
]

# create the desired simulated system
if args.addr_layout == "mpu52":
    # One 4GiB window per node: dir at router (row, col) owns the window
    # with node field (col << 2) | row (see Ruby.py
    # setup_memory_controllers). Backed by AigcicNullMemory (no host RAM).
    num_cols = args.num_cpus // args.mesh_rows
    mem_ranges = [
        AddrRange(((col << 2) | row) << 32, size="4GiB")
        for i in range(args.num_dirs)
        for row, col in [divmod(i, num_cols)]
    ]
    system = System(cpu=cpus, mem_ranges=mem_ranges)
    if args.cross_die_ratio > 0:
        # Cross-die requests keep the foreign die fields (gpu_id [50:41],
        # is_global [40], mpu_id [39:37]) in the address, so a requestor
        # legitimately addresses a space larger than this die's physmem.
        # Declare it as "valid physical address not backed by physmem"
        # (System::isMemAddr accepts external_memory_ranges), otherwise
        # the sequencer would reject those packets as PIO addresses.
        # [0, 2^51) covers every gpu_id x mpu_id x node field of the
        # MPU-52 space (bits [50:0]; the is_host bit [51] stays out).
        system.external_memory_ranges = [AddrRange(0, size=1 << 51)]
else:
    system = System(cpu=cpus, mem_ranges=[AddrRange(args.mem_size)])


# Create a top-level voltage domain and clock domain
system.voltage_domain = VoltageDomain(voltage=args.sys_voltage)

system.clk_domain = SrcClockDomain(
    clock=args.sys_clock, voltage_domain=system.voltage_domain
)

Ruby.create_system(args, False, system)

# Create a seperate clock domain for Ruby
system.ruby.clk_domain = SrcClockDomain(
    clock=args.ruby_clock, voltage_domain=system.voltage_domain
)

# Override the network data-message size. The Garnet NI sizes a data
# packet as ceil(data_msg_size / flit_size) flits (payload only; the
# header rides inside the first flit), and a control packet as
# ceil(control_msg_size / flit_size) = 1 flit. With the default 128 B
# data / 128 B flit this is 1 flit; --data-header-flit adds one extra
# header flit to every data-class message instead.
system.ruby.network.data_msg_size = args.data_msg_size
system.ruby.network.data_header_flit = args.data_header_flit
system.ruby.network.flit_datagram = args.flit_datagram
system.ruby.network.vc_slot_sharing_packet_interleave = (
    True if args.vc_slot_sharing_packet_interleave else False)
system.ruby.network.vc_slot_sharing_packet_continuous = (
    True if args.vc_slot_sharing_packet_continuous else False)

# Trace replay: wire the plan into the network and create the global
# scheduler (created after the network so its init() sees the loaded plan).
if args.synthetic == "trace":
    system.ruby.network.trace_plan_file = args.trace_plan
    system.ruby.network.allow_unsafe_vcs1 = args.allow_unsafe_vcs1
    system.ruby.network.trace_tap_real = args.trace_tap_real
    # Virtual tap (--no-trace-tap-real): no copies are ever delivered, so
    # neither shape applies -- both SimObject flags stay off and the copy
    # mode is ignored (it only describes how a REAL copy would travel).
    system.ruby.network.trace_tap_copybuf = (
        args.trace_tap_real and args.trace_tap_copy_mode == "copybuf")
    system.ruby.network.trace_tap_branch = (
        args.trace_tap_real and args.trace_tap_copy_mode == "branch")
    system.ruby.network.multicast_tap_abandon_cycles = (
        args.multicast_tap_abandon_cycles)
    system.ruby.network.trace_tap_copybuf_depth = args.trace_tap_copybuf_depth
    system.ruby.network.trace_fanout_reinject = args.trace_fanout_reinject
    # Write-ack domain (spec 12.4): which popped relay writes answer
    # with a RELAY_ACK -- 'unicast' (default) or 'all' (the v1 every-pop
    # semantics; only meaningful with the dir-side trace_write_ack on).
    system.ruby.network.trace_ack_domain = args.trace_ack_domain
    system.trace_scheduler = TraceScheduler(
        plan_file=args.trace_plan,
        network=system.ruby.network,
        testers=cpus,
        repeat=args.trace_repeat,
        inter_layer_cycles=args.inter_layer_cycles,
        event_log=args.trace_event_log or "",
        clk_domain=system.clk_domain,
        voltage_domain=system.voltage_domain,
    )

i = 0
for ruby_port in system.ruby._cpu_ports:
    #
    # Tie the cpu test ports to the ruby cpu port
    #
    cpus[i].test = ruby_port.in_ports
    i += 1

# -----------------------
# run simulation
# -----------------------

root = Root(full_system=False, system=system)
root.system.mem_mode = "timing"

# Not much point in this being higher than the L1 latency
m5.ticks.setGlobalFrequency("1ps")

# instantiate configuration
m5.instantiate()

# simulate until program terminates
exit_event = m5.simulate(args.abs_max_tick)

print("Exiting @ tick", m5.curTick(), "because", exit_event.getCause())
