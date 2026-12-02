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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_GARNETNETWORK_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_GARNETNETWORK_HH__

#include <algorithm>
#include <iostream>
#include <memory>
#include <vector>

#include "mem/ruby/network/Network.hh"
#include "mem/ruby/network/fault_model/FaultModel.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/TraceReplay.hh"
#include "params/GarnetNetwork.hh"

namespace gem5
{

namespace ruby
{

class FaultModel;
class NetDest;
class Message;

namespace garnet
{

class NetworkInterface;
class Router;
class NetworkLink;
class NetworkBridge;
class CreditLink;
class TraceScheduler;

class GarnetNetwork : public Network
{
  public:
    typedef GarnetNetworkParams Params;
    GarnetNetwork(const Params &p);
    ~GarnetNetwork() = default;

    void init();

    const char *garnetVersion = "3.0";

    // Configuration (set externally)

    // for 2D topology
    int getNumRows() const { return m_num_rows; }
    int getNumCols() { return m_num_cols; }

    // for network
    uint32_t getNiFlitSize() const { return m_ni_flit_size; }
    uint32_t getBuffersPerDataVC() { return m_buffers_per_data_vc; }
    uint32_t getBuffersPerCtrlVC() { return m_buffers_per_ctrl_vc; }
    int getRoutingAlgorithm() const { return m_routing_algorithm; }

    SwitchArbiterPolicy getSwitchArbiter() const { return m_switch_arbiter; }

    bool isFaultModelEnabled() const { return m_enable_fault_model; }
    FaultModel* fault_model;


    // Internal configuration
    bool isVNetOrdered(int vnet) const { return m_ordered[vnet]; }
    VNET_type
    get_vnet_type(int vnet)
    {
        return m_vnet_type[vnet];
    }
    int getNumRouters();
    int get_router_id(int ni, int vnet);


    // Methods used by Topology to setup the network
    void makeExtOutLink(SwitchID src, NodeID dest, BasicLink* link,
                     std::vector<NetDest>& routing_table_entry);
    void makeExtInLink(NodeID src, SwitchID dest, BasicLink* link,
                    std::vector<NetDest>& routing_table_entry);
    void makeInternalLink(SwitchID src, SwitchID dest, BasicLink* link,
                          std::vector<NetDest>& routing_table_entry,
                          PortDirection src_outport_dirn,
                          PortDirection dest_inport_dirn);

    bool functionalRead(Packet *pkt, WriteMask &mask);
    //! Function for performing a functional write. The return value
    //! indicates the number of messages that were written.
    uint32_t functionalWrite(Packet *pkt);

    // Stats
    void collateStats();
    void regStats();
    void resetStats();
    void print(std::ostream& out) const;

    // increment counters
    void increment_injected_packets(int vnet) { m_packets_injected[vnet]++; }
    void increment_received_packets(int vnet) { m_packets_received[vnet]++; }

    void
    increment_packet_network_latency(Tick latency, int vnet)
    {
        m_packet_network_latency[vnet] += latency;
    }

    void
    increment_packet_queueing_latency(Tick latency, int vnet)
    {
        m_packet_queueing_latency[vnet] += latency;
    }

    void increment_injected_flits(int vnet) { m_flits_injected[vnet]++; }
    void increment_received_flits(int vnet) { m_flits_received[vnet]++; }

    void
    increment_flit_network_latency(Tick latency, int vnet)
    {
        m_flit_network_latency[vnet] += latency;
    }

    void
    increment_flit_queueing_latency(Tick latency, int vnet)
    {
        m_flit_queueing_latency[vnet] += latency;
    }

    void
    increment_flit_dest_queueing(Tick latency, int vnet)
    {
        m_flit_dest_queueing_latency[vnet] += latency;
    }

    // Record the whole lifetime (in ticks) of one flit delivered to its
    // destination controller: source-NI message enqueue -> dest-NI dequeue
    // + drain of the dest-NI out queue (= src queueing + network + dest
    // queueing). Samples are kept (uint32, clamped at 2^32-1 ticks) so the
    // median / p75 / max can be computed in collateStats(); 4 B/sample
    // bounds the memory footprint.
    void
    increment_flit_lifetime(Tick latency, int vnet)
    {
        m_flit_lifetime[vnet] += latency;
        m_flit_lifetime_samples.push_back(
            latency > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : (uint32_t)latency);
    }

    // Record the NETWORK part (links + router pipelines, incl. the source
    // NI VC wait for credits) of one delivered flit, in ticks, for the
    // network-part median / p75 / max quantile stats.
    void
    increment_flit_network_dist(Tick latency, int vnet)
    {
        m_flit_network_dist_samples.push_back(
            latency > 0xFFFFFFFFULL ? 0xFFFFFFFFULL : (uint32_t)latency);
    }

    void
    increment_total_hops(int hops)
    {
        m_total_hops += hops;
    }

    void update_traffic_distribution(RouteInfo route,
                                     ::gem5::ruby::Message *msg);
    int getNextPacketID() { return m_next_packet_id++; }

    // ---- trace replay (see TraceReplay.hh) ----
    // Created when the trace_plan_file param is set; null otherwise. The
    // TraceScheduler wires itself in during its own init() (no param back
    // reference: a scheduler<->network param cycle breaks instantiate).
    TraceReplay *traceReplay() const { return m_trace_replay.get(); }

    // Router by id (trace replay: the scheduler releases a gated merge at
    // its merge-owner router).
    Router *getRouter(int router_id) const { return m_routers[router_id]; }

    // Real tap delivery (trace replay): tap copies are ejected through the
    // Local output port into the NI/dir instead of being counted virtually.
    bool traceTapReal() const { return m_trace_tap_real; }

    // ---- trace_tap_copybuf (per-input-port tap-copy FIFOs) --------------
    // A local tap copy is cloned into the input port's own FIFO at hook time
    // and read out by the local out NI at ONE flit per buffer per cycle, in
    // parallel with the ordinary 1 flit/cycle Local port.  Copies therefore
    // never take a copy leg, an out-VC, an SA grant or a credit: the primary
    // stream behaves exactly as with taps off.
    bool traceTapCopyBuf() const { return m_trace_tap_copybuf; }
    // A tap copy rides the multicast engine as an extra LOCAL branch (a real
    // multi-flit packet through the Local output port), see
    // MulticastUnit/MulticastParams::tap_abandon_cycles.
    bool traceTapBranch() const { return m_trace_tap_branch; }
    int traceTapCopyBufDepth() const
    {
        return (int)m_trace_tap_copybuf_depth;
    }
    void noteTapCopyQueued(int fifo_occupancy);
    void noteTapCopyDropped();
    void noteTapCopyRead(int bytes, Tick latency);

  protected:
    std::unique_ptr<TraceReplay> m_trace_replay;
    std::string m_trace_plan_file;
    bool m_trace_tap_real = false;
    bool m_trace_tap_copybuf = false;
    uint32_t m_trace_tap_copybuf_depth = 16;
    bool m_trace_tap_branch = false;
    bool m_trace_fanout_reinject = false;

    // Configuration
    int m_num_rows;
    int m_num_cols;
    uint32_t m_ni_flit_size;
    uint32_t m_max_vcs_per_vnet;
    uint32_t m_buffers_per_ctrl_vc;
    uint32_t m_buffers_per_data_vc;
    int m_routing_algorithm;
    bool m_enable_fault_model;
    SwitchArbiterPolicy m_switch_arbiter;

    // Statistical variables
    statistics::Vector m_packets_received;
    statistics::Vector m_packets_injected;
    statistics::Vector m_packet_network_latency;
    statistics::Vector m_packet_queueing_latency;

    statistics::Formula m_avg_packet_vnet_latency;
    statistics::Formula m_avg_packet_vqueue_latency;
    statistics::Formula m_avg_packet_network_latency;
    statistics::Formula m_avg_packet_queueing_latency;
    statistics::Formula m_avg_packet_latency;

    statistics::Vector m_flits_received;
    statistics::Vector m_flits_injected;
    statistics::Vector m_flit_network_latency;
    statistics::Vector m_flit_queueing_latency;
    statistics::Vector m_flit_dest_queueing_latency;

    // Whole-lifetime distribution of delivered flits (per-vnet sum in
    // ticks + sample set for the quantile stats below).
    statistics::Vector m_flit_lifetime;
    std::vector<uint32_t> m_flit_lifetime_samples;
    statistics::Scalar m_flit_lifetime_median;
    statistics::Scalar m_flit_lifetime_p75;
    statistics::Scalar m_flit_lifetime_max;

    // NETWORK-part distribution (links + router pipelines) of delivered
    // flits, for the network-part quantile stats.
    std::vector<uint32_t> m_flit_network_dist_samples;
    statistics::Scalar m_flit_network_latency_median;
    statistics::Scalar m_flit_network_latency_p75;
    statistics::Scalar m_flit_network_latency_max;

    statistics::Formula m_avg_flit_vnet_latency;
    statistics::Formula m_avg_flit_vqueue_latency;
    statistics::Formula m_avg_flit_network_latency;
    statistics::Formula m_avg_flit_queueing_latency;
    statistics::Formula m_avg_flit_dest_queueing_latency;
    statistics::Formula m_avg_flit_latency;

    statistics::Scalar m_total_ext_in_link_utilization;
    statistics::Scalar m_total_ext_out_link_utilization;
    statistics::Scalar m_total_int_link_utilization;
    statistics::Scalar m_average_link_utilization;
    statistics::Vector m_average_vc_load;

    statistics::Scalar  m_total_hops;
    statistics::Formula m_avg_hops;

    // trace_tap_copybuf verification: what the per-input-port copy FIFOs
    // received, what the NI read out of them (one flit per buffer per cycle),
    // and how long a copy waited in its buffer before that read.
    statistics::Scalar m_tap_copy_buf_delivered;
    statistics::Scalar m_tap_copy_buf_delivered_bytes;
    statistics::Scalar m_tap_copy_buf_dropped;
    statistics::Scalar m_tap_copy_buf_max_occupancy;
    statistics::Scalar m_tap_copy_buf_lat_total;
    statistics::Scalar m_tap_copy_buf_lat_max;
    statistics::Formula m_tap_copy_buf_lat_mean;

    std::vector<std::vector<statistics::Scalar *>> m_data_traffic_distribution;
    std::vector<std::vector<statistics::Scalar *>> m_ctrl_traffic_distribution;

  private:
    GarnetNetwork(const GarnetNetwork& obj);
    GarnetNetwork& operator=(const GarnetNetwork& obj);

    std::vector<VNET_type > m_vnet_type;
    std::vector<Router *> m_routers;   // All Routers in Network
    std::vector<NetworkLink *> m_networklinks; // All flit links in the network
    std::vector<NetworkBridge *> m_networkbridges; // All network bridges
    std::vector<CreditLink *> m_creditlinks; // All credit links in the network
    std::vector<NetworkInterface *> m_nis;   // All NI's in Network
    int m_next_packet_id; // static vairable for packet id allocation
};

inline std::ostream&
operator<<(std::ostream& out, const GarnetNetwork& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif //__MEM_RUBY_NETWORK_GARNET_0_GARNETNETWORK_HH__
