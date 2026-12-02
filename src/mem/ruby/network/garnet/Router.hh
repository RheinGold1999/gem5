/*
 * Copyright (c) 2020 Inria
 * Copyright (c) 2016 Georgia Institute of Technology
 * Copyright (c) 2008 Princeton University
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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_ROUTER_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_ROUTER_HH__

#include <deque>
#include <iostream>
#include <memory>
#include <vector>

#include "mem/ruby/common/Consumer.hh"
#include "mem/ruby/common/NetDest.hh"
#include "mem/ruby/network/BasicRouter.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/TraceReplay.hh"
#include "mem/ruby/network/garnet/CrossbarSwitch.hh"
#include "mem/ruby/network/garnet/GarnetNetwork.hh"
#include "mem/ruby/network/garnet/RoutingUnit.hh"
#include "mem/ruby/network/garnet/SwitchAllocator.hh"
#include "mem/ruby/network/garnet/flit.hh"
#include "mem/ruby/network/garnet/router_in_network/MulticastUnit.hh"
#include "mem/ruby/network/garnet/router_in_network/ReductionUnit.hh"
#include "params/GarnetRouter.hh"

namespace gem5
{

namespace ruby
{

class FaultModel;

namespace garnet
{

class NetworkLink;
class CreditLink;
class InputUnit;
class OutputUnit;

class Router : public BasicRouter, public Consumer
{
  public:
    typedef GarnetRouterParams Params;
    Router(const Params &p);

    ~Router() = default;

    void wakeup();
    void print(std::ostream& out) const {};

    void init();
    void addInPort(PortDirection inport_dirn, NetworkLink *link,
                   CreditLink *credit_link);
    void addOutPort(PortDirection outport_dirn, NetworkLink *link,
                    std::vector<NetDest>& routing_table_entry,
                    int link_weight, CreditLink *credit_link,
                    uint32_t consumerVcs);

    Cycles get_pipe_stages(){ return m_latency; }
    uint32_t get_num_vcs()       { return m_num_vcs; }
    uint32_t get_num_vnets()     { return m_virtual_networks; }
    uint32_t get_vc_per_vnet()   { return m_vc_per_vnet; }
    int get_num_inports()   { return m_input_unit.size(); }
    int get_num_outports()  { return m_output_unit.size(); }
    int get_id()            { return m_id; }

    void init_net_ptr(GarnetNetwork* net_ptr)
    {
        m_network_ptr = net_ptr;
    }

    GarnetNetwork* get_net_ptr()                    { return m_network_ptr; }

    InputUnit*
    getInputUnit(unsigned port)
    {
        assert(port < m_input_unit.size());
        return m_input_unit[port].get();
    }

    OutputUnit*
    getOutputUnit(unsigned port)
    {
        assert(port < m_output_unit.size());
        return m_output_unit[port].get();
    }

    int getBitWidth() { return m_bit_width; }

    // ---- trace replay helpers (see TraceReplay.hh) ----
    bool traceEnabled() const;
    TraceReplay::HookResult traceHook(int inport, int vc, int trace_id,
                                      flit *t_flit);
    void traceArrival(int inport, int vc, int trace_id);
    int traceExpectedFlits(int trace_id) const;
    // Merge-member eligibility (see TraceReplay::ReductionHint).  Pure query,
    // no trace state change.
    TraceReplay::ReductionHint traceReductionHint(int router_id,
                                                  int trace_id) const;
    // The combined payload of a trace merge is on the wire (first result
    // flit): logs the RELAY act=REDUCE realization event.
    void traceReductionEmitted(uint64_t reduction_id);
    // Output port index for one hop toward an adjacent router (the plan's
    // continuations are single hops, so the axis move names the direction).
    // vnet >= 0 (3ch fabrics: several parallel ports share a direction,
    // one per channel) selects the port that actually serves that vnet;
    // vnet < 0 keeps the legacy first-match behavior.
    int traceOutportForNext(int next_router, int vnet = -1) const;

    PortDirection getOutportDirection(int outport);
    PortDirection getInportDirection(int inport);

    int route_compute(RouteInfo route, int inport, PortDirection direction);
    void grant_switch(int inport, flit *t_flit);
    // In-network (multicast branch / reduction result) flit: the units do
    // their own out-VC allocation and credit decrement, so the flit is
    // already stamped (outport/vc/route/ST_) when it is handed to the
    // crossbar's per-output internal slot.
    void grant_internal_switch(InNetKind kind, flit *t_flit);
    // Output port index toward a NetDest destination, using the routing table
    // (needed for multicast branches whose plan leg does not name a port).
    int netDestOutport(int vnet, const NetDest& dest);

    MulticastUnit* getMulticastUnit() { return m_multicast_unit.get(); }
    ReductionUnit* getReductionUnit() { return m_reduction_unit.get(); }
    // Record the residence latency (in cycles) of one flit inside this
    // router: from the cycle its flit was consumed off an input link
    // (enter, InputUnit::wakeup) to the cycle it traversed the crossbar
    // (leave, CrossbarSwitch::wakeup). +1 so a flit that enters and leaves
    // within the same wakeup (1-cycle router) counts as the 1 cycle it
    // actually occupies the router.
    // Samples are kept so that median / 75th percentile can be computed in
    // collateStats(). Stored as uint16 (clamped at 65535 cycles): a flit
    // residing >64k cycles in ONE router is pathological anyway, and 2
    // bytes/sample keeps the memory footprint sane for long, high-injection
    // runs (e.g. 8M hop events -> ~16 MB across all routers).
    void add_flit_router_latency(uint64_t cycles)
    {
        m_flit_lat_count++;
        if (cycles > m_flit_lat_max) m_flit_lat_max = cycles;
        m_flit_lat_samples.push_back(
            cycles > 65535 ? 65535 : (uint16_t)cycles);
    }
    void schedule_wakeup(Cycles time);

    // ---- trace_tap_copybuf: per-input-port tap-copy FIFOs -----------------
    // A local tap copy is cloned into the FIFO of the input port that carried
    // the tapped stream (Router::pushTapCopy, called from the trace hook).
    // Each cycle the local out NI reads ONE flit out of EVERY non-empty FIFO
    // (Router::drainTapCopy), in parallel with the ordinary 1 flit/cycle Local
    // port; copies take no copy leg, out-VC, SA grant or credit, so the
    // primary stream is never held by a pending copy.
    bool pushTapCopy(int inport, flit *t_flit);
    void drainTapCopy();

    std::string getPortDirectionName(PortDirection direction);
    void printFaultVector(std::ostream& out);
    void printAggregateFaultProbability(std::ostream& out);

    void regStats();
    void collateStats();
    void resetStats();

    // For Fault Model:
    bool get_fault_vector(int temperature, float fault_vector[]) {
        return m_network_ptr->fault_model->fault_vector(m_id, temperature,
                                                        fault_vector);
    }
    bool get_aggregate_fault_probability(int temperature,
                                         float *aggregate_fault_prob) {
        return m_network_ptr->fault_model->fault_prob(m_id, temperature,
                                                      aggregate_fault_prob);
    }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    uint32_t functionalWrite(Packet *);

  private:
    Cycles m_latency;
    uint32_t m_virtual_networks, m_vc_per_vnet, m_num_vcs;
    uint32_t m_bit_width;
    GarnetNetwork *m_network_ptr;

    RoutingUnit routingUnit;
    SwitchAllocator switchAllocator;
    CrossbarSwitch crossbarSwitch;

    std::vector<std::shared_ptr<InputUnit>> m_input_unit;
    std::vector<std::shared_ptr<OutputUnit>> m_output_unit;

    // Per output port: which vnets the port's link carries (from the
    // per-vnet routing table entries; empty entry = not served).  Needed
    // by traceOutportForNext on multi-channel fabrics where several
    // parallel ports share one direction name.
    std::vector<std::vector<bool>> m_outport_vnet_mask;

    // trace_tap_copybuf: one copy FIFO per input port (flits cloned at hook
    // time, read out by the local out NI one per buffer per cycle).
    std::vector<std::deque<flit *>> m_tap_copy_fifos;

    // router_in_network: shared fork buffer (multicast) and reduction tree
    // engine.  Both are always constructed but inert unless the matching
    // param is enabled, so the disabled path is the stock router exactly.
    std::unique_ptr<MulticastUnit> m_multicast_unit;
    std::unique_ptr<ReductionUnit> m_reduction_unit;

    // Statistical variables required for power computations
    statistics::Scalar m_buffer_reads;
    statistics::Scalar m_buffer_writes;

    statistics::Scalar m_sw_input_arbiter_activity;
    statistics::Scalar m_sw_output_arbiter_activity;
    statistics::Scalar m_crossbar_activity;

    // router_in_network unified output arbitration: internal (multicast
    // branch / reduction result) requests and their grants, per class.
    statistics::Scalar m_out_arb_internal_requests;
    statistics::Scalar m_out_arb_multicast_grants;
    statistics::Scalar m_out_arb_reduction_grants;
    statistics::Scalar m_out_arb_internal_stall_cycles;

    // Per-flit router residence latency (enter -> leave), exposed as
    // routers<i>.flit_router_latency_{count,max,median,p75} in
    // stats.txt. Median and p75 are computed from the sorted samples in
    // collateStats() (linear interpolation between adjacent order stats).
    uint64_t m_flit_lat_count, m_flit_lat_max;
    std::vector<uint16_t> m_flit_lat_samples;
    statistics::Scalar m_flit_router_latency_count;
    statistics::Scalar m_flit_router_latency_max;
    statistics::Scalar m_flit_router_latency_median;
    statistics::Scalar m_flit_router_latency_p75;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_ROUTER_HH__
