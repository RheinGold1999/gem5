# Copyright (c) 2010 Advanced Micro Devices, Inc.
#               2016 Georgia Institute of Technology
#               2025 AIGCIC 3-channel fabric study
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

from common import FileSystemConfig

from topologies.BaseTopology import SimpleTopology

from m5.objects import *
from m5.params import *

# 3-channel ("3ch") mesh for the gem5-Garnet 3ch study
# (docs/gem5-garnet3-3ch-sim-design.md): every adjacent router pair is
# connected by THREE parallel unidirectional links per direction, one per
# channel, each restricted to its channel's vnets via supported_vnets.
#
# Routing stays weight-based-table XY (Garnet TABLE routing; E/W weight 1
# < N/S weight 2) computed PER VNET by Topology.cc, so all channels
# realize the same deterministic XY paths and simply arbitrate
# independently (SA/ST is per output port = per channel).
#
# Channel -> vnet mapping, selected from the protocol's vnet count:
#
#  * 4 vnets (AIGCIC_NOC): vnet0 = requests (RELAY_PUTX writes / burst
#    data), vnet2 = responses (RELAY_ACK / DATA), vnet1+vnet3 = the
#    cross-die vnets (idle in trace replay and in no-cross-die synthetic
#    runs; parked on the RD_REQ links so every vnet stays routable --
#    Topology.cc only builds a vnet's routes on links that support it).
#      WIDE   = [0]      (AW+W writes, R read data)
#      RD_REQ = [1, 3]
#      WR_RSP = [2]      (B acks)
#
#  * 3 vnets (AIGCIC_3CH protocol): type-split channels with the deadlock
#    ordering RD_REQ(0) -> WIDE(1) -> WR_RSP(2) (a channel may only depend
#    on higher-index channels: the read chain GETX->DATA and the write
#    chain PUTX->ACK both comply).
#
# All parallel links of a direction share the bare port direction name
# ("East"/"West"/"North"/"South"): Router::traceOutportForNext() matches
# by direction name and disambiguates by the flit's vnet (per-port vnet
# mask recorded at addOutPort).  The WIDE channel is created FIRST so the
# legacy first-match fallback (vnet < 0, e.g. the multicast engine's
# fan-out branches) also lands on the data channel.


class Mesh_XY_3ch(SimpleTopology):
    description = "Mesh_XY_3ch"

    def __init__(self, controllers):
        self.nodes = controllers

    def makeTopology(self, options, network, IntLink, ExtLink, Router):
        nodes = self.nodes

        num_routers = options.num_cpus
        num_rows = options.mesh_rows

        # default values for link latency and router latency.
        # Can be over-ridden on a per link/router basis
        link_latency = options.link_latency  # used by simple and garnet
        router_latency = options.router_latency  # only used by garnet

        # There must be an evenly divisible number of cntrls to routers
        # Also, obviously, the number or rows must be <= the number of routers
        cntrls_per_router, remainder = divmod(len(nodes), num_routers)
        assert num_rows > 0 and num_rows <= num_routers
        num_columns = int(num_routers / num_rows)
        assert num_columns * num_rows == num_routers

        # channel -> vnet list, by the protocol's vnet count (see header)
        # int() unwraps the m5.params.param_types.Unsigned proxy
        nv = int(network.number_of_virtual_networks)
        if nv == 4:
            # AIGCIC_NOC: requests(0) / XD(1,3) / responses(2)
            channels = [
                ("WIDE", [0]),
                ("RD_REQ", [1, 3]),
                ("WR_RSP", [2]),
            ]
        elif nv == 3:
            # AIGCIC_3CH: RD_REQ(0) / WIDE(1) / WR_RSP(2)
            channels = [
                ("WIDE", [1]),
                ("RD_REQ", [0]),
                ("WR_RSP", [2]),
            ]
        else:
            raise ValueError(
                "Mesh_XY_3ch: unsupported number_of_virtual_networks "
                f"{nv} (4 = AIGCIC_NOC, 3 = AIGCIC_3CH)"
            )

        # Create the routers in the mesh
        routers = [
            Router(router_id=i, latency=router_latency)
            for i in range(num_routers)
        ]
        network.routers = routers

        # link counter to set unique link ids
        link_count = 0

        # Add all but the remainder nodes to the list of nodes to be
        # uniformly distributed across the network.
        network_nodes = []
        remainder_nodes = []
        for node_index in range(len(nodes)):
            if node_index < (len(nodes) - remainder):
                network_nodes.append(nodes[node_index])
            else:
                remainder_nodes.append(nodes[node_index])

        # Connect each node to the appropriate router
        ext_links = []
        for i, n in enumerate(network_nodes):
            cntrl_level, router_id = divmod(i, num_routers)
            assert cntrl_level < cntrls_per_router
            # Option b (design doc section 8 deviation 1): split the local
            # hop per channel too -- one ExtLink per channel with a disjoint
            # supported_vnets set, all to the same router.  The controller's
            # NI then gets one out port per channel (each arbitrated
            # independently: 1 flit/cycle per channel instead of 1 total)
            # and the router one Local port per channel.  NI ids must stay
            # aligned with ext-node ids, so the per-node links are emitted
            # consecutively (Network.py dedupes netifs by first appearance).
            for _ch_name, ch_vnets in channels:
                ext_links.append(
                    ExtLink(
                        link_id=link_count,
                        ext_node=n,
                        int_node=routers[router_id],
                        latency=link_latency,
                        supported_vnets=ch_vnets,
                    )
                )
                link_count += 1

        # Connect the remaining nodes to router 0.  These should only be
        # DMA nodes.
        for i, node in enumerate(remainder_nodes):
            assert node.type == "DMA_Controller"
            assert i < remainder
            ext_links.append(
                ExtLink(
                    link_id=link_count,
                    ext_node=node,
                    int_node=routers[0],
                    latency=link_latency,
                )
            )
            link_count += 1

        network.ext_links = ext_links

        # Create the mesh links: three parallel links (one per channel)
        # for every unidirectional neighbor pair.
        int_links = []

        def mesh_link(src, dst, outport, inport, weight):
            nonlocal link_count
            for _ch_name, ch_vnets in channels:
                int_links.append(
                    IntLink(
                        link_id=link_count,
                        src_node=routers[src],
                        dst_node=routers[dst],
                        src_outport=outport,
                        dst_inport=inport,
                        latency=link_latency,
                        weight=weight,
                        supported_vnets=ch_vnets,
                    )
                )
                link_count += 1

        # East output to West input links (weight = 1)
        for row in range(num_rows):
            for col in range(num_columns):
                if col + 1 < num_columns:
                    east_out = col + (row * num_columns)
                    west_in = (col + 1) + (row * num_columns)
                    mesh_link(east_out, west_in, "East", "West", 1)

        # West output to East input links (weight = 1)
        for row in range(num_rows):
            for col in range(num_columns):
                if col + 1 < num_columns:
                    east_in = col + (row * num_columns)
                    west_out = (col + 1) + (row * num_columns)
                    mesh_link(west_out, east_in, "West", "East", 1)

        # North output to South input links (weight = 2)
        for col in range(num_columns):
            for row in range(num_rows):
                if row + 1 < num_rows:
                    north_out = col + (row * num_columns)
                    south_in = col + ((row + 1) * num_columns)
                    mesh_link(north_out, south_in, "North", "South", 2)

        # South output to North input links (weight = 2)
        for col in range(num_columns):
            for row in range(num_rows):
                if row + 1 < num_rows:
                    north_in = col + (row * num_columns)
                    south_out = col + ((row + 1) * num_columns)
                    mesh_link(south_out, north_in, "South", "North", 2)

        network.int_links = int_links

    # Register nodes with filesystem
    def registerTopology(self, options):
        for i in range(options.num_cpus):
            FileSystemConfig.register_node(
                [i], MemorySize(options.mem_size) // options.num_cpus, i
            )
