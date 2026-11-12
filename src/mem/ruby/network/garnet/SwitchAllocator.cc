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
#include "mem/ruby/network/garnet/GarnetNetwork.hh"
#include "mem/ruby/network/garnet/InputUnit.hh"
#include "mem/ruby/network/garnet/OutputUnit.hh"
#include "mem/ruby/network/garnet/Router.hh"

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

int
SwitchAllocator::legOutport(int inport, int invc, int leg)
{
    auto *in_unit = m_router->getInputUnit(inport);
    auto &tvc = in_unit->traceVc(invc);
    if (leg < (int)tvc.copies.size()) {
        int op = tvc.copies[leg].outport;
        if (op >= 0)
            return op;
        // unresolved LOCAL (tap) leg: route through the table (same as
        // grantLeg does; the result is cached in the copy entry)
        flit *f = in_unit->peekTopFlit(invc);
        RouteInfo route = f->get_route();
        route.net_dest = tvc.copies[leg].net_dest;
        route.dest_router = m_router->get_id();
        op = m_router->route_compute(route, inport, in_unit->get_direction());
        tvc.copies[leg].outport = op;
        return op;
    }
    return in_unit->get_outport(invc);
}

int
SwitchAllocator::legOutvc(int inport, int invc, int leg)
{
    auto &tvc = m_router->getInputUnit(inport)->traceVc(invc);
    if (leg < (int)tvc.copies.size())
        return tvc.copies[leg].outvc;
    return m_router->getInputUnit(inport)->get_outvc(invc);
}

void
SwitchAllocator::arbitrate_inports()
{
    // Select a VC from each input port (and, with in-router multicast
    // replication in "parallel" mode, several legs of that VC's fan-out).
    // Non-replicating traffic produces exactly one request per input port,
    // i.e. the pre-existing behaviour.
    const int mcast_mode = m_router->get_net_ptr()->traceMcastMode();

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

            // the next send this VC needs: its pending fan-out copy first,
            // then the primary stream (leg == copies.size(); the only leg
            // of a non-replicating stream, i.e. the pre-existing case)
            auto &tvc = input_unit->traceVc(invc);
            int next_leg = tvc.nextLeg();
            if (next_leg < 0)
                continue;   // every leg of this flit already went out

            int outport = legOutport(inport, invc, next_leg);
            int outvc = legOutvc(inport, invc, next_leg);

            // check if the flit in this InputVC is allowed to be sent
            // send_allowed conditions described in that function.
            // (the required out-VC class for trace-relay streams rides
            //  along so a bend waits for its exact class)
            if (!send_allowed(inport, invc, outport, outvc, tvc.cls))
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

        auto &tvc = input_unit->traceVc(winner);
        const int ncopies = (int)tvc.copies.size();
        const int base_leg = tvc.nextLeg();
        const int last_leg = ncopies + (tvc.primary_sent ? 0 : 1);

        if (mcast_mode == 2 && ncopies > 0 && base_leg < ncopies) {
            // "parallel": request every remaining leg of this fan-out in the
            // same cycle -- all-or-nothing, so a fan-out is never split
            // across cycles.  Legs sharing an output port are left for the
            // next cycle (they cannot be granted together anyway).
            std::vector<PortRequest> reqs;
            std::vector<int> used_ports;
            bool ok = true;
            for (int leg = base_leg; leg < last_leg; leg++) {
                int op = legOutport(inport, winner, leg);
                bool dup = false;
                for (int u : used_ports) {
                    if (u == op) {
                        dup = true;
                        break;
                    }
                }
                if (dup)
                    break;      // remaining legs go in later cycles
                int ovc = legOutvc(inport, winner, leg);
                if (!send_allowed(inport, winner, op, ovc, tvc.cls)) {
                    ok = (leg > base_leg);   // first leg must be allowed
                    break;
                }
                used_ports.push_back(op);
                reqs.push_back({op, winner, leg});
            }
            if (!ok || reqs.empty())
                continue;
            m_input_arbiter_activity++;
            m_requests[inport] = reqs;
        } else {
            m_input_arbiter_activity++;
            m_requests[inport].push_back(
                {legOutport(inport, winner, base_leg), winner, base_leg});
        }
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

void
SwitchAllocator::grantLeg(int inport, int outport, int invc, int leg)
{
    auto input_unit = m_router->getInputUnit(inport);
    auto &tvc = input_unit->traceVc(invc);
    const int ncopies = (int)tvc.copies.size();
    const bool is_primary = (leg >= ncopies);

    // the leg's output port: LOCAL (tap) legs resolve here, once, through
    // the routing table -- identical to the EJECT path, so the copy leaves
    // via the Local output port that leads to the dir named by net_dest
    // (a router can carry several ports named "Local", one per ext link,
    // with different NI endpoints)
    int outport2 = outport;
    if (!is_primary && tvc.copies[leg].outport < 0) {
        flit *f = input_unit->peekTopFlit(invc);
        RouteInfo route = f->get_route();
        route.net_dest = tvc.copies[leg].net_dest;
        route.dest_router = m_router->get_id();
        outport2 = m_router->route_compute(route, inport,
                                           input_unit->get_direction());
        tvc.copies[leg].outport = outport2;
    }
    auto output_unit = m_router->getOutputUnit(outport2);

    // output VC of this leg: the VC-level one for the primary stream, a
    // per-copy VC (allocated on this copy's first send) for a replica
    int outvc;
    int dest, tid;
    NetDest net_dest;
    if (is_primary) {
        outvc = input_unit->get_outvc(invc);
        if (outvc == -1) {
            outvc = vc_allocate(outport, inport, invc);
        }
        dest = tvc.dest;
        tid = tvc.rec;
    } else {
        outvc = tvc.copies[leg].outvc;
        if (outvc == -1) {
            // each leg allocates its own class: row legs (cls 0) and col legs
            // (cls 1) live in disjoint VC sets, so a cross-axis replica holds
            // one VC in each dimension without creating a two-dimensional
            // wait (the row->col upgrade is the only cross-class edge)
            outvc = output_unit->select_free_vc(get_vnet(invc),
                                                tvc.copies[leg].cls);
            panic_if(outvc == -1, "router %d: no free outvc for multicast "
                     "copy leg %d at outport %d (cls %d)",
                     m_router->get_id(), leg, outport,
                     tvc.copies[leg].cls);
            tvc.copies[leg].outvc = outvc;
        }
        dest = tvc.copies[leg].dest;
        tid = tvc.copies[leg].rec;
        net_dest = tvc.copies[leg].net_dest;
    }

    // Every leg is sent as its own flit object (the output units hold raw
    // pointers, so replicas cannot share one object, and each replica needs
    // its own Message object for the per-message enqueue bookkeeping).  The
    // flit at the VC head is popped only once *every* leg of it went out --
    // that keeps the copies and the primary independent of the order in
    // which the output ports arbitrate them (in "parallel" mode the primary
    // may well be granted before a copy).
    //
    // A non-replicating stream keeps the pre-existing behaviour exactly: the
    // head flit itself is moved out and the VC is released right away.
    const bool replicating = tvc.replicating();
    flit *t_flit;
    if (!replicating) {
        t_flit = input_unit->getTopFlit(invc);
    } else {
        flit *orig = input_unit->peekTopFlit(invc);
        const MsgPtr &om = orig->get_msg_ptr();
        t_flit = orig->clone(om ? om->clone() : MsgPtr());
    }

    // this leg's identity / destination travels with the flit (the primary
    // route was already rewritten at head arrival, the copies carry their own)
    RouteInfo route = t_flit->get_route();
    route.trace_id = tid;
    route.dest_router = dest;
    if (!is_primary)
        route.net_dest = net_dest;
    t_flit->set_route(route);

    DPRINTF(RubyNetwork, "SwitchAllocator at Router %d "
                         "granted outvc %d at outport %d "
                         "to invc %d at inport %d (leg %d%s) to flit %s at "
                         "cycle: %lld\n",
            m_router->get_id(), outvc,
            m_router->getPortDirectionName(output_unit->get_direction()),
            invc,
            m_router->getPortDirectionName(input_unit->get_direction()),
            leg, is_primary ? " primary" : " copy",
            *t_flit, m_router->curCycle());

    // Update outport field in the flit since this is
    // used by CrossbarSwitch code to send it out of
    // correct outport.
    t_flit->set_outport(outport2);

    // set outvc (i.e., invc for next hop) in flit
    t_flit->set_vc(outvc);

    // decrement credit in outvc
    output_unit->decrement_credit(outvc);

    // flit ready for Switch Traversal
    t_flit->advance_stage(ST_, curTick());
    m_router->grant_switch(inport, t_flit);
    m_output_arbiter_activity++;

    if (replicating) {
        // account this leg
        if (is_primary)
            tvc.primary_sent = true;
        else
            tvc.copy_pos++;

        if (!tvc.flitDone())
            return;   // more legs of this flit still owe a send

        // every leg went out: release the input-VC slot of the head flit
        flit *orig = input_unit->getTopFlit(invc);
        const bool tail = (orig->get_type() == TAIL_) ||
                          (orig->get_type() == HEAD_TAIL_);
        if (tail) {
            assert(!(input_unit->isReady(invc, curTick())));
            input_unit->set_vc_idle(invc, curTick());
            input_unit->increment_credit(invc, true, curTick());
            tvc.copies.clear();
        } else {
            input_unit->increment_credit(invc, false, curTick());
        }
        tvc.copy_pos = 0;
        tvc.primary_sent = false;
        // the head flit was never sent itself: every leg went out as a clone
        delete orig;
        return;
    }

    // ---- pre-existing path: the head flit itself left the input VC ----
    if ((t_flit->get_type() == TAIL_) ||
        (t_flit->get_type() == HEAD_TAIL_)) {

        // This Input VC should now be empty
        assert(!(input_unit->isReady(invc, curTick())));

        // Free this VC
        input_unit->set_vc_idle(invc, curTick());

        // Send a credit back
        // along with the information that this VC is now idle
        input_unit->increment_credit(invc, true, curTick());
    } else {
        // Send a credit back
        // but do not indicate that the VC is idle
        input_unit->increment_credit(invc, false, curTick());
    }
}

void
SwitchAllocator::arbitrate_outports()
{
    // Now there are a set of input vc requests for output vcs.
    // Do arbitration on these requests
    // Independent arbiter at each output port
    for (int outport = 0; outport < m_num_outports; outport++) {
        int start = m_round_robin_inport[outport];

        int winner = -1;
        int winner_idx = -1;
        Tick winner_enqueue_time = MaxTick;

        for (int inport_iter = 0; inport_iter < m_num_inports;
                 inport_iter++) {
            int inport = start + inport_iter;
            if (inport >= m_num_inports)
                inport -= m_num_inports;

            // inport has a request this cycle for outport (one per leg in
            // in-router replication mode, exactly one otherwise)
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
            continue;

        int inport = winner;
        int invc = m_requests[inport][winner_idx].invc;
        int leg = m_requests[inport][winner_idx].leg;

        grantLeg(inport, outport, invc, leg);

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
SwitchAllocator::send_allowed(int inport, int invc, int outport, int outvc,
                              int req_cls)
{
    // Check if outvc needed
    // Check if credit needed (for multi-flit packet)
    // Check if ordering violated (in ordered vnet)

    int vnet = get_vnet(invc);
    bool has_outvc = (outvc != -1);
    bool has_credit = false;

    auto output_unit = m_router->getOutputUnit(outport);
    if (!has_outvc) {

        // needs outvc
        // this is only true for HEAD and HEAD_TAIL flits.

        if (output_unit->has_free_vc(vnet, req_cls)) {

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
                  "inport %d invc %d (trace rec %d cls %d) "
                  "flit rec %d type %d pkt %d tick %llu",
                  m_router->get_id(), outvc, oc_state, oc_credit, inport,
                  invc, tvc.rec, tvc.cls,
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
    // Select a free VC from the output port. Trace-relay streams carry a
    // required dateline class in their input-VC state (-1 = unconstrained).
    int cls = m_router->getInputUnit(inport)->traceVc(invc).cls;
    int outvc =
        m_router->getOutputUnit(outport)->select_free_vc(get_vnet(invc), cls);

    // has to get a valid VC since it checked before performing SA
    assert(outvc != -1);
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

void
SwitchAllocator::resetStats()
{
    m_input_arbiter_activity = 0;
    m_output_arbiter_activity = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
