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
    // non-trace) and its departure destination.
    struct TraceVc
    {
        int rec = -1;      // the identity this VC's stream departs with
        int cls = -1;      // required dateline VC class (-1 unconstrained)
        int dest = -1;     // the departure destination router
        int flits = 0;     // flits of this stream seen at this input unit

        // ---- in-router multicast replication ----
        // Additional fan-out copies of this stream (trace_mcast_replication
        // = serial|parallel).  The PRIMARY copy keeps riding rec/dest (the
        // fields above); these are sent *before* the primary, so the primary
        // is always the send that pops the flit.  copy_pos advances as each
        // copy is granted; empty => the VC behaves exactly as before.
        struct Copy
        {
            int rec = -1;        // global tid of the copy's record
            int outport = -1;    // output port toward it at this router
            int outvc = -1;      // allocated output VC (once the head won SA)
            int dest = -1;       // its next router (one hop from here)
            NetDest net_dest;    // routing-table destination for that hop
            int cls = -1;        // XY class (row=0 / col=1; -1 = unconstrained)
            // true = LOCAL tap copy (next == this router: the copy is
            // ejected into this router's dir NI through the Local output
            // port).  Only LOCAL copies are affected by trace_tap_perflit
            // (per-flit HEAD_TAIL packets => the Local out-VC is released
            // per flit instead of at the copy's TAIL).
            bool local = false;
        };
        std::vector<Copy> copies;
        std::size_t copy_pos = 0;   // number of copies already sent
        bool primary_sent = false;  // the primary leg was sent for this flit

        bool replicating() const { return !copies.empty(); }
        // sends still required for the flit at the VC head
        std::size_t pendingSends() const
        { return (copies.size() - copy_pos) + (primary_sent ? 0u : 1u); }
        // next leg to send (copies first, then the primary == copies.size())
        int nextLeg() const
        {
            if (copy_pos < copies.size())
                return (int)copy_pos;
            return primary_sent ? -1 : (int)copies.size();
        }
        // every leg of the flit at the VC head has been sent
        bool flitDone() const
        { return copy_pos >= copies.size() && primary_sent; }
    };

    TraceVc &traceVc(int vc) { return m_trace_vc[vc]; }

    // (Re)initialise a VC's trace state; clears any pending fan-out copies.
    void resetTraceVc(int vc, int rec, int cls, int dest, int flits)
    {
        TraceVc &t = m_trace_vc[vc];
        t.rec = rec;
        t.cls = cls;
        t.dest = dest;
        t.flits = flits;
        t.copies.clear();
        t.copy_pos = 0;
        t.primary_sent = false;
    }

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

    // Statistical variables
    std::vector<double> m_num_buffer_writes;
    std::vector<double> m_num_buffer_reads;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_INPUTUNIT_HH__
