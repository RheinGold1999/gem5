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


#include "mem/ruby/network/garnet/SwitchAllocator.hh"

#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/Network.hh"
#include "mem/ruby/network/garnet/GarnetNetwork.hh"
#include "mem/ruby/network/garnet/InputUnit.hh"
#include "mem/ruby/network/garnet/OutputUnit.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/network/garnet/router_in_network/MulticastUnit.hh"
#include "mem/ruby/network/garnet/router_in_network/ReductionUnit.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

SwitchAllocator::SwitchAllocator(Router *router)
    : Consumer(router)
{
    m_router = router;
    m_num_vcs = m_router->get_num_vcs();
    m_vc_per_vnet = m_router->get_vc_per_vnet();

    m_input_arbiter_activity = 0;
    m_output_arbiter_activity = 0;
}

void
SwitchAllocator::init()
{
    m_num_inports = m_router->get_num_inports();
    m_num_outports = m_router->get_num_outports();
    m_switch_arbiter = m_router->get_net_ptr()->getSwitchArbiter();
    m_round_robin_inport.resize(m_num_outports);
    m_round_robin_invc.resize(m_num_inports);
    m_internal_rr.assign(m_num_outports, 0);
    m_requests.resize(m_num_inports);

    for (int i = 0; i < m_num_inports; i++) {
        m_round_robin_invc[i] = 0;
        m_requests[i].clear();
    }

    for (int i = 0; i < m_num_outports; i++) {
        m_round_robin_inport[i] = 0;
    }
}

/*
 * The wakeup function of the SwitchAllocator performs a 2-stage
 * seperable switch allocation. At the end of the 2nd stage, a free
 * output VC is assigned to the winning flits of each output port.
 * There is no separate VCAllocator stage like the one in garnet1.0.
 * At the end of this function, the router is rescheduled to wakeup
 * next cycle for peforming SA for any flits ready next cycle.
 */

void
SwitchAllocator::wakeup()
{
    arbitrate_inports(); // First stage of allocation
    arbitrate_outports(); // Second stage of allocation

    clear_request_vector();
    check_for_wakeup();
}

/*
 * SA-I (or SA-i) loops through all input VCs at every input port,
 * and selects one. Three arbitration policies are supported:
 *   - Round-robin: the first sendable VC starting from the round-robin
 *     pointer wins.
 *   - Router age-based: the sendable VC whose packet has been waiting at
 *     this router the longest (smallest enqueue time at this router's
 *     input unit) wins. Ties are broken starting from the round-robin
 *     pointer.
 *   - Global age-based: the sendable VC whose flit was enqueued at the
 *     source network interface the earliest (end-to-end age) wins.
 *     Ties are broken starting from the round-robin pointer.
 *    - For HEAD/HEAD_TAIL flits only selects an input VC whose output port
 *     has at least one free output VC.
 *    - For BODY/TAIL flits, only selects an input VC that has credits
 *      in its output VC.
 * Places a request for the output port from this input VC.
 */

void
SwitchAllocator::arbitrate_inports()
{
    // Select a VC from each input port.  Exactly one request per input port
    // per cycle; in-router fan-out is realized by the multicast engine
    // (fork buffer + per-branch scheduling), not by this allocator.
    for (int inport = 0; inport < m_num_inports; inport++) {
        auto input_unit = m_router->getInputUnit(inport);
        int start = m_round_robin_invc[inport];

        int winner = -1;
        Tick winner_enqueue_time = MaxTick;

        for (int invc_iter = 0; invc_iter < m_num_vcs; invc_iter++) {
            int invc = start + invc_iter;
            if (invc >= m_num_vcs)
                invc -= m_num_vcs;

            if (!input_unit->need_stage(invc, SA_, curTick()))
                continue;

            // AIGCIC_NOC flit-datagram / VC slot-sharing: per-flit
            // outport — read the top flit's own stamped outport (at
            // consume), not the VC-level single-message cache (a later
            // message's head on the same VC may already have overwritten
            // it while this flit is still buffered).
            int outport = (Network::getFlitDatagram() ||
                           Network::getVcSlotSharing()) ?
                input_unit->peekTopFlit(invc)->get_outport() :
                input_unit->get_outport(invc);
            int outvc = Network::getFlitDatagram() ?
                get_vnet(invc) :
                (Network::getVcSlotSharing() ?
                    input_unit->vssOutvc(invc,
                        input_unit->peekTopFlit(invc)->getPacketID()) :
                    input_unit->get_outvc(invc));

            // check if the flit in this InputVC is allowed to be sent
            // send_allowed conditions described in that function.
            if (!send_allowed(inport, invc, outport, outvc))
                continue;

            if (m_switch_arbiter != ROUND_ROBIN_) {
                // age-based: keep the oldest candidate. The age is either
                // local (head-flit enqueue time at this router's input
                // unit) or end-to-end (flit enqueue time at the source
                // network interface).
                Tick enqueue_time = (m_switch_arbiter == ROUTER_AGE_) ?
                    input_unit->get_enqueue_time(invc) :
                    input_unit->peekTopFlit(invc)->get_enqueue_time();
                if (winner == -1 || enqueue_time < winner_enqueue_time) {
                    winner = invc;
                    winner_enqueue_time = enqueue_time;
                }
            } else {
                // round-robin: first sendable VC from the pointer wins
                winner = invc;
                break; // got one vc winner for this port
            }
        }

        if (winner == -1)
            continue;

        m_input_arbiter_activity++;
        m_requests[inport].push_back(
            {(Network::getFlitDatagram() ||
              Network::getVcSlotSharing()) ?
                input_unit->peekTopFlit(winner)->get_outport() :
                input_unit->get_outport(winner), winner});
    }
}

/*
 * SA-II (or SA-o) loops through all output ports,
 * and selects one input VC (that placed a request during SA-I)
 * as the winner for this output port. Three arbitration policies are
 * supported:
 *   - Round-robin: the next requesting input port starting from the
 *     round-robin pointer wins.
 *   - Router age-based: the requesting input port whose packet has been
 *     waiting at this router the longest (smallest enqueue time) wins.
 *     Ties are broken starting from the round-robin pointer.
 *   - Global age-based: the requesting input port whose flit was enqueued
 *     at the source network interface the earliest (end-to-end age) wins.
 *     Ties are broken starting from the round-robin pointer.
 *      - For HEAD/HEAD_TAIL flits, performs simplified outvc allocation.
 *        (i.e., select a free VC from the output port).
 *      - For BODY/TAIL flits, decrement a credit in the output vc.
 * The winning flit is read out from the input VC and sent to the
 * CrossbarSwitch.
 * An increment_credit signal is sent from the InputUnit
 * to the upstream router. For HEAD_TAIL/TAIL flits, is_free_signal in the
 * credit is set to true.
 */

bool
SwitchAllocator::grant(int inport, int outport, int invc)
{
    auto input_unit = m_router->getInputUnit(inport);
    auto &tvc = input_unit->traceVc(invc);
    auto output_unit = m_router->getOutputUnit(outport);

    flit *t_flit = input_unit->getTopFlit(invc);

    // output VC: allocated once, on the flit that opens the packet.  If
    // none is free this cycle the request is simply retried (SA
    // re-evaluates every cycle).
    // - flit-datagram: the vnet's single out-VC is a shared
    //   credit-gated channel (see send_allowed); the per-packet
    //   allocation state machine is bypassed.
    // - VC slot-sharing: the mapping is per MESSAGE (keyed by packet
    //   id), not per input VC -- a later message's head sharing this
    //   input VC must not read (or inherit) an earlier message's
    //   out-VC.  The head's grant stamps the chosen out-VC into the
    //   message context; body / tail grants read it back (same VC).
    int outvc = Network::getFlitDatagram() ? get_vnet(invc)
        : (Network::getVcSlotSharing() ?
               input_unit->vssOutvc(invc, t_flit->getPacketID())
               : input_unit->get_outvc(invc));
    if (outvc == -1) {
        outvc = vc_allocate(outport, inport, invc);
        if (outvc == -1)
            return false;
        if (Network::getVcSlotSharing())
            input_unit->vssStampOutvc(invc, t_flit->getPacketID(), outvc);
        // packet-continuous variant: this grant opens the message's
        // EXCLUSIVE ownership of the out-VC (until its tail grant) --
        // the VC buffer may still be shared with other messages, but
        // the WIRE slot is not.
        if (Network::getVcSlotSharingPacketContinuous())
            output_unit->set_vc_owner(outvc, t_flit->getPacketID());
    }

    // this stream's identity / destination travels with the flit
    if (!Network::getFlitDatagram() && !Network::getVcSlotSharing()) {
        // wormhole: the VC-level identity is authoritative (it was set by
        // this packet's head at consume time and no other packet shares
        // the VC yet).
        RouteInfo route = t_flit->get_route();
        route.trace_id = tvc.rec;
        route.dest_router = tvc.dest;
        t_flit->set_route(route);
    }
    // flit-datagram: the VC's bookkeeping may already belong to a LATER
    // flit of another record sharing the VC -- the flit's own route
    // (stamped at NI injection / hook rewrite) is authoritative.
    // VC slot-sharing: same reason -- a later message's head may already
    // have reset the VC-level trace identity while this flit is still
    // buffered; the flit's own route (stamped at ARRIVAL in
    // InputUnit::wakeup, wire-order safe) is authoritative.

    DPRINTF(RubyNetwork, "SwitchAllocator at Router %d "
                         "granted outvc %d at outport %d "
                         "to invc %d at inport %d to flit %s at "
                         "cycle: %lld\n",
            m_router->get_id(), outvc,
            m_router->getPortDirectionName(output_unit->get_direction()),
            invc,
            m_router->getPortDirectionName(input_unit->get_direction()),
            *t_flit, m_router->curCycle());

    // Update outport field in the flit since this is
    // used by CrossbarSwitch code to send it out of
    // correct outport.
    t_flit->set_outport(outport);

    // set outvc (i.e., invc for next hop) in flit
    t_flit->set_vc(outvc);

    // decrement credit in outvc
    output_unit->decrement_credit(outvc);

    // flit ready for Switch Traversal
    t_flit->advance_stage(ST_, curTick());
    m_router->grant_switch(inport, t_flit);
    m_output_arbiter_activity++;

    if ((t_flit->get_type() == TAIL_) ||
        (t_flit->get_type() == HEAD_TAIL_)) {

        // packet-continuous variant: the tail's grant ends this
        // message's out-VC ownership -- the next head may now take the
        // VC (its flits enter the downstream shared buffer right
        // behind this tail, no free-signal round trip).  Single-flit
        // messages (HEAD_TAIL) release the ownership this same grant
        // opened above.
        if (Network::getVcSlotSharingPacketContinuous())
            output_unit->release_vc_owner(outvc, t_flit->getPacketID());

        if (!(input_unit->isReady(invc, curTick()))) {
            // This Input VC is now empty: free it.
            // VC slot-sharing: do NOT free it -- another message sharing
            // this input VC may still have flits ON THE WIRE (its head
            // arrived between/behind the granted message's flits, its
            // bodies follow this tail).  Freeing on an empty buffer is
            // only safe when the VC carries one message at a time (stock
            // wormhole / datagram).  Under slot-sharing the VC stays
            // ACTIVE forever: the IDLE state is unused (allocation is
            // credit-driven), and the head-on-ACTIVE branch in
            // InputUnit::wakeup is the norm.
            if (!Network::getVcSlotSharing())
                input_unit->set_vc_idle(invc, curTick());
        } else {
            // flit-datagram mode: the upstream streams back-to-back
            // datagram flits into this VC on credits (possibly of
            // several packets), so the next flit can already be
            // buffered when this one is granted.  Keep the VC active
            // (VirtualChannel::need_stage asserts ACTIVE while the
            // buffer holds a flit) — the free signal below tells the
            // upstream the channel carries datagram flits, which is
            // what lets the source NI append further messages to its
            // single out-VC queue behind the current one.
            //
            // VC slot-sharing mode: same situation with wormhole-typed
            // flits -- the next message's head can already be buffered
            // behind this tail.  Keep the VC active, and release THIS
            // message's out-VC mapping so the next head re-allocates
            // its own (per-message out-VC continuity: the mapping is
            // owned by the head that set it and must not leak to the
            // next message).
            panic_if(!(Network::getFlitDatagram() ||
                       Network::getVcSlotSharing()),
                     "Router[%d]: input VC %d not empty at tail grant",
                     m_router->get_id(), invc);
            if (Network::getVcSlotSharing()) {
                // release this message's context (its tail leaves this
                // router) and its out-VC mapping; the VC itself stays
                // active for the next message sharing it
                input_unit->vssErase(invc, t_flit->getPacketID());
                input_unit->grant_outvc(invc, -1);
            }
        }

        // Send a credit back
        // along with the information that this VC is now idle
        input_unit->increment_credit(invc, true, curTick());
    } else {
        // Send a credit back
        // but do not indicate that the VC is idle
        input_unit->increment_credit(invc, false, curTick());
    }

    return true;
}

void
SwitchAllocator::arbitrate_outports()
{
    // Now there are a set of input vc requests for output vcs.
    // Do arbitration on these requests
    // Independent arbiter at each output port
    for (int outport = 0; outport < m_num_outports; outport++) {
        // router_in_network unified output arbitration: the port is shared by
        // ordinary (crossbar) flits, multicast branch replicas and reduction
        // results.  At most ONE grant per port per cycle.  The class that
        // gets the first shot rotates per port per cycle (round robin over
        // Normal/Multicast/Reduction) so no class can starve the others; the
        // losing classes are retried when the winner had nothing eligible.
        const int rot = m_internal_rr[outport] % 3;
        m_internal_rr[outport] = (rot + 1) % 3;

        bool internal_granted = false;
        if (rot != 0) {
            // internal classes first, rotating which one leads
            InNetKind first = (rot == 1) ? InNetKind::Multicast
                                         : InNetKind::Reduction;
            InNetKind second = (rot == 1) ? InNetKind::Reduction
                                          : InNetKind::Multicast;
            internal_granted = grantInternal(outport, first) ||
                               grantInternal(outport, second);
        }

        int other_slots = 0;  // ordinary grants attempted this cycle
        int sent = 0;         // grants that actually put a flit on the port
        int sent_other = 0;

        while (!internal_granted && other_slots < 1) {
            int start = m_round_robin_inport[outport];

            int winner = -1;
            int winner_idx = -1;
            Tick winner_enqueue_time = MaxTick;

            for (int inport_iter = 0; inport_iter < m_num_inports;
                     inport_iter++) {
                int inport = start + inport_iter;
                if (inport >= m_num_inports)
                    inport -= m_num_inports;

                // inport has a request this cycle for outport
                const auto &reqs = m_requests[inport];
                for (int i = 0; i < (int)reqs.size(); i++) {
                    if (reqs[i].outport != outport)
                        continue;

                    if (m_switch_arbiter != ROUND_ROBIN_) {
                        // age-based: keep the inport with the oldest flit, either
                        // by local (router) age or by end-to-end (global) age.
                        int invc = reqs[i].invc;
                        Tick enqueue_time = (m_switch_arbiter == ROUTER_AGE_) ?
                            m_router->getInputUnit(inport)->get_enqueue_time(invc) :
                            m_router->getInputUnit(inport)
                                ->peekTopFlit(invc)->get_enqueue_time();
                        if (winner == -1 || enqueue_time < winner_enqueue_time) {
                            winner = inport;
                            winner_idx = i;
                            winner_enqueue_time = enqueue_time;
                        }
                    } else {
                        // round-robin: first requesting inport from the pointer
                        winner = inport;
                        winner_idx = i;
                        break; // got a input winner for this outport
                    }
                }
                if (winner != -1 && m_switch_arbiter == ROUND_ROBIN_)
                    break;
            }

            if (winner == -1)
                break;          // no request left for this port this cycle

            int inport = winner;
            int invc = m_requests[inport][winner_idx].invc;

            if (grant(inport, outport, invc)) {
                sent++;
                sent_other++;
            }

            // remove this request
            m_requests[inport].erase(m_requests[inport].begin() + winner_idx);

            // Update Round Robin pointer
            m_round_robin_inport[outport] = inport + 1;
            if (m_round_robin_inport[outport] >= m_num_inports)
                m_round_robin_inport[outport] = 0;

            // Update Round Robin pointer to the next VC
            // We do it here to keep it fair.
            // Only the VC which got switch traversal
            // is updated.
            m_round_robin_invc[inport] = invc + 1;
            if (m_round_robin_invc[inport] >= m_num_vcs)
                m_round_robin_invc[inport] = 0;

            other_slots++;  // ordinary slot: exactly one per cycle
        }

        if (!internal_granted && sent == 0) {
            internal_granted = grantInternal(outport, InNetKind::Multicast) ||
                               grantInternal(outport, InNetKind::Reduction);
        }
        if (internal_granted) {
            // The internal flit used this port's single slot: the ordinary
            // class had nothing eligible (or already had its turn), so the
            // starvation probe below must not blame the tap/ordinary split.
            sent_other++;
        }

        (void)sent;
    }
}

/*
 * A flit can be sent only if
 * (1) there is at least one free output VC at the
 *     output port (for HEAD/HEAD_TAIL),
 *  or
 * (2) if there is at least one credit (i.e., buffer slot)
 *     within the VC for BODY/TAIL flits of multi-flit packets.
 * and
 * (3) pt-to-pt ordering is not violated in ordered vnets, i.e.,
 *     there should be no other flit in this input port
 *     within an ordered vnet
 *     that arrived before this flit and is requesting the same output port.
 */

bool
SwitchAllocator::send_allowed(int inport, int invc, int outport, int outvc)
{
    // Check if outvc needed
    // Check if credit needed (for multi-flit packet)
    // Check if ordering violated (in ordered vnet)

    int vnet = get_vnet(invc);

    if (Network::getFlitDatagram()) {
        // AIGCIC_NOC flit-datagram: vcs_per_vnet == 1 (enforced at
        // init), so `outvc` is the vnet's single out-VC, used as a
        // shared credit-gated channel.  A flit may enter whenever the
        // downstream VC buffer has a free slot — no per-packet out-VC
        // allocation / idle-state gate, so one VC buffer can hold
        // flits of several packets at once.
        auto output_unit = m_router->getOutputUnit(outport);
        return output_unit->has_credit(outvc);
    }

    if (Network::getVcSlotSharing()) {
        // AIGCIC_NOC VC slot-sharing: per-message out-VC continuity (a
        // head allocated the VC at its grant and the body/tail keep it
        // via the input-VC mapping), but the VC buffer slots are shared
        // -- a head can be buffered while the previous message's flits
        // still occupy the VC.  Both gates are pure space checks: a head
        // (outvc == -1) needs ANY VC of the vnet with a free slot
        // (packet-continuous: additionally not owned by an in-flight
        // message -- that is what keeps every packet's flits contiguous
        // on the wire); a body/tail needs a credit on its own out-VC.
        auto output_unit = m_router->getOutputUnit(outport);
        if (outvc == -1)
            return output_unit->has_credit_vc(vnet);
        return output_unit->has_credit(outvc);
    }

    bool has_outvc = (outvc != -1);
    bool has_credit = false;

    auto output_unit = m_router->getOutputUnit(outport);
    if (!has_outvc) {

        // needs outvc
        // this is only true for HEAD and HEAD_TAIL flits.

        if (output_unit->has_free_vc(vnet)) {

            has_outvc = true;

            // each VC has at least one buffer,
            // so no need for additional credit check
            has_credit = true;
        }
    } else {
        int oc_state, oc_credit;
        if (!output_unit->has_credit_dbg(outvc, oc_state, oc_credit) &&
            oc_state != (int)gem5::ruby::garnet::ACTIVE_) {
            auto *in_unit = m_router->getInputUnit(inport);
            auto &tvc = in_unit->traceVc(invc);
            auto *f = in_unit->peekTopFlit(invc);
            panic("router %d: stale outvc %d (state %d credit %d) at "
                  "inport %d invc %d (trace rec %d) "
                  "flit rec %d type %d pkt %d tick %llu",
                  m_router->get_id(), outvc, oc_state, oc_credit, inport,
                  invc, tvc.rec,
                  f->get_route().trace_id, (int)f->get_type(),
                  f->getPacketID(), curTick());
        }
        has_credit = output_unit->has_credit(outvc);
    }

    // cannot send if no outvc or no credit.
    if (!has_outvc || !has_credit)
        return false;


    // protocol ordering check
    if ((m_router->get_net_ptr())->isVNetOrdered(vnet)) {
        auto input_unit = m_router->getInputUnit(inport);

        // enqueue time of this flit
        Tick t_enqueue_time = input_unit->get_enqueue_time(invc);

        // check if any other flit is ready for SA and for same output port
        // and was enqueued before this flit
        int vc_base = vnet*m_vc_per_vnet;
        for (int vc_offset = 0; vc_offset < m_vc_per_vnet; vc_offset++) {
            int temp_vc = vc_base + vc_offset;
            if (input_unit->need_stage(temp_vc, SA_, curTick()) &&
               (input_unit->get_outport(temp_vc) == outport) &&
               (input_unit->get_enqueue_time(temp_vc) < t_enqueue_time)) {
                return false;
            }
        }
    }

    return true;
}

// Assign a free VC to the winner of the output port.
int
SwitchAllocator::vc_allocate(int outport, int inport, int invc)
{
    // Select a free VC from the output port (no VC classes: every stream of
    // a vnet competes for the plain VC set of that vnet).
    // VC slot-sharing: allocate on credit availability instead of the
    // ACTIVE/IDLE gate -- any VC of the vnet with a free downstream slot
    // can carry this message (most credits first, see OutputUnit;
    // packet-continuous: owned VCs are skipped there).
    int outvc = Network::getVcSlotSharing() ?
        m_router->getOutputUnit(outport)->select_vc_with_credit(
            get_vnet(invc)) :
        m_router->getOutputUnit(outport)->select_free_vc(
            get_vnet(invc));

    // -1 = every VC of this vnet is taken at this output port right now; the
    // caller retries next cycle.
    if (outvc == -1)
        return -1;
    m_router->getInputUnit(inport)->grant_outvc(invc, outvc);
    return outvc;
}

// Wakeup the router next cycle to perform SA again
// if there are flits ready.
void
SwitchAllocator::check_for_wakeup()
{
    Tick nextCycle = m_router->clockEdge(Cycles(1));

    if (m_router->alreadyScheduled(nextCycle)) {
        return;
    }

    for (int i = 0; i < m_num_inports; i++) {
        for (int j = 0; j < m_num_vcs; j++) {
            if (m_router->getInputUnit(i)->need_stage(j, SA_, nextCycle)) {
                m_router->schedule_wakeup(Cycles(1));
                return;
            }
        }
    }
}

int
SwitchAllocator::get_vnet(int invc)
{
    int vnet = invc/m_vc_per_vnet;
    assert(vnet < m_router->get_num_vnets());
    return vnet;
}


// Clear the request vector within the allocator at end of SA-II.
// Was populated by SA-I.
void
SwitchAllocator::clear_request_vector()
{
    for (auto &r : m_requests)
        r.clear();
}

bool
SwitchAllocator::grantInternal(int outport, InNetKind kind)
{
    InternalTrafficSource *src = nullptr;
    if (kind == InNetKind::Multicast) {
        auto *mu = m_router->getMulticastUnit();
        if (!mu->enabled())
            return false;
        src = mu;
    } else if (kind == InNetKind::Reduction) {
        auto *ru = m_router->getReductionUnit();
        if (!ru->enabled())
            return false;
        src = ru;
    } else {
        return false;
    }

    if (src->empty())
        return false;

    // The unit filters its own contexts by output port and by "ready to send"
    // (out-VC/credit eligibility included); ask for at most one request so the
    // port keeps its one-flit-per-cycle rule.
    std::vector<InternalOutputRequest> reqs;
    src->collectRequests(outport, reqs, 1);
    if (reqs.empty())
        return false;

    m_internal_requests++;

    // commit() only performs the transfer when the VC/credit is really there
    // (it returns nullptr otherwise and advances no state): grant == send ==
    // commit in this synchronous switch implementation.
    flit *f = src->commit(reqs[0]);
    if (f == nullptr) {
        m_internal_stall_cycles++;
        return false;
    }

    m_output_arbiter_activity++;
    if (kind == InNetKind::Multicast)
        m_multicast_grants++;
    else
        m_reduction_grants++;
    return true;
}

void
SwitchAllocator::resetStats()
{
    m_input_arbiter_activity = 0;
    m_output_arbiter_activity = 0;
    m_internal_requests = 0;
    m_multicast_grants = 0;
    m_reduction_grants = 0;
    m_internal_stall_cycles = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
