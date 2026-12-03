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
 * redistributions in source and binary forms must reproduce the above
 * copyright notice, this list of conditions and the following disclaimer
 * in the documentation and/or other materials provided with the
 * distribution; neither the name of the copyright holders nor the names
 * of its contributors may be used to endorse or promote products derived
 * from this software without specific prior written permission.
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

#include "mem/ruby/network/garnet/InputUnit.hh"

#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/garnet/Credit.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/network/garnet/TraceReplay.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

InputUnit::InputUnit(int id, PortDirection direction, Router *router)
  : Consumer(router), m_router(router), m_id(id), m_direction(direction),
    m_vc_per_vnet(m_router->get_vc_per_vnet())
{
    const int m_num_vcs = m_router->get_num_vcs();
    m_num_buffer_reads.resize(m_num_vcs/m_vc_per_vnet);
    m_num_buffer_writes.resize(m_num_vcs/m_vc_per_vnet);
    m_trace_vc.resize(m_num_vcs);
    m_vss_ctx.resize(m_num_vcs);
    m_mc_plan.resize(m_num_vcs);
    m_mc_packet.assign(m_num_vcs, -1);
    m_mc_flits.assign(m_num_vcs, 0);
    m_mc_tid.assign(m_num_vcs, -1);
    m_red_plan.resize(m_num_vcs);
    for (int i = 0; i < m_num_buffer_reads.size(); i++) {
        m_num_buffer_reads[i] = 0;
        m_num_buffer_writes[i] = 0;
    }

    // Instantiating the virtual channels
    virtualChannels.reserve(m_num_vcs);
    for (int i=0; i < m_num_vcs; i++) {
        virtualChannels.emplace_back();
    }
}

/*
 * The InputUnit wakeup function reads the input flit from its input link.
 * Each flit arrives with an input VC.
 * For HEAD/HEAD_TAIL flits, performs route computation,
 * and updates route in the input VC.
 * The flit is buffered for (m_latency - 1) cycles in the input VC
 * and marked as valid for SwitchAllocation starting that cycle.
 *
 * Trace replay (see TraceReplay.hh): every flit of a trace stream carries
 * the record index of the hop it is currently traversing in
 * RouteInfo::trace_id.  The HEAD flit consults the relay hook before route
 * computation:
 *   HOOK_REWRITE: the head's destination/identity are rewritten to the
 *       continuation record and the head is routed to the pre-computed
 *       output port (cut-through relay; body/tail flits follow the VC).
 *   HOOK_EJECT:   the stream is routed to the local dir (silent pop); the
 *       continuation's stream is re-injected later by the owning tester.
 *   HOOK_NORMAL:  terminal or source pass-through, plain routing.
 * Body/tail flits are re-stamped with the input VC's current (identity,
 * destination) so a multi-flit stream stays consistent while its head is
 * already several hops ahead.  The TAIL flit fires the arrival event (the
 * record's burst fully delivered at this router).
 */


// router_in_network pre-consume stage: reduction payload storage and
// multicast fork-buffer admission/streaming.  Everything here happens BEFORE
// the flit is popped off the input link, and the upstream input VC receives
// exactly one credit per flit consumed (free on the packet tail), so the
// producer is released as soon as its data is buffered -- it never waits for
// the other branches / contributors / the operator.
bool
InputUnit::inNetPreConsume()
{
    flit *peek = m_in_link->peekLink();
    if (peek == nullptr)
        return false;

    const int vc = peek->get_vc();
    if (vc < 0 || vc >= (int)m_mc_packet.size())
        return false;
    const bool last = peek->is_msg_tail();
    auto *mu = m_router->getMulticastUnit();
    auto *ru = m_router->getReductionUnit();

    // (0) trace-replay reduction producer: a merge-member burst arriving at
    // its merge-owner router is consumed as contributor payload of this
    // router's reduction tree.  The side-effect-free hint runs once at the
    // HEAD and is cached per VC; every flit is stamped with the operation
    // metadata and handed to the unit.  A combined (result) flit may itself
    // be a member of a later merge: its head enters here again and is
    // re-stamped with the new operation's metadata.
    const ReductionPacketMeta &rmeta = peek->get_red_meta();
    const bool red_head = peek->is_msg_head();
    if (ru->enabled() && m_router->traceEnabled() &&
        ru->handlesInport(m_id) &&
        (peek->get_in_net_kind() == InNetKind::None ||
         peek->get_in_net_kind() == InNetKind::Reduction)) {
        const int tid = peek->get_route().trace_id;
        if (tid >= 0) {
            RedPlan &rp = m_red_plan[vc];
            if (rp.valid && rp.trace_id != tid)
                rp.valid = false;
            if (red_head && !rp.valid) {
                rp.hint = m_router->traceReductionHint(m_router->get_id(),
                                                       tid);
                rp.trace_id = tid;
                rp.flit_index = 0;
                rp.valid = rp.hint.eligible && ru->hasTree(rp.hint.tree_id);
            }
            if (rp.valid && rp.trace_id == tid) {
                ReductionPacketMeta meta;
                meta.tree_id = rp.hint.tree_id;
                meta.reduction_id = rp.hint.reduction_id;
                meta.epoch = rp.hint.epoch;
                meta.op = rp.hint.op;
                meta.dtype = rp.hint.dtype;
                meta.payload_flits = rp.hint.payload_flits;
                meta.element_count = rp.hint.element_count;
                meta.source_slot = rp.hint.source_slot;
                meta.num_contributors = rp.hint.num_contributors;
                meta.is_result = false;
                meta.result_gated = rp.hint.gated;
                peek->set_red_meta(meta);
                ReductionFlitMeta fm;
                fm.flit_index = rp.flit_index;
                fm.valid_bytes = InNetPayloadBytes;
                peek->set_red_flit(fm);
                peek->set_red_result_route(rp.hint.result_route);
                bool consumed = false;
                ru->contribute(m_id, peek, consumed);
                if (!consumed) {
                    // operand/context buffer full: hold the flit and retry;
                    // the contributor's VC backpressures the stream
                    m_router->schedule_wakeup(Cycles(1));
                    return true;
                }
                m_in_link->consumeLink();
                increment_credit(vc, last, curTick());
                delete peek;
                if (last) {
                    panic_if(rp.flit_index + 1 != rp.hint.payload_flits,
                             "Router[%d]: reduction contributor rec %d "
                             "delivered %d flits, plan expects %d",
                             m_router->get_id(), tid, rp.flit_index + 1,
                             (int)rp.hint.payload_flits);
                    rp.valid = false;
                    m_router->traceArrival(m_id, vc, tid);
                } else {
                    rp.flit_index++;
                }
                if (m_in_link->isReady(curTick()))
                    m_router->schedule_wakeup(Cycles(1));
                return true;
            }
        }
    }

    // (1) reduction contributor payload: a flit stamped with reduction
    // metadata on a port this router's tree lists as a contributor.  Result
    // flits are excluded: they flow like ordinary (trace) streams.
    if (ru->enabled() && peek->get_in_net_kind() == InNetKind::Reduction &&
        !rmeta.is_result && ru->handlesInport(m_id)) {
        bool consumed = false;
        ru->contribute(m_id, peek, consumed);
        if (!consumed) {
            // operand buffer full: hold the flit, retry next cycle.  The
            // contributor's VC absorbs the backpressure; nothing is dropped.
            m_router->schedule_wakeup(Cycles(1));
            return true;
        }
        m_in_link->consumeLink();
        increment_credit(vc, last, curTick());
        delete peek;
        if (m_in_link->isReady(curTick()))
            m_router->schedule_wakeup(Cycles(1));
        return true;
    }

    // (2) body/tail of an already admitted multicast packet: stream it into
    // the shared fork buffer (branch read pointers advance independently).
    if (mu->enabled() && m_mc_packet[vc] >= 0) {
        const int pkt = m_mc_packet[vc];
        // Private-FIFO fork mode: a branch FIFO may be full even though the
        // packet-level reservation succeeded (the FIFOs stream the packet).
        // Hold the flit in the input VC and return NO credit: the wait edge
        // is then the ordinary channel (branch output port -> downstream
        // input VC), not the fork entry's conjunction release, so the XY /
        // dateline channel order already covers it.  Nothing is consumed, so
        // the retry next cycle is side-effect free.
        if (!mu->canStoreFlit(pkt)) {
            mu->noteFifoStall();
            m_router->schedule_wakeup(Cycles(1));
            return true;
        }
        m_in_link->consumeLink();
        peek->set_in_net_kind(InNetKind::Multicast);
        peek->increment_hops();
        peek->set_enter_cycle(m_router->curCycle());
        const bool stored = mu->storeFlit(pkt, peek);
        assert(stored);
        m_mc_flits[vc]++;
        // The stored flit becomes fork-buffer-readable at arrival +
        // pipe_stages-1 (the same staging the stock input-VC path applies);
        // guarantee the router wakes up then even if the in link goes quiet.
        const Cycles rd = m_router->get_pipe_stages() - Cycles(1);
        if (rd > Cycles(0))
            m_router->schedule_wakeup(rd);
        if (last) {
            mu->noteTailStored(pkt);
            const int tid = m_mc_tid[vc];
            if (m_router->traceEnabled() && tid >= 0) {
                panic_if(m_mc_flits[vc] != m_router->traceExpectedFlits(tid),
                         "Router[%d]: multicast burst of rec %d delivered %d "
                         "flits, plan expects %d", m_id, tid, m_mc_flits[vc],
                         m_router->traceExpectedFlits(tid));
                m_router->traceArrival(m_id, vc, tid);
            }
            m_mc_packet[vc] = -1;
            m_mc_flits[vc] = 0;
            m_mc_tid[vc] = -1;
            m_mc_plan[vc].valid = false;
        }
        increment_credit(vc, last, curTick());
        if (m_in_link->isReady(curTick()))
            m_router->schedule_wakeup(Cycles(1));
        return true;
    }

    // (3) head flit of a trace stream with a fan-out plan: full-packet
    // admission into the fork buffer.
    const bool is_head = peek->is_msg_head();
    if (!mu->enabled() || !is_head || !m_router->traceEnabled() ||
        peek->get_in_net_kind() != InNetKind::None)
        return false;

    const int tid = peek->get_route().trace_id;
    if (tid < 0)
        return false;

    McPlan &plan = m_mc_plan[vc];
    if (plan.valid && plan.trace_id != tid)
        plan.valid = false;
    if (!plan.valid) {
        // First look at this head: run the trace hook ONCE on the peeked flit
        // (it only reads the flit: tap copies are cloned) and cache it.
        plan.hr = m_router->traceHook(m_id, vc, tid, peek);
        plan.trace_id = tid;
        plan.route = nullptr;
        plan.valid = true;
    }

    if (plan.hr.action != TraceReplay::HOOK_REWRITE || plan.hr.copies.empty()) {
        // no fan-out: the ordinary path consumes it and reuses the cache
        return false;
    }

    if (!plan.route) {
        auto route = std::make_shared<MulticastRoute>();
        const RouteInfo &r = peek->get_route();
        route->flow_id = (uint32_t)r.src_ni;
        route->vnet = vc / m_vc_per_vnet;
        // One shared fork buffer means every branch must carry the same
        // number of flits; the plan must agree (a mismatch is a plan bug).
        const uint32_t flits = (uint32_t)m_router->traceExpectedFlits(tid);
        route->packet_flits = flits;

        MulticastBranch primary;
        primary.outport = plan.hr.outport;
        primary.dest_router = plan.hr.next;
        primary.dest_ni = r.dest_ni;
        primary.net_dest = plan.hr.net_dest;
        primary.trace_id = plan.hr.cont;
        primary.local = false;
        route->branches.push_back(primary);
        panic_if((uint32_t)m_router->traceExpectedFlits(plan.hr.cont) != flits,
                 "Router[%d]: fan-out leg %d has %d flits but the arriving "
                 "burst has %d: a shared fork buffer requires equal lengths",
                 m_id, plan.hr.cont,
                 m_router->traceExpectedFlits(plan.hr.cont), flits);

        for (const auto &c : plan.hr.copies) {
            MulticastBranch br;
            br.local = (c.next == m_router->get_id());
            br.outport = br.local ? -1
                                  : m_router->traceOutportForNext(c.next);
            br.dest_router = c.next;
            br.dest_ni = r.dest_ni;
            br.net_dest = c.net_dest;
            br.trace_id = c.cont;
            route->branches.push_back(br);
            panic_if((uint32_t)m_router->traceExpectedFlits(c.cont) != flits,
                     "Router[%d]: copy leg %d has %d flits but the arriving "
                     "burst has %d", m_id, c.cont,
                     m_router->traceExpectedFlits(c.cont), flits);
        }
        plan.route = route;
    }

    int pkt = -1;
    const McAdmitResult res = mu->admit(
        plan.route->flow_id, plan.route->packet_flits,
        (int)plan.route->branches.size(), m_id, vc, pkt);
    if (res != McAdmitResult::Admitted) {
        // Full-packet admission refused: the head stays in the link, no
        // credit is returned, nothing is partially admitted.  The cached
        // hook result survives, so the retry has no side effects.
        m_router->schedule_wakeup(Cycles(1));
        return true;
    }

    // Admit: consume the head and hand its ownership to the fork buffer.
    m_in_link->consumeLink();
    peek->set_in_net_kind(InNetKind::Multicast);
    peek->increment_hops();
    peek->set_enter_cycle(m_router->curCycle());
    // The branch descriptors must exist before the FIRST flit is stored:
    // the fork-buffer entry's ref_count is the number of branches that must
    // send it (storeFlit reads p.branches.size()).
    const bool routed = mu->setRoute(pkt, *plan.route);
    assert(routed);
    const bool stored = mu->storeFlit(pkt, peek);
    assert(stored);
    m_mc_packet[vc] = pkt;
    m_mc_flits[vc] = 1;
    m_mc_tid[vc] = tid;
    plan.valid = false;
    plan.route = nullptr;
    // Mirror the stock input-VC staging wakeup: the head is readable at
    // arrival + pipe_stages-1 and the branch SA needs a router wakeup then.
    {
        const Cycles rd = m_router->get_pipe_stages() - Cycles(1);
        if (rd > Cycles(0))
            m_router->schedule_wakeup(rd);
    }

    if (last) {
        mu->noteTailStored(pkt);
        if (m_router->traceEnabled() && tid >= 0) {
            panic_if(m_mc_flits[vc] != m_router->traceExpectedFlits(tid),
                     "Router[%d]: multicast burst of rec %d delivered %d "
                     "flits, plan expects %d", m_id, tid, m_mc_flits[vc],
                     m_router->traceExpectedFlits(tid));
            m_router->traceArrival(m_id, vc, tid);
        }
        m_mc_packet[vc] = -1;
        m_mc_flits[vc] = 0;
        m_mc_tid[vc] = -1;
    }
    increment_credit(vc, last, curTick());
    if (m_in_link->isReady(curTick()))
        m_router->schedule_wakeup(Cycles(1));
    return true;
}

void
InputUnit::wakeup()
{
    flit *t_flit;
    if (m_in_link->isReady(curTick())) {

        // ---- router_in_network: pre-consume stage -------------------------
        // Reduction payload and admitted multicast flits are stored into
        // their buffer BEFORE the flit is consumed off the link, so a
        // rejected admission never pops (never loses) the flit and never
        // returns upstream credit for it.
        if (inNetPreConsume())
            return;

        t_flit = m_in_link->consumeLink();
        DPRINTF(RubyNetwork, "Router[%d] Consuming:%s Width: %d Flit:%s\n",
        m_router->get_id(), m_in_link->name(),
        m_router->getBitWidth(), *t_flit);
        assert(t_flit->m_width == m_router->getBitWidth());
        int vc = t_flit->get_vc();
        t_flit->increment_hops(); // for stats
        // Mark the cycle this flit entered this router (used for the
        // per-router flit residence latency stats).
        t_flit->set_enter_cycle(m_router->curCycle());

        // ---- trace replay hook (see TraceReplay.hh) ----
        const bool trace = m_router->traceEnabled();
        const int tid = trace ? t_flit->get_route().trace_id : -1;
        const bool is_head = (t_flit->get_type() == HEAD_) ||
                             (t_flit->get_type() == HEAD_TAIL_);

        if (is_head) {
            if (virtualChannels[vc].get_state() == IDLE_) {
                set_vc_active(vc, curTick());
            } else {
                // flit-datagram mode: the source NI credit-streams the
                // back-to-back flits of one transfer into this VC, so a
                // "head" can land while the previous datagram flit is
                // still in the buffer.  Each flit is its own packet here,
                // so refresh the VC's arrival time and let it carry its
                // own route.
                // VC slot-sharing mode: same situation with wormhole-typed
                // flits -- the next message's head follows this message's
                // tail on the same VC, and the tail may still be buffered
                // (or even ungranted) when the head arrives.  The head
                // refreshes the VC's arrival time and overwrites the
                // VC-level outport / trace identity with ITS message's
                // values (per-flit state makes that safe).
                panic_if(!(Network::getFlitDatagram() ||
                           Network::getVcSlotSharing()),
                         "Router[%d]: head flit arrived on active VC %d",
                         m_router->get_id(), vc);
                set_vc_active(vc, curTick());
            }

            if (trace && tid >= 0) {
                McPlan &plan = m_mc_plan[vc];
                TraceReplay::HookResult hr;
                if (plan.valid && plan.trace_id == tid) {
                    // The hook already ran (and cached its side effects) when
                    // this head was first considered for multicast admission;
                    // running it twice would double-count arrivals / taps.
                    hr = plan.hr;
                    plan.valid = false;
                } else {
                    plan.valid = false;
                    hr = m_router->traceHook(m_id, vc, tid, t_flit);
                }
                if (hr.action == TraceReplay::HOOK_REWRITE) {
                    // cut-through relay: rewrite the destination and this
                    // stream's identity; route directly to the pre-computed
                    // output port (bypasses the routing table)
                    RouteInfo route = t_flit->get_route();
                    route.dest_router = hr.next;
                    route.trace_id = hr.cont;
                    route.net_dest = hr.net_dest;
                    t_flit->set_route(route);
                    resetTraceVc(vc, hr.cont, hr.next, 1);
                    // In-router fork: the fan-out of this stream is carried
                    // by the multicast engine (admitted into the shared fork
                    // buffer before this head was consumed); this VC keeps
                    // carrying only the primary stream toward hr.outport.
                    grant_outport(vc, hr.outport);
                    // flit-datagram: every flit of the record replays this
                    // cached decision here -- each must also carry its own
                    // outport for the per-flit SA (InputUnit-level grant
                    // is a single-packet cache).
                    t_flit->set_outport(hr.outport);
                } else if (hr.action == TraceReplay::HOOK_EJECT) {
                    // hold point: eject the stream into the local dir (the
                    // dir pops it silently); the continuation's stream is
                    // re-injected from this router's tester when its wait
                    // completes. No buffer slots are held while waiting.
                    // NOTE: InputUnit::m_id is the PORT number, not the
                    // router id -- the router id must come from the router.
                    RouteInfo route = t_flit->get_route();
                    route.dest_router = m_router->get_id();
                    route.net_dest = hr.net_dest;
                    t_flit->set_route(route);
                    resetTraceVc(vc, tid, m_router->get_id(), 1);
                    int outport = m_router->route_compute(
                        t_flit->get_route(), m_id, m_direction);
                    grant_outport(vc, outport);
                    // flit-datagram: per-flit outport (see HOOK_REWRITE)
                    t_flit->set_outport(outport);
                } else {
                    // terminal (eject here): unconstrained class -- or
                    // source pass-through: pinned to class 0 (F10) so the
                    // first hop never grabs the class-1 VC
                    resetTraceVc(vc, tid,
                                 (int)t_flit->get_route().dest_router, 1);
                    // Route computation for this vc
                    int outport = m_router->route_compute(
                        t_flit->get_route(), m_id, m_direction);
                    // Update output port in VC
                    // All flits in this packet will use this output port
                    // The output port field in the flit is updated after it
                    // wins SA
                    grant_outport(vc, outport);
                    // flit-datagram: per-flit outport (see HOOK_REWRITE)
                    t_flit->set_outport(outport);
                }
            } else {
                resetTraceVc(vc, -1, -1, 0);
                // Route computation for this vc
                int outport = m_router->route_compute(t_flit->get_route(),
                    m_id, m_direction);

                // Update output port in VC
                // All flits in this packet will use this output port
                // The output port field in the flit is updated after it
                // wins SA
                grant_outport(vc, outport);
                // AIGCIC_NOC flit-datagram: every flit takes the head
                // path, so each flit must also remember its own outport:
                // the VC-level field is a single-packet cache that the
                // next buffered flit's consume overwrites.
                t_flit->set_outport(outport);
            }

            if (Network::getVcSlotSharing()) {
                // VC slot-sharing: record THIS message's context on the
                // input VC, keyed by packet id.  A later message's head
                // can arrive (and overwrite the VC-level caches) while
                // this message's body flits are still buffered
                // (interleave: interleaved between them on the wire;
                // continuous: right behind the tail, while they are
                // still draining) -- every flit of this message then
                // reads its own context instead.  The values just
                // written by THIS head are copied here, in the same
                // wakeup, so they are guaranteed to be our own.
                VssCtx &c = m_vss_ctx[vc][t_flit->getPacketID()];
                c.outport = virtualChannels[vc].get_outport();
                c.outvc = -1;
                c.rec = m_trace_vc[vc].rec;
                c.dest = m_trace_vc[vc].dest;
                c.flits = 1;
            }
        } else {
            assert(virtualChannels[vc].get_state() == ACTIVE_);
            // body/tail of a trace stream always carry the input VC's
            // current identity and destination (the head may already have
            // been rewritten at this router while the body was in flight).
            // Under VC slot-sharing the VC-level identity may already
            // belong to a LATER message -- the per-message context is
            // authoritative there.
            if (trace && !Network::getVcSlotSharing() &&
                m_trace_vc[vc].rec >= 0) {
                RouteInfo route = t_flit->get_route();
                route.trace_id = m_trace_vc[vc].rec;
                route.dest_router = m_trace_vc[vc].dest;
                t_flit->set_route(route);
                m_trace_vc[vc].flits++;
            }
            // AIGCIC_NOC VC slot-sharing: read THIS flit's own message
            // context (keyed by packet id).  The VC-level outport /
            // trace-identity caches may already belong to a LATER message
            // whose head arrived behind this message's body flits
            // (interleave: interleaved between them by the shared output
            // VC upstream; continuous: right behind this message's tail,
            // while its body flits are still draining) -- only the
            // per-message context is safe.
            if (Network::getVcSlotSharing()) {
                auto it = m_vss_ctx[vc].find(t_flit->getPacketID());
                panic_if(it == m_vss_ctx[vc].end(),
                         "Router[%d]: body flit of packet %d arrived with "
                         "no slot-sharing context on VC %d",
                         m_router->get_id(), t_flit->getPacketID(), vc);
                VssCtx &c = it->second;
                if (trace && c.rec >= 0) {
                    RouteInfo route = t_flit->get_route();
                    route.trace_id = c.rec;
                    route.dest_router = c.dest;
                    t_flit->set_route(route);
                }
                c.flits++;
                t_flit->set_outport(c.outport);
            }
        }

        // Buffer the flit
        virtualChannels[vc].insertFlit(t_flit);

        int vnet = vc/m_vc_per_vnet;
        // number of writes same as reads
        // any flit that is written will be read only once
        m_num_buffer_writes[vnet]++;
        m_num_buffer_reads[vnet]++;

        Cycles pipe_stages = m_router->get_pipe_stages();
        if (pipe_stages == 1) {
            // 1-cycle router
            // Flit goes for SA directly
            t_flit->advance_stage(SA_, curTick());
        } else {
            assert(pipe_stages > 1);
            // Router delay is modeled by making flit wait in buffer for
            // (pipe_stages cycles - 1) cycles before going for SA

            Cycles wait_time = pipe_stages - Cycles(1);
            t_flit->advance_stage(SA_, m_router->clockEdge(wait_time));

            // Wakeup the router in that cycle to perform SA
            m_router->schedule_wakeup(Cycles(wait_time));
        }

        // Burst completion: the tail flit of the arriving record just
        // landed. Fires the arrival event with the identity the stream
        // carried on this hop (the record whose delivery this is).
        if (trace && tid >= 0 && t_flit->is_msg_tail()) {
            // spec 6: the delivered burst's flit count must equal the
            // plan's ceil(bytes/flit) for the record it delivered.
            // flit-datagram: every flit resets the VC's counter, so count
            // from the flit's own index instead (datagram flits of one
            // record stay in order end-to-end: FIFO VCs + deterministic
            // per-leg routes).
            const int delivered = Network::getFlitDatagram() ?
                (int)t_flit->get_id() + 1 :
                (Network::getVcSlotSharing() ?
                    m_vss_ctx[vc].at(t_flit->getPacketID()).flits :
                    m_trace_vc[vc].flits);
            panic_if(delivered !=
                         m_router->traceExpectedFlits(tid),
                     "Router[%d]: burst of rec %d delivered %d flits, "
                     "plan expects %d", m_id, tid, delivered,
                     m_router->traceExpectedFlits(tid));
            m_router->traceArrival(m_id, vc, tid);
        }

        if (m_in_link->isReady(curTick())) {
            m_router->schedule_wakeup(Cycles(1));
        }
    }
}

// ---- VC slot-sharing: per-message context accessors ------------------
// See InputUnit.hh (struct VssCtx) for the ownership protocol: the head's
// arrival creates the context, the head's SA grant stamps the out-VC,
// body / tail arrivals consult it, and the tail's grant erases it.
int
InputUnit::vssOutvc(int vc, int pkt)
{
    auto it = m_vss_ctx[vc].find(pkt);
    panic_if(it == m_vss_ctx[vc].end(),
             "Router[%d]: packet %d has no slot-sharing context on VC %d",
             m_router->get_id(), pkt, vc);
    return it->second.outvc;
}

void
InputUnit::vssStampOutvc(int vc, int pkt, int outvc)
{
    m_vss_ctx[vc][pkt].outvc = outvc;
}

void
InputUnit::vssErase(int vc, int pkt)
{
    m_vss_ctx[vc].erase(pkt);
}

// Send a credit back to upstream router for this VC.
// Called by SwitchAllocator when the flit in this VC wins the Switch.
void
InputUnit::increment_credit(int in_vc, bool free_signal, Tick curTime)
{
    DPRINTF(RubyNetwork, "Router[%d]: Sending a credit vc:%d free:%d to %s\n",
    m_router->get_id(), in_vc, free_signal, m_credit_link->name());
    Credit *t_credit = new Credit(in_vc, free_signal, curTime);
    creditQueue.insert(t_credit);
    m_credit_link->scheduleEventAbsolute(m_router->clockEdge(Cycles(1)));
}

bool
InputUnit::functionalRead(Packet *pkt, WriteMask &mask)
{
    bool read = false;
    for (auto& virtual_channel : virtualChannels) {
        if (virtual_channel.functionalRead(pkt, mask))
            read = true;
    }

    return read;
}

uint32_t
InputUnit::functionalWrite(Packet *pkt)
{
    uint32_t num_functional_writes = 0;
    for (auto& virtual_channel : virtualChannels) {
        num_functional_writes += virtual_channel.functionalWrite(pkt);
    }

    return num_functional_writes;
}

void
InputUnit::resetStats()
{
    for (int j = 0; j < m_num_buffer_reads.size(); j++) {
        m_num_buffer_reads[j] = 0;
        m_num_buffer_writes[j] = 0;
    }
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
