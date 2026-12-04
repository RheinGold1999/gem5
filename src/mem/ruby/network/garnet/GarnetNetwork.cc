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
    // Trace fan-out is realized in exactly one place: the in-router
    // multicast engine (--enable-multicast).  The legacy TraceVc copy-leg
    // replication (serial/parallel) and the per-flit tap shapes are gone from
    // this branch, so a plan with a fan-out REQUIRES the engine -- TraceReplay
    // fatals at plan load if it is off.  The only remaining tap shapes are
    // copybuf (a private FIFO read by the local out NI, no out-VC) and branch
    // (an extra LOCAL branch of the engine).
    m_trace_tap_real = p.trace_tap_real;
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
    fatal_if(p.trace_tap_copybuf_depth == 0,
             "trace_tap_copybuf_depth must be >= 1 flit");
    fatal_if(p.trace_fanout_reinject && p.enable_multicast,
             "trace_fanout_reinject and enable_multicast are two different "
             "fan-out realizations: the engine replicates in-router, the "
             "reinject path ejects and the owning tester re-injects each "
             "non-straight leg");
    fatal_if(p.trace_ack_domain != "unicast" && p.trace_ack_domain != "all",
             "trace_ack_domain must be 'unicast' or 'all' (got '%s')",
             p.trace_ack_domain.c_str());
    if (!p.trace_plan_file.empty()) {
        m_trace_replay = std::make_unique<TraceReplay>();
        m_trace_replay->setReplicationInRouter(p.enable_multicast);
        m_trace_replay->setFanoutReinject(p.trace_fanout_reinject);
        m_trace_replay->setTapReal(m_trace_tap_real);
        m_trace_replay->setReductionInRouter(p.enable_reduction);
        m_trace_replay->setAckAllKinds(p.trace_ack_domain == "all");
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

    // AIGCIC_NOC: the optional data-header flit (data-class messages sized
    // ceil(payload/flit)+1 by NetworkInterface::flitisizeMessage) is
    // incompatible with serialize/deserialize bridges: their width
    // conversion rebuilds each flit from the payload bytes (flit::msgSize)
    // and would drop the extra header flit at the seam.
    fatal_if(!m_networkbridges.empty() && getDataHeaderFlit(),
             "%s: data_header_flit is not supported together with "
             "serializing/deserializing network bridges", name());

    // AIGCIC_NOC: flit-datagram mode retypes every flit as a single-flit
    // packet; a bridge's width conversion re-frames the stream from the
    // payload bytes and cannot preserve that semantics.
    fatal_if(!m_networkbridges.empty() && getFlitDatagram(),
             "%s: flit_datagram is not supported together with "
             "serializing/deserializing network bridges", name());

    // AIGCIC_NOC: VC slot-sharing lets several messages share one VC
    // buffer; a bridge's width conversion re-frames per-message streams
    // off the payload bytes and assumes the stock one-message-per-VC VC
    // framing in between.
    fatal_if(!m_networkbridges.empty() &&
             (getVcSlotSharingPacketInterleave() ||
              getVcSlotSharingPacketContinuous()),
             "%s: vc_slot_sharing_packet_interleave / "
             "vc_slot_sharing_packet_continuous are not supported together with "
             "serializing/deserializing network bridges", name());

    // AIGCIC_NOC flit-datagram: the mode is defined on a single shared
    // (credit-gated) out-VC per vnet — the per-flit out-VC allocation
    // machinery is bypassed entirely, so more than one VC per vnet has
    // no meaning here.
    fatal_if(getFlitDatagram() && m_max_vcs_per_vnet != 1,
             "%s: flit_datagram requires vcs_per_vnet == 1 (got %u)",
             name(), m_max_vcs_per_vnet);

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

    m_flit_dest_queueing_latency
        .init(m_virtual_networks)
        .name(name() + ".flit_dest_queueing_latency")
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
        m_flit_dest_queueing_latency.subname(i, csprintf("vnet-%i", i));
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

    m_avg_flit_dest_queueing_latency
        .name(name() + ".average_flit_dest_queueing_latency");
    m_avg_flit_dest_queueing_latency =
        sum(m_flit_dest_queueing_latency) / sum(m_flits_received);

    m_avg_flit_latency
        .name(name() + ".average_flit_latency");
    // Latency START = the flit entering the source-NI out-VC (flitisize
    // time), NOT the message's arrival at the source NI (2025-12-02
    // semantics change): the inNode/door wait (src queueing) is excluded.
    // The network part already includes the credit wait inside the
    // out-VC queue; the dest queueing part covers the destination-NI out
    // queue.  The full src+dest queueing stays visible in
    // average_flit_queueing_latency, and the whole lifetime (from message
    // enqueue) in flit_lifetime_{median,p75,max}.
    m_avg_flit_latency =
        m_avg_flit_network_latency + m_avg_flit_dest_queueing_latency;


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
