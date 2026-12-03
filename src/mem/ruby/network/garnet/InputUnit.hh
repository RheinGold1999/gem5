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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__

#include <iostream>
#include <map>
#include <vector>

#include "mem/ruby/common/Consumer.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/CreditLink.hh"
#include "mem/ruby/network/garnet/NetworkLink.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/network/garnet/VirtualChannel.hh"
#include "mem/ruby/network/garnet/flitBuffer.hh"
#include "mem/ruby/network/garnet/router_in_network/McastRoute.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

class InputUnit : public Consumer
{
  public:
    InputUnit(int id, PortDirection direction, Router *router);
    ~InputUnit() = default;

    void wakeup();
    void print(std::ostream& out) const {};

    inline PortDirection get_direction() { return m_direction; }

    inline void
    set_vc_idle(int vc, Tick curTime)
    {
        virtualChannels[vc].set_idle(curTime);
    }

    inline void
    set_vc_active(int vc, Tick curTime)
    {
        virtualChannels[vc].set_active(curTime);
    }

    inline void
    grant_outport(int vc, int outport)
    {
        virtualChannels[vc].set_outport(outport);
    }

    inline void
    grant_outvc(int vc, int outvc)
    {
        virtualChannels[vc].set_outvc(outvc);
    }

    inline int
    get_outport(int invc)
    {
        return virtualChannels[invc].get_outport();
    }

    inline int
    get_outvc(int invc)
    {
        return virtualChannels[invc].get_outvc();
    }

    inline Tick
    get_enqueue_time(int invc)
    {
        return virtualChannels[invc].get_enqueue_time();
    }

    void increment_credit(int in_vc, bool free_signal, Tick curTime);

    inline flit*
    peekTopFlit(int vc)
    {
        return virtualChannels[vc].peekTopFlit();
    }

    inline flit*
    getTopFlit(int vc)
    {
        return virtualChannels[vc].getTopFlit();
    }

    inline bool
    need_stage(int vc, flit_stage stage, Tick time)
    {
        return virtualChannels[vc].need_stage(stage, time);
    }

    inline bool
    isReady(int invc, Tick curTime)
    {
        return virtualChannels[invc].isReady(curTime);
    }

    flitBuffer* getCreditQueue() { return &creditQueue; }

    inline void
    set_in_link(NetworkLink *link)
    {
        m_in_link = link;
    }

    inline int get_inlink_id() { return m_in_link->get_id(); }

    inline void
    set_credit_link(CreditLink *credit_link)
    {
        m_credit_link = credit_link;
    }

    double get_buf_read_activity(unsigned int vnet) const
    { return m_num_buffer_reads[vnet]; }
    double get_buf_write_activity(unsigned int vnet) const
    { return m_num_buffer_writes[vnet]; }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    uint32_t functionalWrite(Packet *pkt);

    void resetStats();

    // ---- trace replay (see TraceReplay.hh) ----

    // Per-VC trace state: the identity this VC's stream departs with (-1 =
    // non-trace) and its departure destination.  There is NO per-VC fan-out
    // list: fork (multicast replication) exists only in the in-router
    // multicast engine (router_in_network/MulticastUnit), never in this unit
    // or in the switch allocator.
    struct TraceVc
    {
        int rec = -1;      // the identity this VC's stream departs with
        int dest = -1;     // the departure destination router
        int flits = 0;     // flits of this stream seen at this input unit
    };

    TraceVc &traceVc(int vc) { return m_trace_vc[vc]; }

    // (Re)initialise a VC's trace state.
    void resetTraceVc(int vc, int rec, int dest, int flits)
    {
        TraceVc &t = m_trace_vc[vc];
        t.rec = rec;
        t.dest = dest;
        t.flits = flits;
    }

    // ---- VC slot-sharing (vss): per-VC in-flight message contexts -----
    // Under vc_slot_sharing_packet_{interleave,continuous} a later
    // message's head can arrive (and even be granted) while this
    // message's body flits are still buffered on the same input VC --
    // interleave: the shared output VC upstream interleaves whole
    // messages BETWEEN the body flits; continuous: the next head
    // follows right behind the tail, while the body flits are still
    // draining.  Either way the single VC-level outport / outvc /
    // trace cache is overwritten.  Each in-flight message therefore
    // keeps its own context, keyed by the flit's packet id: the head
    // creates it at arrival (outport from route computation / trace
    // hook, trace identity), the head's SA grant stamps the chosen
    // outvc, body / tail flits consult their own context at arrival
    // and at grant, and the tail's grant erases it.  A VC holds at
    // most buffers_per_data_vc flits, so the live context count per
    // VC is bounded by that.
    struct VssCtx
    {
        int outport = -1;   // this message's output port at this router
        int outvc = -1;     // out-VC chosen at this message's head grant
        int rec = -1;       // trace identity this stream departs with
        int dest = -1;      // departure destination router (trace)
        int flits = 0;      // flits of this message seen at this unit
    };

    // Out-VC of the message that owns the top flit of VC `vc` (-1 while
    // its head has not been granted yet).  Panics on a missing context:
    // every flit's head must have arrived on this VC first (wire order).
    int vssOutvc(int vc, int pkt);
    // Record the head-grant out-VC choice into the message's context.
    void vssStampOutvc(int vc, int pkt, int outvc);
    // Drop the context at the tail's grant (message leaves this router).
    void vssErase(int vc, int pkt);

    // ---- router_in_network: in-router multicast admission -----------------
    // A head flit whose plan fan-out has copies is admitted into the shared
    // fork buffer BEFORE it is consumed: a rejected admission leaves it in
    // the input link (no pop, no upstream credit).  The trace hook has side
    // effects (arrival stats, tap delivery) so its result is cached per VC
    // and reused while the admission is retried in later cycles.
    struct McPlan
    {
        bool valid = false;
        int trace_id = -1;
        TraceReplay::HookResult hr;
        MulticastRoutePtr route;   // built once from hr (fan-out legs)
    };
    std::vector<McPlan> m_mc_plan;
    std::vector<int> m_mc_packet;  // per VC: admitted fork-buffer packet, -1
    std::vector<int> m_mc_flits;   // flits of that packet seen so far
    std::vector<int> m_mc_tid;     // arriving trace record of that packet

    // ---- router_in_network: trace-replay reduction producer -------------
    // A merge-member burst arriving at its merge-owner router is consumed as
    // contributor payload of that router's reduction tree instead of
    // entering the ordinary input-VC path.  The side-effect-free
    // reductionHint() runs once at the head and is cached per VC; every flit
    // is stamped with the operation metadata and handed to the unit.  The
    // result flits of the operation are NOT contributors (they keep flowing
    // like ordinary trace streams).
    struct RedPlan
    {
        bool valid = false;
        int trace_id = -1;
        TraceReplay::ReductionHint hint;
        uint32_t flit_index = 0;   // next payload flit index to contribute
    };
    std::vector<RedPlan> m_red_plan;

    // Store reduction payload / admitted-multicast flits into their buffers
    // without entering the ordinary input-VC path.  Returns true when the
    // flit was fully handled here (wakeup must not consume it again).
    bool inNetPreConsume();

  private:
    Router *m_router;
    int m_id;
    PortDirection m_direction;
    int m_vc_per_vnet;
    NetworkLink *m_in_link;
    CreditLink *m_credit_link;
    flitBuffer creditQueue;

    // Input Virtual channels
    std::vector<VirtualChannel> virtualChannels;

    // Per-VC trace-replay state (rec >= 0 marks a trace stream)
    std::vector<TraceVc> m_trace_vc;

    // VC slot-sharing: per-VC in-flight message contexts (see VssCtx)
    std::vector<std::map<int, VssCtx>> m_vss_ctx;

    // Statistical variables
    std::vector<double> m_num_buffer_writes;
    std::vector<double> m_num_buffer_reads;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__
