/*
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


#ifndef __MEM_RUBY_NETWORK_GARNET_0_FLIT_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_FLIT_HH__

#include <cassert>
#include <iostream>

#include "base/types.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh"
#include "mem/ruby/slicc_interface/Message.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

class flit
{
  public:
    flit() {}
    flit(int packet_id, int id, int vc, int vnet, RouteInfo route, int size,
         MsgPtr msg_ptr, int MsgSize, uint32_t bWidth, Tick curTime);

    virtual ~flit(){};

    int get_outport() {return m_outport; }
    int get_size() { return m_size; }
    Tick get_enqueue_time() { return m_enqueue_time; }
    uint64_t get_enter_cycle() { return m_enter_cycle; }
    Tick get_dequeue_time() { return m_dequeue_time; }
    int getPacketID() { return m_packet_id; }
    int get_id() { return m_id; }
    Tick get_time() { return m_time; }
    int get_vnet() { return m_vnet; }
    int get_vc() { return m_vc; }
    RouteInfo get_route() { return m_route; }
    const MsgPtr& get_msg_ptr() const { return m_msg_ptr; }
    flit_type get_type() { return m_type; }
    // True head/tail of the TRANSFER (independent of the wire-level type):
    // in flit-datagram mode every flit is typed HEAD_TAIL_ for per-flit
    // arbitration, so the endpoints read the transfer framing from these
    // flags instead of the type.  Outside datagram mode they mirror the
    // type (identical semantics to stock Garnet).
    bool is_msg_head() const { return m_msg_head; }
    bool is_msg_tail() const { return m_msg_tail; }
    std::pair<flit_stage, Tick> get_stage() { return m_stage; }
    Tick get_src_delay() { return src_delay; }

    void set_outport(int port) { m_outport = port; }
    void set_type(flit_type t) { m_type = t; }
    void set_time(Tick time) { m_time = time; }
    void set_vc(int vc) { m_vc = vc; }
    void set_route(RouteInfo route) { m_route = route; }
    void set_src_delay(Tick delay) { src_delay = delay; }
    void set_dequeue_time(Tick time) { m_dequeue_time = time; }
    void set_enqueue_time(Tick time) { m_enqueue_time = time; }
    // Router residence measurement: cycle in which this flit was consumed
    // from an input link of the current router (set by InputUnit::wakeup).
    void set_enter_cycle(uint64_t cycle) { m_enter_cycle = cycle; }

    // In-network traffic annotation (router_in_network).  None = ordinary
    // flit, routed exactly like a stock Garnet flit.  Multicast marks a flit
    // stored in a fork buffer (only kept while it sits in that buffer; the
    // emitted replicas are stamped None), Reduction marks a payload or result
    // flit of a reduction tree.
    InNetKind get_in_net_kind() const { return m_in_net_kind; }
    void set_in_net_kind(InNetKind k) { m_in_net_kind = k; }
    const ReductionPacketMeta& get_red_meta() const { return m_red_meta; }
    void set_red_meta(const ReductionPacketMeta& m) { m_red_meta = m; }
    const ReductionFlitMeta& get_red_flit() const { return m_red_flit; }
    void set_red_flit(const ReductionFlitMeta& m) { m_red_flit = m; }
    // Route the COMBINED (result) payload must take from the reducing
    // router: dest_router/trace_id/net_dest of the operation's downstream
    // continuation.  Kept apart from the flit's own route so a contributor
    // stream keeps its real (arrival) route until it is stored away.
    const RouteInfo& get_red_result_route() const { return m_red_result_route; }
    void set_red_result_route(const RouteInfo& r) { m_red_result_route = r; }

    void increment_hops() { m_route.hops_traversed++; }
    virtual void print(std::ostream& out) const;

    bool
    is_stage(flit_stage stage, Tick time)
    {
        return (stage == m_stage.first &&
                time >= m_stage.second);
    }

    void
    advance_stage(flit_stage t_stage, Tick newTime)
    {
        m_stage.first = t_stage;
        m_stage.second = newTime;
    }

    static bool
    greater(flit* n1, flit* n2)
    {
        if (n1->get_time() == n2->get_time()) {
            //assert(n1->flit_id != n2->flit_id);
            return (n1->get_id() > n2->get_id());
        } else {
            return (n1->get_time() > n2->get_time());
        }
    }

    bool functionalRead(Packet *pkt, WriteMask &mask);
    bool functionalWrite(Packet *pkt);

    // Deep copy of the flit object (the MsgPtr is shared, it is ref-counted).
    // Used by the trace-replay in-router multicast replication: every leg of
    // a fan-out needs its own flit object (its own outport / outvc / route),
    // and the output units hold raw pointers, so a shared object would be
    // double-freed.
    flit *clone();
    // clone with an independent Message object (each multicast replica needs
    // its own message bookkeeping: Message::m_LastEnqueueTime is per message,
    // so sharing one across replicas with different path lengths trips the
    // MessageBuffer 'dequeued early' assert)
    flit *clone(const MsgPtr &msg);

    virtual flit* serialize(int ser_id, int parts, uint32_t bWidth);
    virtual flit* deserialize(int des_id, int num_flits, uint32_t bWidth);

    uint32_t m_width;
    int msgSize;
  protected:
    int m_packet_id;
    int m_id;
    int m_vnet;
    int m_vc;
    RouteInfo m_route;
    int m_size;
    Tick m_enqueue_time, m_dequeue_time;
    Tick m_time;
    uint64_t m_enter_cycle;   // cycle the flit entered its current router
    flit_type m_type;
    bool m_msg_head = false;
    bool m_msg_tail = false;
    MsgPtr m_msg_ptr;
    int m_outport;
    InNetKind m_in_net_kind = InNetKind::None;
    ReductionPacketMeta m_red_meta;
    ReductionFlitMeta m_red_flit;
    RouteInfo m_red_result_route;
    Tick src_delay;
    std::pair<flit_stage, Tick> m_stage;
};

inline std::ostream&
operator<<(std::ostream& out, const flit& obj)
{
    obj.print(out);
    out << std::flush;
    return out;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_FLIT_HH__
