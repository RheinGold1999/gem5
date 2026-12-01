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

import math

import m5
from m5.defines import buildEnv
from m5.objects import *
from m5.util import (
    addToPath,
    fatal,
    warn,
)


def define_options(parser):
    # By default, ruby uses the simple timing cpu and the X86 ISA
    parser.set_defaults(cpu_type="X86TimingSimpleCPU")

    parser.add_argument(
        "--topology",
        type=str,
        default="Crossbar",
        help="check configs/topologies for complete set",
    )
    parser.add_argument(
        "--mesh-rows",
        type=int,
        default=0,
        help="the number of rows in the mesh topology",
    )
    parser.add_argument(
        "--network",
        default="simple",
        choices=["simple", "garnet"],
        help="""'simple'|'garnet' (garnet2.0 will be deprecated.)""",
    )
    parser.add_argument(
        "--router-latency",
        action="store",
        type=int,
        default=1,
        help="""number of pipeline stages in the garnet router.
            Has to be >= 1.
            Can be over-ridden on a per router basis
            in the topology file.""",
    )
    parser.add_argument(
        "--link-latency",
        action="store",
        type=int,
        default=1,
        help="""latency of each link the simple/garnet networks.
        Has to be >= 1. Can be over-ridden on a per link basis
        in the topology file.""",
    )
    parser.add_argument(
        "--ni-out-latency",
        action="store",
        type=int,
        default=1,
        help="""garnet only: cycles a flit waits in the NI out VC
        (after flitization) before the out-link event is scheduled.
        1 = legacy behaviour (first flit on the wire 1 cycle after
        flitization). Has to be >= 1.""",
    )
    parser.add_argument(
        "--link-width-bits",
        action="store",
        type=int,
        default=128,
        help="width in bits for all links inside garnet.",
    )
    parser.add_argument(
        "--vcs-per-vnet",
        action="store",
        type=int,
        default=4,
        help="""number of virtual channels per virtual network
            inside garnet network.""",
    )
    parser.add_argument(
        "--buffers-per-data-vc",
        action="store",
        type=int,
        default=4,
        help="""flit buffers per VC on data-typed vnets (credit count;
            garnet network).""",
    )
    parser.add_argument(
        "--buffers-per-ctrl-vc",
        action="store",
        type=int,
        default=1,
        help="""flit buffers per VC on ctrl-typed vnets (credit count;
            garnet network).""",
    )
    parser.add_argument(
        "--routing-algorithm",
        action="store",
        type=int,
        default=0,
        help="""routing algorithm in network.
            0: weight-based table
            1: XY (for Mesh. see garnet/RoutingUnit.cc)
            2: Custom (see garnet/RoutingUnit.cc""",
    )
    parser.add_argument(
        "--network-fault-model",
        action="store_true",
        default=False,
        help="""enable network fault model:
            see src/mem/ruby/network/fault_model/""",
    )
    parser.add_argument(
        "--garnet-deadlock-threshold",
        action="store",
        type=int,
        default=50000,
        help="network-level deadlock threshold.",
    )
    parser.add_argument(
        "--switch-arbiter",
        type=str,
        default="round_robin",
        choices=["round_robin", "router_age_based", "global_age_based"],
        help="""switch arbitration policy in garnet:
            round_robin: default round-robin arbitration;
            router_age_based: oldest-first based on the enqueue time at
            this router (local age);
            global_age_based: oldest-first based on the enqueue time at
            the source network interface (end-to-end age).""",
    )
    parser.add_argument(
        "--simple-physical-channels",
        action="store_true",
        default=False,
        help="""SimpleNetwork links uses a separate physical
            channel for each virtual network""",
    )
    parser.add_argument(
        "--enable-multicast",
        action="store_true",
        default=False,
        help="""router_in_network: enable in-router multicast replication.
            Off = stock Garnet crossbar path; a plan fan-out is then
            realized by the driver's default eject + owning-tester
            re-inject (--trace-fanout-reinject).  On = the in-router fork
            engine, which forces reinject off.  Requires vcs_per_vnet >= 2
            when enabled (a branch needs an output VC of its own).""",
    )
    parser.add_argument(
        "--multicast-buffer-capacity",
        type=int,
        default=128,
        help="router_in_network: shared fork buffer entries (flits).",
    )
    parser.add_argument(
        "--multicast-max-packet-flits",
        type=int,
        default=32,
        help="router_in_network: max flits of one admitted multicast packet.",
    )
    parser.add_argument(
        "--multicast-max-flows",
        type=int,
        default=16,
        help="router_in_network: max concurrent multicast flows.",
    )
    parser.add_argument(
        "--multicast-max-packets",
        type=int,
        default=32,
        help="router_in_network: max concurrent multicast packet contexts.",
    )
    parser.add_argument(
        "--multicast-max-branches",
        type=int,
        default=32,
        help="router_in_network: max branches resident TABLE-WIDE (sum "
             "over all resident packets), not per packet.",
    )
    parser.add_argument(
        "--multicast-fork-mode",
        choices=["shared", "private"],
        default="shared",
        help="router_in_network: fork storage mode.  shared = one copy per "
             "flit + per-branch refcounts; an entry is freed only when EVERY "
             "branch has sent it (a join, which can close a resource cycle). "
             "private = every branch owns an independent FIFO of its own "
             "copies; a send frees only its own slot, so no fork entry has a "
             "conjunction release and the XY/dateline channel order covers "
             "all fork back-pressure.",
    )
    parser.add_argument(
        "--multicast-branch-fifo-size",
        type=int,
        default=0,
        help="router_in_network: private fork mode - flits per branch FIFO "
             "(0 = max_packet_flits, so a whole packet always fits).",
    )
    parser.add_argument(
        "--multicast-flow-buffer-quota",
        type=int,
        default=0,
        help="router_in_network: per-flow buffer quota (0 = whole buffer).",
    )
    parser.add_argument(
        "--multicast-max-outstanding-flits",
        type=int,
        default=0,
        help="""router_in_network: cap on reserved+used flits per packet
            (length*branches; 0 = unlimited).""",
    )
    parser.add_argument(
        "--multicast-buffer-read-ports",
        type=int,
        default=1,
        help="router_in_network: fork buffer read ports.",
    )
    parser.add_argument(
        "--multicast-admission-policy",
        type=str,
        default="full_packet",
        help="router_in_network: multicast admission policy (v1 only "
             "supports full_packet).",
    )
    parser.add_argument(
        "--multicast-tap-abandon-cycles",
        type=int,
        default=0,
        metavar="CYCLES",
        help="router_in_network: with --trace-tap-copy-mode=branch, how many "
             "cycles a LOCAL (tap) branch may stay blocked on an out-VC "
             "before it is abandoned (its remaining fork-buffer references "
             "are dropped unsent, counted in multicast_tap_branch_abandoned "
             "/ multicast_tap_flits_dropped).  0 (default) = never abandon, "
             "i.e. the tap copy is lossless; a stuck tap branch then pins its "
             "packet's buffer entries and can back-pressure admission.  A "
             "branch that already owns an out-VC is never abandoned.",
    )
    parser.add_argument(
        "--enable-reduction",
        action="store_true",
        default=False,
        help="""router_in_network: enable in-network reduction.  Off = stock
            Garnet behaviour exactly.""",
    )
    parser.add_argument(
        "--reduction-max-contexts",
        type=int,
        default=8,
        help="router_in_network: max concurrent reduction operations.",
    )
    parser.add_argument(
        "--reduction-operand-buffer-bytes",
        type=int,
        default=4096,
        help="router_in_network: operand buffer bytes per router.",
    )
    parser.add_argument(
        "--reduction-max-packet-flits",
        type=int,
        default=32,
        help="router_in_network: max payload flits per operation.",
    )
    parser.add_argument(
        "--reduction-max-contributors",
        type=int,
        default=8,
        help="router_in_network: max contributors per tree.",
    )
    parser.add_argument(
        "--reduction-tree-config",
        type=str,
        default="",
        help="""router_in_network: reduction trees, ';'-separated entries:
            tree=<id>,router=<r>,rank=<n>,parent=<port|->,
            parent_router=<r|->,children=<p1|p2>,local=<0|1>.""",
    )
    parser.add_argument(
        "--reduction-tree-from-plan",
        action="store_true",
        default=False,
        help="""Trace replay: derive one root reduction tree per merge-owner
            router of --trace-plan (children = all four input directions),
            so plan merge members can be fed to the engine.  Mutually
            exclusive with --reduction-tree-config.""",
    )
    parser.add_argument(
        "--reduction-enable-local-contributor",
        action="store_true",
        default=False,
        help="router_in_network: allow the local NI to contribute.",
    )


def create_network(options, ruby):
    # Allow legacy users to use garnet through garnet2.0 option
    # until next gem5 release.
    if options.network == "garnet2.0":
        warn(
            "Usage of option 'garnet2.0' will be depracated. "
            "Please use 'garnet' for using the latest garnet "
            "version. Current version: 3.0"
        )
        options.network = "garnet"

    # Set the network classes based on the command line options
    if options.network == "garnet":
        NetworkClass = GarnetNetwork
        IntLinkClass = GarnetIntLink
        ExtLinkClass = GarnetExtLink
        RouterClass = GarnetRouter
        InterfaceClass = GarnetNetworkInterface

    else:
        NetworkClass = SimpleNetwork
        IntLinkClass = SimpleIntLink
        ExtLinkClass = SimpleExtLink
        RouterClass = Switch
        InterfaceClass = None

    # Instantiate the network object
    # so that the controllers can connect to it.
    network = NetworkClass(
        ruby_system=ruby,
        topology=options.topology,
        routers=[],
        ext_links=[],
        int_links=[],
        netifs=[],
    )

    return (network, IntLinkClass, ExtLinkClass, RouterClass, InterfaceClass)


def init_network(options, network, InterfaceClass):
    if options.network == "garnet":
        network.num_rows = options.mesh_rows
        network.vcs_per_vnet = options.vcs_per_vnet
        # getattr fallback: not every driver's parser defines these
        network.buffers_per_data_vc = getattr(
            options, "buffers_per_data_vc", 4)
        network.buffers_per_ctrl_vc = getattr(
            options, "buffers_per_ctrl_vc", 1)
        network.ni_flit_size = options.link_width_bits / 8
        network.routing_algorithm = options.routing_algorithm
        network.garnet_deadlock_threshold = options.garnet_deadlock_threshold
        network.switch_arbiter = options.switch_arbiter

        network.enable_multicast = getattr(options, "enable_multicast", False)
        network.multicast_buffer_capacity = getattr(
            options, "multicast_buffer_capacity", 128)
        network.multicast_max_packet_flits = getattr(
            options, "multicast_max_packet_flits", 32)
        network.multicast_max_flows = getattr(
            options, "multicast_max_flows", 16)
        network.multicast_max_packets = getattr(
            options, "multicast_max_packets", 32)
        network.multicast_max_branches = getattr(
            options, "multicast_max_branches", 32)
        network.multicast_fork_mode = getattr(
            options, "multicast_fork_mode", "shared")
        network.multicast_branch_fifo_size = getattr(
            options, "multicast_branch_fifo_size", 0)
        network.multicast_flow_buffer_quota = getattr(
            options, "multicast_flow_buffer_quota", 0)
        network.multicast_max_outstanding_flits = getattr(
            options, "multicast_max_outstanding_flits", 0)
        network.multicast_buffer_read_ports = getattr(
            options, "multicast_buffer_read_ports", 1)
        network.multicast_admission_policy = getattr(
            options, "multicast_admission_policy", "full_packet")
        network.multicast_tap_abandon_cycles = getattr(
            options, "multicast_tap_abandon_cycles", 0)
        network.enable_reduction = getattr(options, "enable_reduction", False)
        network.reduction_max_contexts = getattr(
            options, "reduction_max_contexts", 8)
        network.reduction_operand_buffer_bytes = getattr(
            options, "reduction_operand_buffer_bytes", 4096)
        network.reduction_max_packet_flits = getattr(
            options, "reduction_max_packet_flits", 32)
        network.reduction_max_contributors = getattr(
            options, "reduction_max_contributors", 8)
        network.reduction_tree_config = getattr(
            options, "reduction_tree_config", "")
        network.reduction_enable_local_contributor = getattr(
            options, "reduction_enable_local_contributor", False)

        # Create Bridges and connect them to the corresponding links
        for intLink in network.int_links:
            intLink.src_net_bridge = NetworkBridge(
                link=intLink.network_link,
                vtype="OBJECT_LINK",
                width=intLink.src_node.width,
            )
            intLink.src_cred_bridge = NetworkBridge(
                link=intLink.credit_link,
                vtype="LINK_OBJECT",
                width=intLink.src_node.width,
            )
            intLink.dst_net_bridge = NetworkBridge(
                link=intLink.network_link,
                vtype="LINK_OBJECT",
                width=intLink.dst_node.width,
            )
            intLink.dst_cred_bridge = NetworkBridge(
                link=intLink.credit_link,
                vtype="OBJECT_LINK",
                width=intLink.dst_node.width,
            )

        for extLink in network.ext_links:
            ext_net_bridges = []
            ext_net_bridges.append(
                NetworkBridge(
                    link=extLink.network_links[0],
                    vtype="OBJECT_LINK",
                    width=extLink.width,
                )
            )
            ext_net_bridges.append(
                NetworkBridge(
                    link=extLink.network_links[1],
                    vtype="LINK_OBJECT",
                    width=extLink.width,
                )
            )
            extLink.ext_net_bridge = ext_net_bridges

            ext_credit_bridges = []
            ext_credit_bridges.append(
                NetworkBridge(
                    link=extLink.credit_links[0],
                    vtype="LINK_OBJECT",
                    width=extLink.width,
                )
            )
            ext_credit_bridges.append(
                NetworkBridge(
                    link=extLink.credit_links[1],
                    vtype="OBJECT_LINK",
                    width=extLink.width,
                )
            )
            extLink.ext_cred_bridge = ext_credit_bridges

            int_net_bridges = []
            int_net_bridges.append(
                NetworkBridge(
                    link=extLink.network_links[0],
                    vtype="LINK_OBJECT",
                    width=extLink.int_node.width,
                )
            )
            int_net_bridges.append(
                NetworkBridge(
                    link=extLink.network_links[1],
                    vtype="OBJECT_LINK",
                    width=extLink.int_node.width,
                )
            )
            extLink.int_net_bridge = int_net_bridges

            int_cred_bridges = []
            int_cred_bridges.append(
                NetworkBridge(
                    link=extLink.credit_links[0],
                    vtype="OBJECT_LINK",
                    width=extLink.int_node.width,
                )
            )
            int_cred_bridges.append(
                NetworkBridge(
                    link=extLink.credit_links[1],
                    vtype="LINK_OBJECT",
                    width=extLink.int_node.width,
                )
            )
            extLink.int_cred_bridge = int_cred_bridges

    if options.network == "simple":
        if options.simple_physical_channels:
            network.physical_vnets_channels = [1] * int(
                network.number_of_virtual_networks
            )
        network.setup_buffers()

    if InterfaceClass != None:
        # One NI per external node, not per ExtLink.  Topologies that fan a
        # node out over several ExtLinks (per-channel local links, e.g.
        # Mesh_XY_3ch option b) would otherwise create one NI per link,
        # while the C++ side indexes m_nis by ext-node id
        # (GarnetNetwork::makeExtOutLink).  Dedupe by ext_node preserving
        # first-appearance order (the ext-node id order), so NI id ==
        # ext-node id still holds.  With one link per node (every other
        # topology) this is a no-op.
        seen_nodes = []
        for link in network.ext_links:
            if link.ext_node not in seen_nodes:
                seen_nodes.append(link.ext_node)
        netifs = [
            InterfaceClass(id=i, ni_out_latency=options.ni_out_latency)
            for (i, n) in enumerate(seen_nodes)
        ]
        network.netifs = netifs

    if options.network_fault_model:
        assert options.network == "garnet"
        network.enable_fault_model = True
        network.fault_model = FaultModel()
