/*
 * Copyright (c) 2020 Advanced Micro Devices, Inc.
 * Copyright (c) 2008 Princeton University
 * Copyright (c) 2016 Georgia Institute of Technology
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */


#include "mem/ruby/network/garnet/GarnetNetwork.hh"

#include <algorithm>
#include <cmath>
#include <cassert>

#include "base/cast.hh"
#include "base/compiler.hh"
#include "debug/RubyNetwork.hh"
#include "mem/ruby/common/NetDest.hh"
#include "mem/ruby/network/MessageBuffer.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/CreditLink.hh"
#include "mem/ruby/network/garnet/GarnetLink.hh"
#include "mem/ruby/network/garnet/NetworkInterface.hh"
#include "mem/ruby/network/garnet/NetworkLink.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/slicc_interface/Message.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

// Empirical quantile of a SORTED sample, linear interpolation between
// adjacent order statistics (numpy's default): q*(n-1) -> floor/ceil mix.
static double
quantile(const std::vector<uint32_t>& sorted, double q)
{
    const size_t n = sorted.size();
    assert(n > 0);
    double idx = q * (n - 1);
    size_t lo = (size_t)std::floor(idx);
    size_t hi = (size_t)std::ceil(idx);
    if (lo == hi)
        return sorted[lo];
    double frac = idx - lo;
    return sorted[lo] + frac * (sorted[hi] - sorted[lo]);
}

/*
 * GarnetNetwork sets up the routers and links and collects stats.
 * Default parameters (GarnetNetwork.py) can be overwritten from command line
 * (see configs/network/Network.py)
 */

GarnetNetwork::GarnetNetwork(const Params &p)
    : Network(p)
{
    m_num_rows = p.num_rows;
    m_ni_flit_size = p.ni_flit_size;
    m_max_vcs_per_vnet = 0;
    m_buffers_per_data_vc = p.buffers_per_data_vc;
    m_buffers_per_ctrl_vc = p.buffers_per_ctrl_vc;
    m_routing_algorithm = p.routing_algorithm;
    m_switch_arbiter = (SwitchArbiterPolicy)p.switch_arbiter;
    m_next_packet_id = 0;

    m_enable_fault_model = p.enable_fault_model;
    if (m_enable_fault_model)
        fault_model = p.fault_model;

    // trace replay: enabled when a plan file is configured; the global
    // scheduler attaches itself during its own init()
    m_trace_plan_file = p.trace_plan_file;
    // In-router multicast replication mode (trace replay only).
    if (p.trace_mcast_replication == "off") {
        m_trace_mcast_mode = 0;
    } else if (p.trace_mcast_replication == "serial") {
        m_trace_mcast_mode = 1;
    } else if (p.trace_mcast_replication == "parallel") {
        m_trace_mcast_mode = 2;
    } else {
        fatal("trace_mcast_replication='%s': expected off|serial|parallel",
              p.trace_mcast_replication);
    }
    // XY class mode (serial|parallel) needs disjoint VC classes for row/col
    // legs: class 0 owns the even offsets of each vnet, class 1 the odd ones.
    // That requires >= 2 VCs per vnet and an even count (an odd count would
    // give class 1 one fewer VC than class 0).  The authoritative check is in
    // the driver (--vcs-per-vnet is a driver arg); this one guards Python
    // configs that bypass it.  Router-level enforcement happens lazily on
    // first leg allocation (panic_if in SwitchAllocator::grantLeg).
    if (m_trace_mcast_mode != 0 && !p.trace_plan_file.empty()) {
        // p.vcs_per_vnet is the NI default; routers may override per-router,
        // so only a soft check here (the hard check lives in the driver and
        // in grantLeg's panic).
        warn_if(p.vcs_per_vnet < 2 || (p.vcs_per_vnet % 2) != 0,
                "trace_mcast_replication=%s with vcs_per_vnet=%d: XY class "
                "mode requires >=2 and even; the mapping (class 0 = even "
                "offsets, class 1 = odd offsets) will not cover all VCs",
                p.trace_mcast_replication, p.vcs_per_vnet);
    }
    m_trace_tap_real = p.trace_tap_real;
    m_trace_tap_perflit = p.trace_tap_perflit;
    m_trace_tap_bw = p.trace_tap_bw;
    m_trace_tap_copybuf = p.trace_tap_copybuf;
    m_trace_tap_copybuf_depth = p.trace_tap_copybuf_depth;
    m_trace_tap_branch = p.trace_tap_branch;
    fatal_if(p.trace_tap_branch && !p.trace_tap_real,
             "trace_tap_branch requires trace_tap_real (the branch carries a "
             "real copy of the tapped stream)");
    fatal_if(p.trace_tap_branch && !p.enable_multicast,
             "trace_tap_branch requires enable_multicast (the tap copy is an "
             "extra LOCAL branch of the in-router multicast engine)");
    fatal_if(p.trace_tap_branch && p.trace_tap_copybuf,
             "trace_tap_branch and trace_tap_copybuf are two different tap "
             "realizations: the buffer clones at hook time into a private "
             "FIFO (no out-VC, never ejected), the branch sends a real "
             "multi-flit packet through the Local port");
    fatal_if(p.trace_tap_branch && p.trace_tap_perflit,
             "trace_tap_branch and trace_tap_perflit are two different tap "
             "realizations (a branch keeps the Local out-VC for the whole "
             "copy, perflit reshapes every flit into HEAD_TAIL)");
    fatal_if(p.trace_tap_perflit && !p.trace_tap_real,
             "trace_tap_perflit requires trace_tap_real");
    fatal_if(p.trace_tap_copybuf && !p.trace_tap_real,
             "trace_tap_copybuf requires trace_tap_real (a copy buffer holds "
             "real tap copies)");
    fatal_if(p.trace_tap_copybuf && p.trace_tap_perflit,
             "trace_tap_copybuf and trace_tap_perflit are two different tap "
             "realizations: copybuf puts a copy in the input port's own FIFO "
             "(no copy leg, no out-VC), perflit rides the packet's copy legs "
             "on the Local port.  Do not combine them");
    fatal_if(p.trace_tap_copybuf_depth == 0,
             "trace_tap_copybuf_depth must be >= 1 flit");
    fatal_if(p.trace_tap_bw > 0 && !p.trace_tap_perflit,
             "trace_tap_bw=%d requires trace_tap_perflit: in packet mode a "
             "tap copy is one multi-flit packet holding a packet-length "
             "out-VC, so the Local door cannot hand out several copies per "
             "cycle", p.trace_tap_bw);
    if (!p.trace_plan_file.empty()) {
        m_trace_replay = std::make_unique<TraceReplay>();
        m_trace_replay->setMcastMode(m_trace_mcast_mode);
        m_trace_replay->setTapReal(m_trace_tap_real);
    }

    m_vnet_type.resize(m_virtual_networks);

    for (int i = 0 ; i < m_virtual_networks ; i++) {
        if (m_vnet_type_names[i] == "response")
            m_vnet_type[i] = DATA_VNET_; // carries data (and ctrl) packets
        else
            m_vnet_type[i] = CTRL_VNET_; // carries only ctrl packets
    }

    // record the routers
    for (std::vector<BasicRouter*>::const_iterator i =  p.routers.begin();
         i != p.routers.end(); ++i) {
        Router* router = safe_cast<Router*>(*i);
        m_routers.push_back(router);

        // initialize the router's network pointers
        router->init_net_ptr(this);
    }

    // record the network interfaces
    for (std::vector<ClockedObject*>::const_iterator i = p.netifs.begin();
         i != p.netifs.end(); ++i) {
        NetworkInterface *ni = safe_cast<NetworkInterface *>(*i);
        m_nis.push_back(ni);
        ni->init_net_ptr(this);
    }

    // Print Garnet version
    inform("Garnet version %s\n", garnetVersion);
}

void
GarnetNetwork::init()
{
    Network::init();

    for (int i=0; i < m_nodes; i++) {
        m_nis[i]->addNode(m_toNetQueues[i], m_fromNetQueues[i]);
    }

    // The topology pointer should have already been initialized in the
    // parent network constructor
    assert(m_topology_ptr != NULL);
    m_topology_ptr->createLinks(this);

    // Initialize topology specific parameters
    if (getNumRows() > 0) {
        // Only for Mesh topology
        // m_num_rows and m_num_cols are only used for
        // implementing XY or custom routing in RoutingUnit.cc
        m_num_rows = getNumRows();
        m_num_cols = m_routers.size() / m_num_rows;
        assert(m_num_rows * m_num_cols == m_routers.size());
    } else {
        m_num_rows = -1;
        m_num_cols = -1;
    }

    // FaultModel: declare each router to the fault model
    if (isFaultModelEnabled()) {
        for (std::vector<Router*>::const_iterator i= m_routers.begin();
             i != m_routers.end(); ++i) {
            Router* router = safe_cast<Router*>(*i);
            [[maybe_unused]] int router_id =
                fault_model->declare_router(router->get_num_inports(),
                                            router->get_num_outports(),
                                            router->get_vc_per_vnet(),
                                            getBuffersPerDataVC(),
                                            getBuffersPerCtrlVC());
            assert(router_id == router->get_id());
            router->printAggregateFaultProbability(std::cout);
            router->printFaultVector(std::cout);
        }
    }

    // trace replay: load the plan once the topology (and thus the router
    // count / column count) is known
    if (m_trace_replay) {
        fatal_if(m_num_cols <= 0, "trace replay requires a mesh topology");
        m_trace_replay->loadPlan(m_trace_plan_file, m_num_cols,
                                 (int)m_routers.size(), getRubySystem());
    }
}

/*
 * This function creates a link from the Network Interface (NI)
 * into the Network.
 * It creates a Network Link from the NI to a Router and a Credit Link from
 * the Router to the NI
*/

void
GarnetNetwork::makeExtInLink(NodeID global_src, SwitchID dest, BasicLink* link,
                             std::vector<NetDest>& routing_table_entry)
{
    NodeID local_src = getLocalNodeID(global_src);
    assert(local_src < m_nodes);

    GarnetExtLink* garnet_link = safe_cast<GarnetExtLink*>(link);

    // GarnetExtLink is bi-directional
    NetworkLink* net_link = garnet_link->m_network_links[LinkDirection_In];
    net_link->setType(EXT_IN_);
    CreditLink* credit_link = garnet_link->m_credit_links[LinkDirection_In];

    m_networklinks.push_back(net_link);
    m_creditlinks.push_back(credit_link);

    PortDirection dst_inport_dirn = "Local";

    m_max_vcs_per_vnet = std::max(m_max_vcs_per_vnet,
                             m_routers[dest]->get_vc_per_vnet());

    /*
     * We check if a bridge was enabled at any end of the link.
     * The bridge is enabled if either of clock domain
     * crossing (CDC) or Serializer-Deserializer(SerDes) unit is
     * enabled for the link at each end. The bridge encapsulates
     * the functionality for both CDC and SerDes and is a Consumer
     * object similiar to a NetworkLink.
     *
     * If a bridge was enabled we connect the NI and Routers to
     * bridge before connecting the link. Example, if an external
     * bridge is enabled, we would connect:
     * NI--->NetworkBridge--->GarnetExtLink---->Router
     */
    if (garnet_link->extBridgeEn) {
        DPRINTF(RubyNetwork, "Enable external bridge for %s\n",
            garnet_link->name());
        NetworkBridge *n_bridge = garnet_link->extNetBridge[LinkDirection_In];
        m_nis[local_src]->
        addOutPort(n_bridge,
                   garnet_link->extCredBridge[LinkDirection_In],
                   dest, m_routers[dest]->get_vc_per_vnet());
        m_networkbridges.push_back(n_bridge);
    } else {
        m_nis[local_src]->addOutPort(net_link, credit_link, dest,
            m_routers[dest]->get_vc_per_vnet());
    }

    if (garnet_link->intBridgeEn) {
        DPRINTF(RubyNetwork, "Enable internal bridge for %s\n",
            garnet_link->name());
        NetworkBridge *n_bridge = garnet_link->intNetBridge[LinkDirection_In];
        m_routers[dest]->
            addInPort(dst_inport_dirn,
                      n_bridge,
                      garnet_link->intCredBridge[LinkDirection_In]);
        m_networkbridges.push_back(n_bridge);
    } else {
        m_routers[dest]->addInPort(dst_inport_dirn, net_link, credit_link);
    }

}

/*
 * This function creates a link from the Network to a NI.
 * It creates a Network Link from a Router to the NI and
 * a Credit Link from NI to the Router
*/

void
GarnetNetwork::makeExtOutLink(SwitchID src, NodeID global_dest,
                              BasicLink* link,
                              std::vector<NetDest>& routing_table_entry)
{
    NodeID local_dest = getLocalNodeID(global_dest);
    assert(local_dest < m_nodes);
    assert(src < m_routers.size());
    assert(m_routers[src] != NULL);

    GarnetExtLink* garnet_link = safe_cast<GarnetExtLink*>(link);

    // GarnetExtLink is bi-directional
    NetworkLink* net_link = garnet_link->m_network_links[LinkDirection_Out];
    net_link->setType(EXT_OUT_);
    CreditLink* credit_link = garnet_link->m_credit_links[LinkDirection_Out];

    m_networklinks.push_back(net_link);
    m_creditlinks.push_back(credit_link);

    PortDirection src_outport_dirn = "Local";

    m_max_vcs_per_vnet = std::max(m_max_vcs_per_vnet,
                             m_routers[src]->get_vc_per_vnet());

    /*
     * We check if a bridge was enabled at any end of the link.
     * The bridge is enabled if either of clock domain
     * crossing (CDC) or Serializer-Deserializer(SerDes) unit is
     * enabled for the link at each end. The bridge encapsulates
     * the functionality for both CDC and SerDes and is a Consumer
     * object similiar to a NetworkLink.
     *
     * If a bridge was enabled we connect the NI and Routers to
     * bridge before connecting the link. Example, if an external
     * bridge is enabled, we would connect:
     * NI<---NetworkBridge<---GarnetExtLink<----Router
     */
    if (garnet_link->extBridgeEn) {
        DPRINTF(RubyNetwork, "Enable external bridge for %s\n",
            garnet_link->name());
        NetworkBridge *n_bridge = garnet_link->extNetBridge[LinkDirection_Out];
        m_nis[local_dest]->
            addInPort(n_bridge, garnet_link->extCredBridge[LinkDirection_Out]);
        m_networkbridges.push_back(n_bridge);
    } else {
        m_nis[local_dest]->addInPort(net_link, credit_link);
    }

    // Widened tap door (per-flit tap copies): the router->NI link carries the
    // ordinary flit PLUS up to trace_tap_bw TAP COPY slots per cycle.  Only
    // meaningful on an unbridged ext-out link: with a bridge the router's out
    // queue feeds the bridge instead, so the knob silently stays at 1
    // flit/cycle there (the bridge path is not used by AIGCIC_NOC).
    net_link->setTapBandwidth(m_trace_tap_perflit ? (int)m_trace_tap_bw : 0);
    if (m_trace_tap_perflit && m_trace_tap_bw > 0)
        net_link->setNetPtr(this);   // trace_tap_bw verification counters

    if (garnet_link->intBridgeEn) {
        DPRINTF(RubyNetwork, "Enable internal bridge for %s\n",
            garnet_link->name());
        NetworkBridge *n_bridge = garnet_link->intNetBridge[LinkDirection_Out];
        m_routers[src]->
            addOutPort(src_outport_dirn,
                       n_bridge,
                       routing_table_entry, link->m_weight,
                       garnet_link->intCredBridge[LinkDirection_Out],
                       m_routers[src]->get_vc_per_vnet());
        m_networkbridges.push_back(n_bridge);
    } else {
        m_routers[src]->
            addOutPort(src_outport_dirn, net_link,
                       routing_table_entry,
                       link->m_weight, credit_link,
                       m_routers[src]->get_vc_per_vnet());
    }
}

/*
 * This function creates an internal network link between two routers.
 * It adds both the network link and an opposite credit link.
*/

void
GarnetNetwork::makeInternalLink(SwitchID src, SwitchID dest, BasicLink* link,
                                std::vector<NetDest>& routing_table_entry,
                                PortDirection src_outport_dirn,
                                PortDirection dst_inport_dirn)
{
    GarnetIntLink* garnet_link = safe_cast<GarnetIntLink*>(link);

    // GarnetIntLink is unidirectional
    NetworkLink* net_link = garnet_link->m_network_link;
    net_link->setType(INT_);
    CreditLink* credit_link = garnet_link->m_credit_link;

    m_networklinks.push_back(net_link);
    m_creditlinks.push_back(credit_link);

    m_max_vcs_per_vnet = std::max(m_max_vcs_per_vnet,
                             std::max(m_routers[dest]->get_vc_per_vnet(),
                             m_routers[src]->get_vc_per_vnet()));

    /*
     * We check if a bridge was enabled at any end of the link.
     * The bridge is enabled if either of clock domain
     * crossing (CDC) or Serializer-Deserializer(SerDes) unit is
     * enabled for the link at each end. The bridge encapsulates
     * the functionality for both CDC and SerDes and is a Consumer
     * object similiar to a NetworkLink.
     *
     * If a bridge was enabled we connect the NI and Routers to
     * bridge before connecting the link. Example, if a source
     * bridge is enabled, we would connect:
     * Router--->NetworkBridge--->GarnetIntLink---->Router
     */
    if (garnet_link->dstBridgeEn) {
        DPRINTF(RubyNetwork, "Enable destination bridge for %s\n",
            garnet_link->name());
        NetworkBridge *n_bridge = garnet_link->dstNetBridge;
        m_routers[dest]->addInPort(dst_inport_dirn, n_bridge,
                                   garnet_link->dstCredBridge);
        m_networkbridges.push_back(n_bridge);
    } else {
        m_routers[dest]->addInPort(dst_inport_dirn, net_link, credit_link);
    }

    if (garnet_link->srcBridgeEn) {
        DPRINTF(RubyNetwork, "Enable source bridge for %s\n",
            garnet_link->name());
        NetworkBridge *n_bridge = garnet_link->srcNetBridge;
        m_routers[src]->
            addOutPort(src_outport_dirn, n_bridge,
                       routing_table_entry,
                       link->m_weight, garnet_link->srcCredBridge,
                       m_routers[dest]->get_vc_per_vnet());
        m_networkbridges.push_back(n_bridge);
    } else {
        m_routers[src]->addOutPort(src_outport_dirn, net_link,
                        routing_table_entry,
                        link->m_weight, credit_link,
                        m_routers[dest]->get_vc_per_vnet());
    }
}

// Total routers in the network
int
GarnetNetwork::getNumRouters()
{
    return m_routers.size();
}

// Get ID of router connected to a NI.
int
GarnetNetwork::get_router_id(int global_ni, int vnet)
{
    NodeID local_ni = getLocalNodeID(global_ni);

    return m_nis[local_ni]->get_router_id(vnet);
}

void
GarnetNetwork::regStats()
{
    Network::regStats();

    if (m_trace_replay) {
        m_trace_replay->regStats(name());
    }

    // Packets
    m_packets_received
        .init(m_virtual_networks)
        .name(name() + ".packets_received")
        .flags(statistics::pdf | statistics::total | statistics::nozero |
            statistics::oneline)
        ;

    m_packets_injected
        .init(m_virtual_networks)
        .name(name() + ".packets_injected")
        .flags(statistics::pdf | statistics::total | statistics::nozero |
            statistics::oneline)
        ;

    m_packet_network_latency
        .init(m_virtual_networks)
        .name(name() + ".packet_network_latency")
        .flags(statistics::oneline)
        ;

    m_packet_queueing_latency
        .init(m_virtual_networks)
        .name(name() + ".packet_queueing_latency")
        .flags(statistics::oneline)
        ;

    for (int i = 0; i < m_virtual_networks; i++) {
        m_packets_received.subname(i, csprintf("vnet-%i", i));
        m_packets_injected.subname(i, csprintf("vnet-%i", i));
        m_packet_network_latency.subname(i, csprintf("vnet-%i", i));
        m_packet_queueing_latency.subname(i, csprintf("vnet-%i", i));
    }

    m_avg_packet_vnet_latency
        .name(name() + ".average_packet_vnet_latency")
        .flags(statistics::oneline);
    m_avg_packet_vnet_latency =
        m_packet_network_latency / m_packets_received;

    m_avg_packet_vqueue_latency
        .name(name() + ".average_packet_vqueue_latency")
        .flags(statistics::oneline);
    m_avg_packet_vqueue_latency =
        m_packet_queueing_latency / m_packets_received;

    m_avg_packet_network_latency
        .name(name() + ".average_packet_network_latency");
    m_avg_packet_network_latency =
        sum(m_packet_network_latency) / sum(m_packets_received);

    m_avg_packet_queueing_latency
        .name(name() + ".average_packet_queueing_latency");
    m_avg_packet_queueing_latency
        = sum(m_packet_queueing_latency) / sum(m_packets_received);

    m_avg_packet_latency
        .name(name() + ".average_packet_latency");
    m_avg_packet_latency
        = m_avg_packet_network_latency + m_avg_packet_queueing_latency;

    // Flits
    m_flits_received
        .init(m_virtual_networks)
        .name(name() + ".flits_received")
        .flags(statistics::pdf | statistics::total | statistics::nozero |
            statistics::oneline)
        ;

    m_flits_injected
        .init(m_virtual_networks)
        .name(name() + ".flits_injected")
        .flags(statistics::pdf | statistics::total | statistics::nozero |
            statistics::oneline)
        ;

    m_flit_network_latency
        .init(m_virtual_networks)
        .name(name() + ".flit_network_latency")
        .flags(statistics::oneline)
        ;

    m_flit_queueing_latency
        .init(m_virtual_networks)
        .name(name() + ".flit_queueing_latency")
        .flags(statistics::oneline)
        ;

    m_flit_lifetime
        .init(m_virtual_networks)
        .name(name() + ".flit_lifetime")
        .flags(statistics::oneline)
        ;

    m_flit_lifetime_median
        .name(name() + ".flit_lifetime_median")
        ;

    m_flit_lifetime_p75
        .name(name() + ".flit_lifetime_p75")
        ;

    m_flit_lifetime_max
        .name(name() + ".flit_lifetime_max")
        ;

    m_flit_network_latency_median
        .name(name() + ".flit_network_latency_median")
        ;

    m_flit_network_latency_p75
        .name(name() + ".flit_network_latency_p75")
        ;

    m_flit_network_latency_max
        .name(name() + ".flit_network_latency_max")
        ;

    for (int i = 0; i < m_virtual_networks; i++) {
        m_flits_received.subname(i, csprintf("vnet-%i", i));
        m_flits_injected.subname(i, csprintf("vnet-%i", i));
        m_flit_network_latency.subname(i, csprintf("vnet-%i", i));
        m_flit_queueing_latency.subname(i, csprintf("vnet-%i", i));
        m_flit_lifetime.subname(i, csprintf("vnet-%i", i));
    }

    m_avg_flit_vnet_latency
        .name(name() + ".average_flit_vnet_latency")
        .flags(statistics::oneline);
    m_avg_flit_vnet_latency = m_flit_network_latency / m_flits_received;

    m_avg_flit_vqueue_latency
        .name(name() + ".average_flit_vqueue_latency")
        .flags(statistics::oneline);
    m_avg_flit_vqueue_latency =
        m_flit_queueing_latency / m_flits_received;

    m_avg_flit_network_latency
        .name(name() + ".average_flit_network_latency");
    m_avg_flit_network_latency =
        sum(m_flit_network_latency) / sum(m_flits_received);

    m_avg_flit_queueing_latency
        .name(name() + ".average_flit_queueing_latency");
    m_avg_flit_queueing_latency =
        sum(m_flit_queueing_latency) / sum(m_flits_received);

    m_avg_flit_latency
        .name(name() + ".average_flit_latency");
    m_avg_flit_latency =
        m_avg_flit_network_latency + m_avg_flit_queueing_latency;


    // Hops
    m_avg_hops.name(name() + ".average_hops");
    m_avg_hops = m_total_hops / sum(m_flits_received);

    // Links
    m_total_ext_in_link_utilization
        .name(name() + ".ext_in_link_utilization");
    m_total_ext_out_link_utilization
        .name(name() + ".ext_out_link_utilization");
    m_total_int_link_utilization
        .name(name() + ".int_link_utilization");
    m_average_link_utilization
        .name(name() + ".avg_link_utilization");
    m_average_vc_load
        .init(m_virtual_networks * m_max_vcs_per_vnet)
        .name(name() + ".avg_vc_load")
        .flags(statistics::pdf | statistics::total | statistics::nozero |
            statistics::oneline)
        ;

    // trace_tap_bw verification: cycles in which one router output port
    // handed out 2+ flits (Local ports: 1 ordinary flit + up to tap copies),
    // the peak per port, mixed cycles (both classes in the same cycle: proof
    // that a tap copy no longer takes the ordinary flit's slot), the peak on
    // the Local ext link and at the dir NI in-port, and the invariant counter
    // (2+ ordinary flits in one port cycle -- must stay 0 at any
    // trace_tap_bw).
    m_tap_bw_outport_multi_grant_cycles
        .name(name() + ".trace_tap_bw_outport_multi_grant_cycles")
        .flags(statistics::nozero)
        .desc("cycles in which one router output port granted 2+ flits "
              "(1 ordinary flit + tap copies)");
    m_tap_bw_outport_max_grants
        .name(name() + ".trace_tap_bw_outport_max_grants")
        .flags(statistics::nozero)
        .desc("peak flits granted by one router output port in one cycle "
              "(ceiling is 1 + trace_tap_bw)");
    m_tap_bw_outport_nontap_multi_grant_cycles
        .name(name() + ".trace_tap_bw_outport_nontap_multi_grant_cycles")
        .flags(statistics::nozero)
        .desc("correctness invariant: cycles with 2+ ordinary (non-tap) grants "
              "on one port (must be 0 -- ordinary traffic keeps 1 flit/cycle "
              "per port)");
    m_tap_bw_outport_mixed_grant_cycles
        .name(name() + ".trace_tap_bw_outport_mixed_grant_cycles")
        .flags(statistics::nozero)
        .desc("cycles in which one port granted an ordinary flit AND a tap "
              "copy (separate slots: neither class can delay the other)");
    m_tap_bw_link_multi_flit_cycles
        .name(name() + ".trace_tap_bw_link_multi_flit_cycles")
        .flags(statistics::nozero)
        .desc("cycles in which one Local ext-out link moved 2+ flits");
    m_tap_bw_link_max_flits
        .name(name() + ".trace_tap_bw_link_max_flits")
        .flags(statistics::nozero)
        .desc("peak flits moved by one Local ext-out link in one cycle");
    m_tap_bw_ni_multi_admit_cycles
        .name(name() + ".trace_tap_bw_ni_multi_admit_cycles")
        .flags(statistics::nozero)
        .desc("cycles in which one NI in-port admitted 2+ flits (tap copies)");
    m_tap_bw_ni_max_admits
        .name(name() + ".trace_tap_bw_ni_max_admits")
        .flags(statistics::nozero)
        .desc("peak flits admitted by one NI in-port in one cycle");
    m_tap_bw_eject_waited_cycles
        .name(name() + ".trace_tap_bw_eject_waited_cycles")
        .flags(statistics::nozero)
        .desc("cycles in which ordinary traffic was still queued at a Local "
              "outport but no ordinary flit left it (own slot idle: blocked by "
              "out-VC/credit, not by tap copies)");
    m_tap_bw_tap_waited_cycles
        .name(name() + ".trace_tap_bw_tap_waited_cycles")
        .flags(statistics::nozero)
        .desc("cycles in which tap copies were still queued at a Local outport "
              "but none left it (own slot idle: blocked by out-VC/credit)");

    // trace_tap_copybuf: per-input-port copy FIFOs, read by the local out NI
    // at one flit per buffer per cycle in parallel with the ordinary port.
    m_tap_copy_buf_delivered
        .name(name() + ".trace_tap_copy_buf_delivered")
        .flags(statistics::nozero)
        .desc("tap copy flits read out of their input-port FIFO by the NI");
    m_tap_copy_buf_delivered_bytes
        .name(name() + ".trace_tap_copy_buf_delivered_bytes")
        .flags(statistics::nozero)
        .desc("bytes of the tap copies read out of the buffers");
    m_tap_copy_buf_dropped
        .name(name() + ".trace_tap_copy_buf_dropped")
        .flags(statistics::nozero)
        .desc("tap copies dropped because their input-port FIFO was full "
              "(a copy never back-pressures the primary stream)");
    m_tap_copy_buf_max_occupancy
        .name(name() + ".trace_tap_copy_buf_max_occupancy")
        .flags(statistics::nozero)
        .desc("peak occupancy of one input-port tap-copy FIFO (flits)");
    m_tap_copy_buf_lat_total
        .name(name() + ".trace_tap_copy_buf_lat_total")
        .flags(statistics::nozero)
        .desc("summed hook->NI-read latency of tap copies (ticks)");
    m_tap_copy_buf_lat_max
        .name(name() + ".trace_tap_copy_buf_lat_max")
        .flags(statistics::nozero)
        .desc("max hook->NI-read latency of a tap copy (ticks)");
    m_tap_copy_buf_lat_mean
        .name(name() + ".trace_tap_copy_buf_lat_mean")
        .desc("mean hook->NI-read latency of a tap copy (cycles)");
    m_tap_copy_buf_lat_mean = m_tap_copy_buf_lat_total /
        m_tap_copy_buf_delivered;

    // Traffic distribution
    for (int source = 0; source < m_routers.size(); ++source) {
        m_data_traffic_distribution.push_back(
            std::vector<statistics::Scalar *>());
        m_ctrl_traffic_distribution.push_back(
            std::vector<statistics::Scalar *>());

        for (int dest = 0; dest < m_routers.size(); ++dest) {
            statistics::Scalar *data_packets = new statistics::Scalar();
            statistics::Scalar *ctrl_packets = new statistics::Scalar();

            data_packets->name(name() + ".data_traffic_distribution." + "n" +
                    std::to_string(source) + "." + "n" + std::to_string(dest));
            m_data_traffic_distribution[source].push_back(data_packets);

            ctrl_packets->name(name() + ".ctrl_traffic_distribution." + "n" +
                    std::to_string(source) + "." + "n" + std::to_string(dest));
            m_ctrl_traffic_distribution[source].push_back(ctrl_packets);
        }
    }
}

void
GarnetNetwork::noteOutportGrants(int grants, int tap_grants)
{
    if (grants < 1)
        return;
    const int other_grants = grants - tap_grants;
    if (grants >= 2) {
        m_tap_bw_outport_multi_grant_cycles++;
        if (m_tap_bw_outport_max_grants.value() < (double)grants)
            m_tap_bw_outport_max_grants = grants;
        if (other_grants >= 2)
            m_tap_bw_outport_nontap_multi_grant_cycles++;
        if (tap_grants >= 1 && other_grants >= 1)
            m_tap_bw_outport_mixed_grant_cycles++;
    }
}

void
GarnetNetwork::noteLinkFlits(int flits)
{
    if (flits >= 2) {
        m_tap_bw_link_multi_flit_cycles++;
        if (m_tap_bw_link_max_flits.value() < (double)flits)
            m_tap_bw_link_max_flits = flits;
    }
}

void
GarnetNetwork::noteNiAdmits(int admits, int tap_admits)
{
    if (admits >= 2) {
        m_tap_bw_ni_multi_admit_cycles++;
        if (m_tap_bw_ni_max_admits.value() < (double)admits)
            m_tap_bw_ni_max_admits = admits;
    }
}

void
GarnetNetwork::notePortContention(bool eject_waited, bool tap_waited)
{
    // Each class owns its slot(s) on the port (1 ordinary + trace_tap_bw tap
    // copies), so a flit still queued after the arbitration was blocked by a
    // shared out-VC / credit, never by the other class.  These counters make
    // that distinction measurable.
    if (eject_waited)
        m_tap_bw_eject_waited_cycles++;
    if (tap_waited)
        m_tap_bw_tap_waited_cycles++;
}

void
GarnetNetwork::noteTapCopyQueued(int fifo_occupancy)
{
    if (m_tap_copy_buf_max_occupancy.value() < (double)fifo_occupancy)
        m_tap_copy_buf_max_occupancy = fifo_occupancy;
}

void
GarnetNetwork::noteTapCopyDropped()
{
    m_tap_copy_buf_dropped++;
}

void
GarnetNetwork::noteTapCopyRead(int bytes, Tick latency)
{
    m_tap_copy_buf_delivered++;
    m_tap_copy_buf_delivered_bytes += bytes;
    m_tap_copy_buf_lat_total += latency;
    if (m_tap_copy_buf_lat_max.value() < (double)latency)
        m_tap_copy_buf_lat_max = latency;
}


void
GarnetNetwork::collateStats()
{
    RubySystem *rs = params().ruby_system;
    double time_delta = double(curCycle() - rs->getStartCycle());

    for (int i = 0; i < m_networklinks.size(); i++) {
        link_type type = m_networklinks[i]->getType();
        int activity = m_networklinks[i]->getLinkUtilization();

        if (type == EXT_IN_)
            m_total_ext_in_link_utilization += activity;
        else if (type == EXT_OUT_)
            m_total_ext_out_link_utilization += activity;
        else if (type == INT_)
            m_total_int_link_utilization += activity;

        m_average_link_utilization +=
            (double(activity) / time_delta);

        std::vector<unsigned int> vc_load = m_networklinks[i]->getVcLoad();
        for (int j = 0; j < vc_load.size(); j++) {
            m_average_vc_load[j] += ((double)vc_load[j] / time_delta);
        }
    }

    // Ask the routers to collate their statistics
    for (int i = 0; i < m_routers.size(); i++) {
        m_routers[i]->collateStats();
    }

    // Ask the network interfaces to collate their statistics (src-NI
    // boundary-state counters)
    for (int i = 0; i < m_nis.size(); i++) {
        m_nis[i]->collateStats();
    }

    // Whole-lifetime distribution of the delivered flits (see
    // NetworkInterface::incrementStats): median / p75 / max, in ticks.
    std::vector<uint32_t>& s = m_flit_lifetime_samples;
    std::sort(s.begin(), s.end());
    if (!s.empty()) {
        m_flit_lifetime_median = quantile(s, 0.5);
        m_flit_lifetime_p75 = quantile(s, 0.75);
        m_flit_lifetime_max = s.back();
    }

    // NETWORK-part distribution (links + router pipelines): median /
    // p75 / max, in ticks.
    std::vector<uint32_t>& sn = m_flit_network_dist_samples;
    std::sort(sn.begin(), sn.end());
    if (!sn.empty()) {
        m_flit_network_latency_median = quantile(sn, 0.5);
        m_flit_network_latency_p75 = quantile(sn, 0.75);
        m_flit_network_latency_max = sn.back();
    }
}

void
GarnetNetwork::resetStats()
{
    m_flit_lifetime_samples.clear();
    m_flit_network_dist_samples.clear();
    for (int i = 0; i < m_routers.size(); i++) {
        m_routers[i]->resetStats();
    }
    for (int i = 0; i < m_networklinks.size(); i++) {
        m_networklinks[i]->resetStats();
    }
    for (int i = 0; i < m_creditlinks.size(); i++) {
        m_creditlinks[i]->resetStats();
    }
}

void
GarnetNetwork::print(std::ostream& out) const
{
    out << "[GarnetNetwork]";
}

void
GarnetNetwork::update_traffic_distribution(RouteInfo route, Message *msg)
{
    int src_node = route.src_router;
    int dest_node = route.dest_router;

    // Split by MESSAGE CLASS, not by vnet type: the class is what the NI
    // actually sizes (data categories carry the burst payload and grow to
    // ceil(DataLength / flit_size) flits, control categories stay one flit).
    // For AIGCIC_NOC burst runs this keeps the data class (PUTX + DATA)
    // uniformly burst-sized and the ctrl class (GETX + WB_ACK) uniformly
    // one flit, so the analyzer's two-size model stays exact.
    switch (msg->getMessageSize()) {
      case MessageSizeType_Data:
      case MessageSizeType_Response_Data:
      case MessageSizeType_ResponseLocal_Data:
      case MessageSizeType_ResponseL2hit_Data:
      case MessageSizeType_Writeback_Data:
        (*m_data_traffic_distribution[src_node][dest_node])++;
        break;
      default:
        (*m_ctrl_traffic_distribution[src_node][dest_node])++;
        break;
    }
}

bool
GarnetNetwork::functionalRead(Packet *pkt, WriteMask &mask)
{
    bool read = false;
    for (unsigned int i = 0; i < m_routers.size(); i++) {
        if (m_routers[i]->functionalRead(pkt, mask))
            read = true;
    }

    for (unsigned int i = 0; i < m_nis.size(); ++i) {
        if (m_nis[i]->functionalRead(pkt, mask))
            read = true;
    }

    for (unsigned int i = 0; i < m_networklinks.size(); ++i) {
        if (m_networklinks[i]->functionalRead(pkt, mask))
            read = true;
    }

    for (unsigned int i = 0; i < m_networkbridges.size(); ++i) {
        if (m_networkbridges[i]->functionalRead(pkt, mask))
            read = true;
    }

    return read;
}

uint32_t
GarnetNetwork::functionalWrite(Packet *pkt)
{
    uint32_t num_functional_writes = 0;

    for (unsigned int i = 0; i < m_routers.size(); i++) {
        num_functional_writes += m_routers[i]->functionalWrite(pkt);
    }

    for (unsigned int i = 0; i < m_nis.size(); ++i) {
        num_functional_writes += m_nis[i]->functionalWrite(pkt);
    }

    for (unsigned int i = 0; i < m_networklinks.size(); ++i) {
        num_functional_writes += m_networklinks[i]->functionalWrite(pkt);
    }

    return num_functional_writes;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
