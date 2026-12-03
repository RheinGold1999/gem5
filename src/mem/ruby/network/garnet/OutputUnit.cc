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


#include "mem/ruby/network/garnet/OutputUnit.hh"

#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/Network.hh"
#include "mem/ruby/network/garnet/Credit.hh"
#include "mem/ruby/network/garnet/CreditLink.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/network/garnet/flitBuffer.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

OutputUnit::OutputUnit(int id, PortDirection direction, Router *router,
  uint32_t consumerVcs)
  : Consumer(router), m_router(router), m_id(id), m_direction(direction),
    m_vc_per_vnet(consumerVcs)
{
    const int m_num_vcs = consumerVcs * m_router->get_num_vnets();
    outVcState.reserve(m_num_vcs);
    for (int i = 0; i < m_num_vcs; i++) {
        outVcState.emplace_back(i, m_router->get_net_ptr(), consumerVcs);
    }

    // AIGCIC_NOC VC slot-sharing, packet-continuous variant:
    // per out-VC packet ownership, -1 = free.
    m_vc_owner_pkt.assign(m_num_vcs, -1);
}

void
OutputUnit::decrement_credit(int out_vc)
{
    DPRINTF(RubyNetwork, "Router %d OutputUnit %s decrementing credit:%d for "
            "outvc %d at time: %lld for %s\n", m_router->get_id(),
            m_router->getPortDirectionName(get_direction()),
            outVcState[out_vc].get_credit_count(),
            out_vc, m_router->curCycle(), m_credit_link->name());

    outVcState[out_vc].decrement_credit();
}

void
OutputUnit::increment_credit(int out_vc)
{
    DPRINTF(RubyNetwork, "Router %d OutputUnit %s incrementing credit:%d for "
            "outvc %d at time: %lld from:%s\n", m_router->get_id(),
            m_router->getPortDirectionName(get_direction()),
            outVcState[out_vc].get_credit_count(),
            out_vc, m_router->curCycle(), m_credit_link->name());

    outVcState[out_vc].increment_credit();
}

// Check if the output VC (i.e., input VC at next router)
// has free credits (i..e, buffer slots).
// This is tracked by OutVcState
bool
OutputUnit::has_credit(int out_vc)
{
    // AIGCIC_NOC flit-datagram / VC slot-sharing: the ACTIVE/IDLE state is
    // bypassed (datagram: the state is advisory between per-flit free
    // signals; slot-sharing: a previous message's free signal can mark the
    // VC IDLE while the current message is mid-flight on it), so the
    // state says nothing about credit availability.
    if (!Network::getFlitDatagram() && !Network::getVcSlotSharing())
        assert(outVcState[out_vc].isInState(ACTIVE_, curTick()));
    return outVcState[out_vc].has_credit();
}

// Diagnostic variant: returns the credit state without asserting.
bool
OutputUnit::has_credit_dbg(int out_vc, int &state, int &credit)
{
    auto &vc = outVcState[out_vc];
    credit = vc.get_credit_count();
    state = vc.isInState(IDLE_, curTick()) ? (int)IDLE_
          : vc.isInState(VC_AB_, curTick()) ? (int)VC_AB_
          : vc.isInState(ACTIVE_, curTick()) ? (int)ACTIVE_
          : -1;
    return state == (int)ACTIVE_ && vc.has_credit();
}


// Check if the output port (i.e., input port at next router) has free VCs.
bool
OutputUnit::has_free_vc(int vnet)
{
    int vc_base = vnet*m_vc_per_vnet;
    for (int vc = vc_base; vc < vc_base + m_vc_per_vnet; vc++) {
        if (is_vc_idle(vc, curTick()))
            return true;
    }

    return false;
}

// Class-restricted variant for trace replay (XY classes: the class must
// never decrease along a path, so a bend waits for its exact class rather
// than drifting into a lower one).
//
// Class -> VC mapping (offsets RELATIVE TO THE VNET BASE): class 0 (row
// legs) takes the even offsets 0,2,4,... and class 1 (col legs) the odd
// offsets 1,3,5,... of the same vnet.  With vcs_per_vnet = 2*Q each class
// owns Q VCs; the mapping only ever touches offsets < 2*ceil(cls/2)+1 <=
// vcs_per_vnet, so vcs_per_vnet = 2 is the minimal configuration and any
// even count gives both classes equal depth (an odd count silently halves
// the deeper class, which the trace driver forbids).
bool
OutputUnit::has_free_vc(int vnet, int cls)
{
    if (cls < 0) {
        return has_free_vc(vnet);
    }
    const int base = vnet*m_vc_per_vnet + cls;
    for (int vc = base; vc < (vnet+1)*m_vc_per_vnet; vc += 2) {
        if (is_vc_idle(vc, curTick()))
            return true;
    }
    return false;
}

// Assign a free output VC to the winner of Switch Allocation
int
OutputUnit::select_free_vc(int vnet)
{
    int vc_base = vnet*m_vc_per_vnet;
    for (int vc = vc_base; vc < vc_base + m_vc_per_vnet; vc++) {
        if (is_vc_idle(vc, curTick())) {
            outVcState[vc].setState(ACTIVE_, curTick());
            return vc;
        }
    }

    return -1;
}

// AIGCIC_NOC VC slot-sharing: a head flit allocates an out-VC on credit
// availability -- any VC of the vnet whose downstream buffer has a free
// slot (the ACTIVE/IDLE one-message-per-VC gate is what slot-sharing
// removes).  Picks the VC with the MOST credits so concurrent messages
// spread across the vnet's VCs; ties go to the lowest index (kept
// deterministic).  The state is set ACTIVE purely for bookkeeping -- it
// is advisory in this mode (a previous message's free signal may mark it
// IDLE again mid-flight).
bool
OutputUnit::has_credit_vc(int vnet)
{
    int vc_base = vnet*m_vc_per_vnet;
    for (int vc = vc_base; vc < vc_base + m_vc_per_vnet; vc++) {
        if (outVcState[vc].has_credit() &&
            // packet-continuous: a VC owned by an in-flight message is
            // mid-packet -- a new head must wait for the owner's tail
            // grant before its own flits may enter the wire stream
            (!Network::getVcSlotSharingPacketContinuous() ||
             m_vc_owner_pkt[vc] == -1))
            return true;
    }
    return false;
}

int
OutputUnit::select_vc_with_credit(int vnet)
{
    int vc_base = vnet*m_vc_per_vnet;
    int best = -1;
    int best_credit = 0;
    for (int vc = vc_base; vc < vc_base + m_vc_per_vnet; vc++) {
        // packet-continuous: skip VCs owned by an in-flight message --
        // allocating one would interleave two messages on the wire
        if (Network::getVcSlotSharingPacketContinuous() &&
            m_vc_owner_pkt[vc] != -1)
            continue;
        int c = outVcState[vc].get_credit_count();
        if (c > best_credit) {
            best = vc;
            best_credit = c;
        }
    }
    if (best != -1)
        outVcState[best].setState(ACTIVE_, curTick());
    return best;
}

// AIGCIC_NOC VC slot-sharing, packet-continuous variant: release the
// out-VC a message has owned since its head grant (called from the tail's
// SA grant -- the next head may take the VC on the following cycle; its
// flits enter the downstream shared buffer right behind this tail).
void
OutputUnit::release_vc_owner(int vc, int pkt)
{
    panic_if(m_vc_owner_pkt[vc] != pkt,
             "Router[%d]: out-VC %d owned by packet %d, tail grant of "
             "packet %d tried to release it",
             m_router->get_id(), vc, m_vc_owner_pkt[vc], pkt);
    m_vc_owner_pkt[vc] = -1;
}

// Class-restricted variant: class 0 = even offsets, class 1 = odd offsets
// (relative to the vnet base); -1 = unconstrained.
int
OutputUnit::select_free_vc(int vnet, int cls)
{
    if (cls < 0) {
        return select_free_vc(vnet);
    }
    const int base = vnet*m_vc_per_vnet + cls;
    for (int vc = base; vc < (vnet+1)*m_vc_per_vnet; vc += 2) {
        if (is_vc_idle(vc, curTick())) {
            outVcState[vc].setState(ACTIVE_, curTick());
            return vc;
        }
    }
    return -1;
}

/*
 * The wakeup function of the OutputUnit reads the credit signal from the
 * downstream router for the output VC (i.e., input VC at downstream router).
 * It increments the credit count in the appropriate output VC state.
 * If the credit carries is_free_signal as true,
 * the output VC is marked IDLE.
 */

void
OutputUnit::wakeup()
{
    if (m_credit_link->isReady(curTick())) {
        Credit *t_credit = (Credit*) m_credit_link->consumeLink();
        increment_credit(t_credit->get_vc());

        if (t_credit->is_free_signal()) {
            DPRINTF(RubyNetwork, "freesig router %d outport %d(%s) "
                    "vc %d tick %llu\n", m_router->get_id(), m_id,
                    m_direction, t_credit->get_vc(), curTick());
            set_vc_state(IDLE_, t_credit->get_vc(), curTick());
        }

        delete t_credit;

        if (m_credit_link->isReady(curTick())) {
            scheduleEvent(Cycles(1));
        }
    }
}

flitBuffer*
OutputUnit::getOutQueue()
{
    return &outBuffer;
}

void
OutputUnit::set_out_link(NetworkLink *link)
{
    m_out_link = link;
}

void
OutputUnit::set_credit_link(CreditLink *credit_link)
{
    m_credit_link = credit_link;
}

void
OutputUnit::insert_flit(flit *t_flit)
{
    outBuffer.insert(t_flit);
    m_out_link->scheduleEventAbsolute(m_router->clockEdge(Cycles(1)));
}

bool
OutputUnit::functionalRead(Packet *pkt, WriteMask &mask)
{
    return outBuffer.functionalRead(pkt, mask);
}

uint32_t
OutputUnit::functionalWrite(Packet *pkt)
{
    return outBuffer.functionalWrite(pkt);
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
