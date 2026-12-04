# Copyright (c) 2008 Princeton University
# Copyright (c) 2009 Advanced Micro Devices, Inc.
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
#

from m5.citations import add_citation
from m5.objects.BasicRouter import BasicRouter
from m5.objects.ClockedObject import ClockedObject
from m5.objects.Network import RubyNetwork
from m5.params import *
from m5.proxy import *


class SwitchArbiterPolicy(Enum):
    vals = ["round_robin", "router_age_based", "global_age_based"]


class GarnetNetwork(RubyNetwork):
    type = "GarnetNetwork"
    cxx_header = "mem/ruby/network/garnet/GarnetNetwork.hh"
    cxx_class = "gem5::ruby::garnet::GarnetNetwork"

    num_rows = Param.Int(0, "number of rows if 2D (mesh/torus/..) topology")
    ni_flit_size = Param.UInt32(16, "network interface flit size in bytes")
    vcs_per_vnet = Param.UInt32(4, "virtual channels per virtual network")
    buffers_per_data_vc = Param.UInt32(4, "buffers per data virtual channel")
    buffers_per_ctrl_vc = Param.UInt32(1, "buffers per ctrl virtual channel")
    routing_algorithm = Param.Int(0, "0: Weight-based Table, 1: XY, 2: Custom")
    switch_arbiter = Param.SwitchArbiterPolicy(
        'round_robin',
        "switch (SA) arbitration policy: 'round_robin', 'router_age_based' "
        "(oldest-first by enqueue time at this router), 'global_age_based' "
        "(oldest-first by enqueue time at the source network interface)"
    )
    enable_fault_model = Param.Bool(False, "enable network fault model")
    trace_plan_file = Param.String(
        "",
        "Path to a compiled trace-replay plan (plan.txt from "
        "tools/trace_plan/compile_trace_plan.py). Non-empty enables the "
        "in-network trace replay hook; requires trace_scheduler.",
    )
    trace_ack_domain = Param.String(
        "unicast",
        "Trace-replay write-ack domain (spec 12.4): 'unicast' (default) = "
        "only UNICAST records answer their popped relay write with a "
        "RELAY_ACK (multicast/reduce/allreduce are fire-and-forget, "
        "counted in trace_ack_suppressed); 'all' = every popped relay "
        "write answers (the pre-12.4 v1 semantics, --trace-ack-domain=all). "
        "Only meaningful when the dir-side trace_write_ack is on; inert "
        "without trace_plan_file.",
    )
    trace_tap_real = Param.Bool(
        False,
        "Trace-replay: deliver tap copies for real (a copy of the stream is "
        "ejected through the router's Local output port into the NI and the "
        "dir) instead of counting a virtual delivery event.  The dir pops "
        "RELAY_PUTX silently either way.  Requires trace_plan_file.",
    )
    trace_tap_copybuf = Param.Bool(
        False,
        "Trace-replay tap copies through PER-INPUT-PORT copy buffers: at hook "
        "time a local tap copy is cloned into the input port's own FIFO "
        "instead of riding the tapped packet's copy legs.  The local out NI "
        "reads one flit per buffer per cycle into a tap monitor IN PARALLEL "
        "with the ordinary 1 flit/cycle Local port, so a pending copy never "
        "holds the primary stream (no-tap performance is preserved exactly).  "
        "Requires trace_tap_real; excludes trace_tap_branch.",
    )
    trace_tap_copybuf_depth = Param.UInt32(
        16,
        "Depth (flits) of each per-input-port tap-copy FIFO.  A copy that "
        "finds its FIFO full is dropped and counted in "
        "trace_tap_copy_buf_dropped (it never back-pressures the primary).",
    )
    trace_fanout_reinject = Param.Bool(
        False,
        "Replay plan fan-outs via eject + owning-tester re-inject (the "
        "legacy multicast-off semantics): the non-straight legs of a fan-out "
        "are re-injected by the fork router's tester as independent streams. "
        "Mutually exclusive with enable_multicast; with this off, a plan "
        "containing a fan-out requires enable_multicast.",
    )
    allow_unsafe_vcs1 = Param.Bool(
        False,
        "Permit router_in_network features that need more than one VC per "
        "vnet (enable_multicast) at vcs_per_vnet=1.  Deadlock analysis only: "
        "at one VC per vnet a multicast branch and the primary stream of the "
        "same vnet contend for the same output VC, closing a Local<->network "
        "loop.  Never use for production results.",
    )
    trace_tap_branch = Param.Bool(
        False,
        "Trace-replay tap copies ride the in-router multicast engine as an "
        "extra LOCAL branch: the copy is a real multi-flit packet ejected "
        "through the Local output port (out-VC, credit, unified output "
        "arbitration) instead of a per-input-port FIFO.  Requires "
        "trace_tap_real and enable_multicast; excludes trace_tap_copybuf.",
    )
    multicast_tap_abandon_cycles = Param.UInt32(
        0,
        "With trace_tap_branch: cycles a LOCAL (tap) multicast branch may "
        "stay blocked on an out-VC/downstream credit before it is abandoned "
        "(its remaining fork-buffer references are dropped without sending, "
        "counted in multicast_tap_branch_abandoned/multicast_tap_flits_dropped). "
        "0 = never abandon (a stuck tap branch pins its packet's buffer "
        "entries and eventually back-pressures admission).",
    )
    fault_model = Param.FaultModel(NULL, "network fault model")
    garnet_deadlock_threshold = Param.UInt32(
        50000, "network-level deadlock threshold"
    )

    # ---- in-router multicast replication (router_in_network) ------------
    # A trace-replay head whose plan fan-out has copies is admitted into the
    # router's shared fork buffer as ONE packet with N independent branches;
    # each branch allocates its own output VC only when ready to send.  Off =
    # the stock behaviour (TraceVc copy legs / tester re-injection) exactly.
    enable_multicast = Param.Bool(
        False, "router_in_network: enable in-router multicast replication"
    )
    multicast_buffer_capacity = Param.UInt32(
        128, "router_in_network: shared fork buffer entries (flits)"
    )
    multicast_max_packet_flits = Param.UInt32(
        32, "router_in_network: max flits of one admitted multicast packet"
    )
    multicast_max_flows = Param.UInt32(
        16, "router_in_network: max concurrent multicast flows"
    )
    multicast_max_packets = Param.UInt32(
        32, "router_in_network: max concurrent multicast packet contexts"
    )
    multicast_max_branches = Param.UInt32(
        32, "router_in_network: max branches resident table-wide (not per packet)"
    )
    multicast_flow_buffer_quota = Param.UInt32(
        0, "router_in_network: per-flow buffer quota (0 = whole buffer)"
    )
    multicast_max_outstanding_flits = Param.UInt32(
        0,
        "router_in_network: cap on reserved+used flits per packet "
        "(length*branches; 0 = unlimited)",
    )
    multicast_buffer_read_ports = Param.UInt32(
        1, "router_in_network: fork buffer read ports (1 = one branch read/cycle)"
    )
    multicast_admission_policy = Param.String(
        "full_packet",
        "router_in_network: admission policy (v1 supports full_packet only)",
    )
    multicast_fork_mode = Param.String(
        "shared",
        "router_in_network: fork storage mode -- 'shared' (one copy per flit "
        "with per-branch refcounts; an entry is freed only when every branch "
        "has sent it = a join) or 'private' (each branch owns an independent "
        "FIFO of its own flit copies, so a send frees only its own slot and no "
        "fork entry has a conjunction release) ",
    )
    multicast_branch_fifo_size = Param.UInt32(
        0,
        "router_in_network: private fork mode -- flits per branch FIFO "
        "(0 = max_packet_flits, i.e. the whole packet always fits)",
    )

    # ---- in-network reduction (router_in_network) ------------------------
    # Contributors of a reduction tree send payload flits stamped with
    # ReductionPacketMeta; the router combines whole payload indices as soon
    # as all configured contributors arrived and emits the result toward the
    # parent (or the Local NI at the root).  Off = stock behaviour exactly.
    enable_reduction = Param.Bool(
        False, "router_in_network: enable in-network reduction"
    )
    reduction_max_contexts = Param.UInt32(
        8, "router_in_network: max concurrent reduction operations"
    )
    reduction_operand_buffer_bytes = Param.UInt32(
        4096, "router_in_network: operand buffer bytes (whole-op reservation)"
    )
    reduction_max_packet_flits = Param.UInt32(
        32, "router_in_network: max payload flits per operation"
    )
    reduction_max_contributors = Param.UInt32(
        8, "router_in_network: max contributors (operand slots) per tree"
    )
    reduction_tree_config = Param.String(
        "",
        "router_in_network: reduction tree description, entries separated "
        "by ';': tree=<id>,router=<r>,rank=<n>,parent=<port|->,"
        "parent_router=<r|->,children=<p1|p2>,local=<0|1>",
    )
    reduction_enable_local_contributor = Param.Bool(
        False, "router_in_network: allow this router's NI to contribute"
    )


class GarnetNetworkInterface(ClockedObject):
    type = "GarnetNetworkInterface"
    cxx_class = "gem5::ruby::garnet::NetworkInterface"
    cxx_header = "mem/ruby/network/garnet/NetworkInterface.hh"

    id = Param.UInt32("ID in relation to other network interfaces")
    vcs_per_vnet = Param.UInt32(
        Parent.vcs_per_vnet, "virtual channels per virtual network"
    )
    virt_nets = Param.UInt32(
        Parent.number_of_virtual_networks, "number of virtual networks"
    )
    garnet_deadlock_threshold = Param.UInt32(
        Parent.garnet_deadlock_threshold, "network-level deadlock threshold"
    )
    ni_out_latency = Param.Cycles(
        1, "cycles a flit waits in the NI out VC after flitization "
        "before the out-link event is scheduled (1 = legacy 1-cycle NI)"
    )


class GarnetRouter(BasicRouter):
    type = "GarnetRouter"
    cxx_class = "gem5::ruby::garnet::Router"
    cxx_header = "mem/ruby/network/garnet/Router.hh"
    vcs_per_vnet = Param.UInt32(
        Parent.vcs_per_vnet, "virtual channels per virtual network"
    )
    virt_nets = Param.UInt32(
        Parent.number_of_virtual_networks, "number of virtual networks"
    )
    width = Param.UInt32(
        Parent.ni_flit_size, "bit width supported by the router"
    )
    enable_multicast = Param.Bool(
        Parent.enable_multicast, "enable in-router multicast replication"
    )
    multicast_buffer_capacity = Param.UInt32(
        Parent.multicast_buffer_capacity, "shared fork buffer entries"
    )
    multicast_max_packet_flits = Param.UInt32(
        Parent.multicast_max_packet_flits, "max flits per multicast packet"
    )
    multicast_max_flows = Param.UInt32(
        Parent.multicast_max_flows, "max concurrent multicast flows"
    )
    multicast_max_packets = Param.UInt32(
        Parent.multicast_max_packets, "max concurrent multicast packets"
    )
    multicast_max_branches = Param.UInt32(
        Parent.multicast_max_branches,
        "table-wide max resident multicast branches (not per packet)"
    )
    multicast_flow_buffer_quota = Param.UInt32(
        Parent.multicast_flow_buffer_quota, "per-flow buffer quota"
    )
    multicast_max_outstanding_flits = Param.UInt32(
        Parent.multicast_max_outstanding_flits, "per-packet flit cap"
    )
    multicast_buffer_read_ports = Param.UInt32(
        Parent.multicast_buffer_read_ports, "fork buffer read ports"
    )
    multicast_admission_policy = Param.String(
        Parent.multicast_admission_policy, "multicast admission policy"
    )
    multicast_fork_mode = Param.String(
        Parent.multicast_fork_mode, "fork storage mode: shared | private"
    )
    multicast_branch_fifo_size = Param.UInt32(
        Parent.multicast_branch_fifo_size, "private fork: flits per branch FIFO"
    )
    multicast_tap_abandon_cycles = Param.UInt32(
        Parent.multicast_tap_abandon_cycles,
        "cycles a blocked local (tap) branch may wait before abandonment",
    )
    allow_unsafe_vcs1 = Param.Bool(
        Parent.allow_unsafe_vcs1,
        "allow enable_multicast at vcs_per_vnet=1 (deadlock analysis only)",
    )
    trace_tap_branch = Param.Bool(
        Parent.trace_tap_branch,
        "tap copies ride the multicast engine as an extra LOCAL branch",
    )
    enable_reduction = Param.Bool(
        Parent.enable_reduction, "enable in-network reduction"
    )
    reduction_max_contexts = Param.UInt32(
        Parent.reduction_max_contexts, "max concurrent reduction operations"
    )
    reduction_operand_buffer_bytes = Param.UInt32(
        Parent.reduction_operand_buffer_bytes, "operand buffer bytes"
    )
    reduction_max_packet_flits = Param.UInt32(
        Parent.reduction_max_packet_flits, "max payload flits per operation"
    )
    reduction_max_contributors = Param.UInt32(
        Parent.reduction_max_contributors, "max contributors per tree"
    )
    reduction_tree_config = Param.String(
        Parent.reduction_tree_config, "reduction tree description"
    )
    reduction_enable_local_contributor = Param.Bool(
        Parent.reduction_enable_local_contributor,
        "allow the local NI to contribute",
    )


add_citation(
    GarnetNetwork,
    """@inproceedings{Bharadwaj:2020:kite,
  author       = {Srikant Bharadwaj and
                  Jieming Yin and
                  Bradford M. Beckmann and
                  Tushar Krishna},
  title        = {Kite: {A} Family of Heterogeneous Interposer Topologies Enabled via
                  Accurate Interconnect Modeling},
  booktitle    = {57th {ACM/IEEE} Design Automation Conference, {DAC} 2020, San Francisco,
                  CA, USA, July 20-24, 2020},
  pages        = {1--6},
  publisher    = {{IEEE}},
  year         = {2020},
  url          = {https://doi.org/10.1109/DAC18072.2020.9218539},
  doi          = {10.1109/DAC18072.2020.9218539}
}
@inproceedings{Agarwal:2009:garnet,
  author       = {Niket Agarwal and
                  Tushar Krishna and
                  Li{-}Shiuan Peh and
                  Niraj K. Jha},
  title        = {{GARNET:} {A} detailed on-chip network model inside a full-system
                  simulator},
  booktitle    = {{IEEE} International Symposium on Performance Analysis of Systems
                  and Software, {ISPASS} 2009, April 26-28, 2009, Boston, Massachusetts,
                  USA, Proceedings},
  pages        = {33--42},
  publisher    = {{IEEE} Computer Society},
  year         = {2009},
  url          = {https://doi.org/10.1109/ISPASS.2009.4919636},
  doi          = {10.1109/ISPASS.2009.4919636}
}
""",
)
