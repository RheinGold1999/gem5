/*
 * Copyright (c) 2020 Advanced Micro Devices, Inc.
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


#include "mem/ruby/network/garnet/NetworkInterface.hh"

#include <cassert>
#include <cmath>

#include "base/cast.hh"
#include "base/cprintf.hh"
#include "base/statistics.hh"
#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/MessageBuffer.hh"
#include "mem/ruby/network/Network.hh"
#include "mem/ruby/network/garnet/Credit.hh"
#include "mem/ruby/network/garnet/flitBuffer.hh"
#include "mem/ruby/slicc_interface/Message.hh"
#include "mem/ruby/system/RubySystem.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

NetworkInterface::NetworkInterface(const Params &p)
  : ClockedObject(p), Consumer(this), m_id(p.id),
    m_virtual_networks(p.virt_nets), m_ni_out_latency(p.ni_out_latency),
    m_vc_per_vnet(0),
    m_vc_allocator(m_virtual_networks, 0),
    m_deadlock_threshold(p.garnet_deadlock_threshold),
    vc_busy_counter(m_virtual_networks, 0)
{
    m_last_src_wakeup_cycle = -1;
    m_src_tail_accounted = 0;
    m_stall_count.resize(m_virtual_networks);
    niOutVcs.resize(0);

    m_src_idle.resize(m_virtual_networks, 0);
    m_src_xfer.resize(m_virtual_networks, 0);
    m_src_busy.resize(m_virtual_networks, 0);
    m_src_backlog.resize(m_virtual_networks, 0);
}

void
NetworkInterface::regStats()
{
    ClockedObject::regStats();

    m_src_idle_cycles
        .init(m_virtual_networks)
        .name(name() + ".ni_src_idle_cycles")
        .flags(statistics::pdf | statistics::oneline)
        ;

    m_src_xfer_cycles
        .init(m_virtual_networks)
        .name(name() + ".ni_src_xfer_cycles")
        .flags(statistics::pdf | statistics::oneline)
        ;

    m_src_busy_cycles
        .init(m_virtual_networks)
        .name(name() + ".ni_src_busy_cycles")
        .flags(statistics::pdf | statistics::oneline)
        ;

    m_src_backlog_msgs
        .init(m_virtual_networks)
        .name(name() + ".ni_src_backlog_msgs")
        .flags(statistics::pdf | statistics::oneline)
        ;

    for (int i = 0; i < m_virtual_networks; i++) {
        m_src_idle_cycles.subname(i, csprintf("vnet-%i", i));
        m_src_xfer_cycles.subname(i, csprintf("vnet-%i", i));
        m_src_busy_cycles.subname(i, csprintf("vnet-%i", i));
        m_src_backlog_msgs.subname(i, csprintf("vnet-%i", i));
    }
}

void
NetworkInterface::resetStats()
{
    ClockedObject::resetStats();

    for (int i = 0; i < m_virtual_networks; i++) {
        m_src_idle[i] = 0;
        m_src_xfer[i] = 0;
        m_src_busy[i] = 0;
        m_src_backlog[i] = 0;
    }
    m_last_src_wakeup_cycle = -1;
    m_src_tail_accounted = 0;
}

void
NetworkInterface::collateStats()
{
    // Close out the trailing dormant stretch: the cycles after the last
    // wakeup up to now (dump time) had no ready message at any vnet (the
    // NI only sleeps when checkReschedule finds nothing pending, and
    // MessageBuffer::enqueue schedules this NI exactly at a message's
    // ready time) - IDLE for every served vnet. Idempotent across
    // multiple dumps: m_src_tail_accounted remembers how much of the
    // current trailing stretch was already folded in.
    const int64_t now_cycle = curTick() / clockPeriod();
    if (now_cycle > m_last_src_wakeup_cycle) {
        const int64_t tail_total = now_cycle - m_last_src_wakeup_cycle - 1;
        const int64_t tail_new = tail_total - m_src_tail_accounted;
        if (tail_new > 0) {
            for (int vnet = 0; vnet < inNode_ptr.size(); ++vnet) {
                if (inNode_ptr[vnet] != nullptr) {
                    m_src_idle[vnet] += tail_new;
                }
            }
            m_src_tail_accounted = tail_total;
        }
    }

    for (int i = 0; i < m_virtual_networks; i++) {
        m_src_idle_cycles[i] = m_src_idle[i];
        m_src_xfer_cycles[i] = m_src_xfer[i];
        m_src_busy_cycles[i] = m_src_busy[i];
        m_src_backlog_msgs[i] = m_src_backlog[i];
    }
}

void
NetworkInterface::addInPort(NetworkLink *in_link,
                              CreditLink *credit_link)
{
    InputPort *newInPort = new InputPort(in_link, credit_link);
    inPorts.push_back(newInPort);
    DPRINTF(RubyNetwork, "Adding input port:%s with vnets %s\n",
    in_link->name(), newInPort->printVnets());

    in_link->setLinkConsumer(this);
    credit_link->setSourceQueue(newInPort->outCreditQueue(), this);
    if (m_vc_per_vnet != 0) {
        in_link->setVcsPerVnet(m_vc_per_vnet);
        credit_link->setVcsPerVnet(m_vc_per_vnet);
    }

}

void
NetworkInterface::addOutPort(NetworkLink *out_link,
                             CreditLink *credit_link,
                             SwitchID router_id, uint32_t consumerVcs)
{
    OutputPort *newOutPort = new OutputPort(out_link, credit_link, router_id);
    outPorts.push_back(newOutPort);

    assert(consumerVcs > 0);
    // We are not allowing different physical links to have different vcs
    // If it is required that the Network Interface support different VCs
    // for every physical link connected to it. Then they need to change
    // the logic within outport and inport.
    if (niOutVcs.size() == 0) {
        m_vc_per_vnet = consumerVcs;
        int m_num_vcs = consumerVcs * m_virtual_networks;
        niOutVcs.resize(m_num_vcs);
        outVcState.reserve(m_num_vcs);
        m_ni_out_vcs_enqueue_time.resize(m_num_vcs);
        // instantiating the NI flit buffers
        for (int i = 0; i < m_num_vcs; i++) {
            m_ni_out_vcs_enqueue_time[i] = Tick(INFINITE_);
            outVcState.emplace_back(i, m_net_ptr, consumerVcs);
        }

        // Reset VC Per VNET for input links already instantiated
        for (auto &iPort: inPorts) {
            NetworkLink *inNetLink = iPort->inNetLink();
            inNetLink->setVcsPerVnet(m_vc_per_vnet);
            credit_link->setVcsPerVnet(m_vc_per_vnet);
        }
    } else {
        fatal_if(consumerVcs != m_vc_per_vnet,
        "%s: Connected Physical links have different vc requests: %d and %d\n",
        name(), consumerVcs, m_vc_per_vnet);
    }

    DPRINTF(RubyNetwork, "OutputPort:%s Vnet: %s\n",
    out_link->name(), newOutPort->printVnets());

    out_link->setSourceQueue(newOutPort->outFlitQueue(), this);
    out_link->setVcsPerVnet(m_vc_per_vnet);
    credit_link->setLinkConsumer(this);
    credit_link->setVcsPerVnet(m_vc_per_vnet);
}

void
NetworkInterface::addNode(std::vector<MessageBuffer *>& in,
                          std::vector<MessageBuffer *>& out)
{
    inNode_ptr = in;
    outNode_ptr = out;

    for (auto& it : in) {
        if (it != nullptr) {
            it->setConsumer(this);
        }
    }
}

void
NetworkInterface::dequeueCallback()
{
    // An output MessageBuffer has dequeued something this cycle and there
    // is now space to enqueue a stalled message. However, we cannot wake
    // on the same cycle as the dequeue. Schedule a wake at the soonest
    // possible time (next cycle).
    scheduleEventAbsolute(clockEdge(Cycles(1)));
}

void
NetworkInterface::incrementStats(flit *t_flit, bool msg_complete)
{
    int vnet = t_flit->get_vnet();

    // Latency
    m_net_ptr->increment_received_flits(vnet);
    Tick network_delay =
        t_flit->get_dequeue_time() -
        t_flit->get_enqueue_time() - cyclesToTicks(Cycles(1));
    Tick src_queueing_delay = t_flit->get_src_delay();
    Tick dest_queueing_delay = (curTick() - t_flit->get_dequeue_time());
    Tick queueing_delay = src_queueing_delay + dest_queueing_delay;

    m_net_ptr->increment_flit_network_latency(network_delay, vnet);
    m_net_ptr->increment_flit_queueing_latency(queueing_delay, vnet);
    m_net_ptr->increment_flit_dest_queueing(dest_queueing_delay, vnet);

    // Whole lifetime of this flit: source-NI message enqueue (msg time) ->
    // dest-NI dequeue + drain of the dest-NI out queue. network_delay had
    // the final link cycle subtracted, so add it back: sum = curTick() -
    // msg_ptr->getTime(). Used for the flit_lifetime median/p75/max stats.
    Tick flit_lifetime = src_queueing_delay + network_delay +
        dest_queueing_delay + cyclesToTicks(Cycles(1));
    m_net_ptr->increment_flit_lifetime(flit_lifetime, vnet);

    // NETWORK-part distribution (links + router pipelines, incl. the
    // source-NI VC wait for credits) for the median/p75/max stats.
    // Sampled WITHOUT the final-link cycle that lifetime adds back, so
    // the distribution is consistent with average_flit_network_latency.
    m_net_ptr->increment_flit_network_dist(network_delay, vnet);

    if (msg_complete) {
        m_net_ptr->increment_received_packets(vnet);
        m_net_ptr->increment_packet_network_latency(network_delay, vnet);
        m_net_ptr->increment_packet_queueing_latency(queueing_delay, vnet);
    }

    // Hops
    m_net_ptr->increment_total_hops(t_flit->get_route().hops_traversed);
}

/*
 * The NI wakeup checks whether there are any ready messages in the protocol
 * buffer. If yes, it picks that up, flitisizes it into a number of flits and
 * puts it into an output buffer and schedules the output link. On a wakeup
 * it also checks whether there are flits in the input link. If yes, it picks
 * them up and if the flit is a tail, the NI inserts the corresponding message
 * into the protocol buffer. It also checks for credits being sent by the
 * downstream router.
 */

void
NetworkInterface::wakeup()
{
    std::ostringstream oss;
    for (auto &oPort: outPorts) {
        oss << oPort->routerID() << "[" << oPort->printVnets() << "] ";
    }
    DPRINTF(RubyNetwork, "Network Interface %d connected to router:%s "
            "woke up. Period: %ld\n", m_id, oss.str(), clockPeriod());

    assert(curTick() == clockEdge());
    MsgPtr msg_ptr;
    Tick curTime = clockEdge();

    // Cycles this NI slept since the previous wakeup are IDLE for every
    // vnet it serves (see the class comment on the boundary states).
    const int64_t now_cycle = curTick() / clockPeriod();
    if (now_cycle > m_last_src_wakeup_cycle) {
        // A collateStats() (stats dump) may already have folded the
        // trailing dormant stretch into m_src_idle; do not re-count it.
        const uint64_t gap = now_cycle - m_last_src_wakeup_cycle - 1;
        const uint64_t new_gap = (gap > (uint64_t)m_src_tail_accounted)
            ? gap - (uint64_t)m_src_tail_accounted : 0;
        m_src_tail_accounted = 0;   // superseded by this wakeup's gap
        for (int vnet = 0; vnet < inNode_ptr.size(); ++vnet) {
            if (inNode_ptr[vnet] != nullptr) {
                m_src_idle[vnet] += new_gap;
            }
        }
    }
    m_last_src_wakeup_cycle = now_cycle;

    // Checking for messages coming from the protocol
    // can pick up a message/cycle for each virtual net
    for (int vnet = 0; vnet < inNode_ptr.size(); ++vnet) {
        MessageBuffer *b = inNode_ptr[vnet];
        if (b == nullptr) {
            continue;
        }

        if (b->isReady(curTime)) { // Is there a message waiting
            // Heap occupancy incl. not-yet-ready messages (the NI serves
            // 1 msg/cycle/vnet, so pending-1 messages are not attempted
            // this cycle = NI-side serialization backlog).
            const unsigned pending = b->getSize(curTime);
            msg_ptr = b->peekMsgPtr();
            if (flitisizeMessage(msg_ptr, vnet)) {
                b->dequeue(curTime);
                // flit-datagram accounts the door at the FLIT level (see
                // the pass after scheduleOutputLink()); admission into
                // the FIFO is unconditional there.
                if (!Network::getFlitDatagram())
                    m_src_xfer[vnet]++;
            } else {
                // No free output VC: the network refused the head message
                // (credit starvation = backpressure at the injection door).
                if (!Network::getFlitDatagram())
                    m_src_busy[vnet]++;
            }
            if (pending > 1) {
                m_src_backlog[vnet] += pending - 1;
            }
        } else {
            if (!Network::getFlitDatagram())
                m_src_idle[vnet]++;
        }
    }

    scheduleOutputLink();

    // flit-datagram / VC slot-sharing door accounting (flit level):
    // admission into the door FIFO is credit-unconstrained, so the
    // message-level counters above would read 100% XFER and hide the
    // real backpressure.  XFER = a flit left the Local link this cycle;
    // BUSY = flits queued but credit-blocked (the true door
    // backpressure); IDLE = the door FIFO is empty.  m_dgram_sent_mask
    // is set by scheduleOutputPort.  (datagram: vcs_per_vnet == 1 so
    // the vnet has one FIFO; slot-sharing: any VC of the vnet may hold
    // queued flits.)
    if (Network::getFlitDatagram() || Network::getVcSlotSharing()) {
        for (int vnet = 0; vnet < inNode_ptr.size(); ++vnet) {
            if (inNode_ptr[vnet] == nullptr)
                continue;
            if (m_dgram_sent_mask & (1u << vnet)) {
                m_src_xfer[vnet]++;
            } else {
                bool any_queued = false;
                for (int i = 0; i < m_vc_per_vnet && !any_queued; i++)
                    any_queued =
                        niOutVcs[vnet*m_vc_per_vnet + i].getSize() > 0;
                if (any_queued)
                    m_src_busy[vnet]++;
                else
                    m_src_idle[vnet]++;
            }
        }
        m_dgram_sent_mask = 0;
    }

    // Check if there are flits stalling a virtual channel. Track if a
    // message is enqueued to restrict ejection to one message per cycle.
    checkStallQueue();

    /*********** Check the incoming flit link **********/
    DPRINTF(RubyNetwork, "Number of input ports: %d\n", inPorts.size());
    for (auto &iPort: inPorts) {
        NetworkLink *inNetLink = iPort->inNetLink();
        // One flit per cycle per in-port (the pre-existing rate): fork copies
        // are ordinary packets emitted by the multicast engine -- a tap copy
        // is either an engine branch or a copybuf FIFO read, never a widened
        // link admission.
        int others = iPort->messageEnqueuedThisCycle ? 1 : 0;
        while (inNetLink->isReady(curTick())) {
            if (others >= 1)
                break;
            flit *t_flit = inNetLink->consumeLink();
            DPRINTF(RubyNetwork, "Recieved flit:%s\n", *t_flit);
            assert(t_flit->m_width == iPort->bitWidth());

            int vnet = t_flit->get_vnet();
            t_flit->set_dequeue_time(curTick());

            // Decide whether this flit completes its message.  Stock
            // wormhole: the TAIL/HEAD_TAIL typed flit does.  In
            // flit-datagram mode every flit is typed HEAD_TAIL_ and the
            // flits of one transfer may arrive out of order (each takes
            // an independent out-VC); the NI never buffers the
            // non-completing flits (every flit carries the whole message
            // pointer), so count per message and deliver when the last
            // flit lands.
            bool msg_complete;
            if (Network::getFlitDatagram() && t_flit->get_size() > 1) {
                const void *key = t_flit->get_msg_ptr().get();
                auto it = m_dgram_pending.find(key);
                if (it == m_dgram_pending.end()) {
                    it = m_dgram_pending.emplace(
                            key, t_flit->get_size()).first;
                }
                msg_complete = (--it->second == 0);
                if (msg_complete)
                    m_dgram_pending.erase(it);
            } else {
                msg_complete = (t_flit->get_type() == TAIL_ ||
                                t_flit->get_type() == HEAD_TAIL_);
            }

            // If the message's last flit is received, enqueue into the
            // protocol buffers if space is available. Otherwise, exchange
            // non-completing flits for credits.
            if (msg_complete) {
                if (!iPort->messageEnqueuedThisCycle &&
                    outNode_ptr[vnet]->areNSlotsAvailable(1, curTime)) {
                    // Space is available. Enqueue to protocol buffer.
                    outNode_ptr[vnet]->enqueue(t_flit->get_msg_ptr(), curTime,
                                               cyclesToTicks(Cycles(1)),
                                               m_net_ptr->getRandomization(),
                                               m_net_ptr->getWarmupEnabled());

                    // Simply send a credit back since we are not buffering
                    // this flit in the NI
                    Credit *cFlit = new Credit(t_flit->get_vc(),
                                               true, curTick());
                    iPort->sendCredit(cFlit);
                    // Update stats and delete flit pointer
                    incrementStats(t_flit, true);
                    delete t_flit;
                    iPort->messageEnqueuedThisCycle = true;
                } else {
                    // No space available- Place tail flit in stall queue and
                    // set up a callback for when protocol buffer is dequeued.
                    // Stat update and flit pointer deletion will occur upon
                    // unstall.
                    iPort->m_stall_queue.push_back(t_flit);
                    m_stall_count[vnet]++;

                    outNode_ptr[vnet]->registerDequeueCallback([this]() {
                        dequeueCallback(); });
                }
            } else {
                // Non-completing flit. Send back a credit but not VC free
                // signal.
                Credit *cFlit = new Credit(t_flit->get_vc(), false,
                                               curTick());
                // Simply send a credit back since we are not buffering
                // this flit in the NI
                iPort->sendCredit(cFlit);

                // Update stats and delete flit pointer.
                incrementStats(t_flit, false);
                delete t_flit;
            }

            others++;
        }
    }

    /****************** Check the incoming credit link *******/

    for (auto &oPort: outPorts) {
        CreditLink *inCreditLink = oPort->inCreditLink();
        if (inCreditLink->isReady(curTick())) {
            Credit *t_credit = (Credit*) inCreditLink->consumeLink();
            outVcState[t_credit->get_vc()].increment_credit();
            if (t_credit->is_free_signal()) {
                outVcState[t_credit->get_vc()].setState(IDLE_,
                    curTick());
            }
            delete t_credit;
        }
    }


    // It is possible to enqueue multiple outgoing credit flits if a message
    // was unstalled in the same cycle as a new message arrives. In this
    // case, we should schedule another wakeup to ensure the credit is sent
    // back.
    for (auto &iPort: inPorts) {
        if (iPort->outCreditQueue()->getSize() > 0) {
            DPRINTF(RubyNetwork, "Sending a credit %s via %s at %ld\n",
            *(iPort->outCreditQueue()->peekTopFlit()),
            iPort->outCreditLink()->name(), clockEdge(Cycles(1)));
            iPort->outCreditLink()->
                scheduleEventAbsolute(clockEdge(Cycles(1)));
        }
    }
    checkReschedule();
}

void
NetworkInterface::checkStallQueue()
{
    // Check all stall queues.
    // There is one stall queue for each input link
    for (auto &iPort: inPorts) {
        iPort->messageEnqueuedThisCycle = false;
        Tick curTime = clockEdge();

        if (!iPort->m_stall_queue.empty()) {
            for (auto stallIter = iPort->m_stall_queue.begin();
                 stallIter != iPort->m_stall_queue.end(); ) {
                flit *stallFlit = *stallIter;
                int vnet = stallFlit->get_vnet();

                // If we can now eject to the protocol buffer,
                // send back credits
                if (outNode_ptr[vnet]->areNSlotsAvailable(1,
                    curTime)) {
                    outNode_ptr[vnet]->enqueue(stallFlit->get_msg_ptr(),
                        curTime, cyclesToTicks(Cycles(1)),
                        m_net_ptr->getRandomization(),
                        m_net_ptr->getWarmupEnabled());

                    // Send back a credit with free signal now that the
                    // VC is no longer stalled.
                    Credit *cFlit = new Credit(stallFlit->get_vc(), true,
                                                   curTick());
                    iPort->sendCredit(cFlit);

                    // Update Stats
                    incrementStats(stallFlit, true);

                    // Flit can now safely be deleted and removed from stall
                    // queue
                    delete stallFlit;
                    iPort->m_stall_queue.erase(stallIter);
                    m_stall_count[vnet]--;

                    // If there are no more stalled messages for this vnet, the
                    // callback on it's MessageBuffer is not needed.
                    if (m_stall_count[vnet] == 0)
                        outNode_ptr[vnet]->unregisterDequeueCallback();

                    iPort->messageEnqueuedThisCycle = true;
                    break;
                } else {
                    ++stallIter;
                }
            }
        }
    }
}

// Embed the protocol message into flits
bool
NetworkInterface::flitisizeMessage(MsgPtr msg_ptr, int vnet)
{
    Message *net_msg_ptr = msg_ptr.get();
    NetDest net_msg_dest = net_msg_ptr->getDestination();

    // gets all the destinations associated with this message.
    std::vector<NodeID> dest_nodes = net_msg_dest.getAllDest();

    // Number of flits is dependent on the link bandwidth available.
    // This is expressed in terms of bytes/cycle or the flit size
    OutputPort *oPort = getOutportForVnet(vnet);
    assert(oPort);
    // Payload bytes for this message.  A data-category message with an
    // explicit DataLength (burst) overrides the size implied by
    // MessageSizeType; 0 keeps the legacy behaviour (control_msg_size /
    // data_msg_size).  Control categories never honour DataLength: a
    // burst GETX carries the burst size only so the directory can size
    // the DATA reply, and must itself stay one control flit.
    uint32_t msg_bytes =
        m_net_ptr->MessageSizeType_to_int(net_msg_ptr->getMessageSize());
    const int data_length = net_msg_ptr->getDataLength();
    switch (net_msg_ptr->getMessageSize()) {
      case MessageSizeType_Data:
      case MessageSizeType_Response_Data:
      case MessageSizeType_ResponseLocal_Data:
      case MessageSizeType_ResponseL2hit_Data:
      case MessageSizeType_Writeback_Data:
        if (data_length > 0) {
            msg_bytes = (uint32_t)data_length;
        }
        break;
      default:
        break;
    }
    int num_flits = (int)divCeil((float)msg_bytes, (float)oPort->bitWidth());

    // AIGCIC_NOC opt-in: in data_header_flit mode a data-class message
    // pays one extra flit for the message header (stock-gem5 style),
    // i.e. ceil(payload / flit_size) + 1. Payload accounting (msg_bytes,
    // flit::msgSize) stays payload-only; control categories are never
    // enlarged.
    if (m_net_ptr->getDataHeaderFlit()) {
        switch (net_msg_ptr->getMessageSize()) {
          case MessageSizeType_Data:
          case MessageSizeType_Response_Data:
          case MessageSizeType_ResponseLocal_Data:
          case MessageSizeType_ResponseL2hit_Data:
          case MessageSizeType_Writeback_Data:
            num_flits += 1;
            break;
          default:
            break;
        }
    }

    DPRINTF(RubyNetwork, "Message Size:%d vnet:%d bitWidth:%d flits:%d\n",
        msg_bytes, vnet, oPort->bitWidth(), num_flits);

    // loop to convert all multicast messages into unicast messages
    for (int ctr = 0; ctr < dest_nodes.size(); ctr++) {

        // this will return a free output virtual channel
        int vc = calculateVC(vnet, net_msg_ptr->getTraceId() >= 0);

        if (vc == -1) {
            return false ;
        }
        MsgPtr new_msg_ptr = msg_ptr->clone();
        NodeID destID = dest_nodes[ctr];

        Message *new_net_msg_ptr = new_msg_ptr.get();
        if (dest_nodes.size() > 1) {
            NetDest personal_dest(m_net_ptr->getRubySystem());
            for (int m = 0; m < (int) MachineType_NUM; m++) {
                if ((destID >= MachineType_base_number((MachineType) m)) &&
                    destID < MachineType_base_number((MachineType) (m+1))) {
                    // calculating the NetDest associated with this destID
                    personal_dest.clear();
                    MachineID
                        tempID; // because ISO C++ forbids compound-literals...
                    tempID.type = (MachineType)m;
                    tempID.num =
                        destID - MachineType_base_number((MachineType)m);
                    personal_dest.add(tempID);
                    new_net_msg_ptr->getDestination() = personal_dest;
                    break;
                }
            }
            net_msg_dest.removeNetDest(personal_dest);
            // removing the destination from the original message to reflect
            // that a message with this particular destination has been
            // flitisized and an output vc is acquired
            net_msg_ptr->getDestination().removeNetDest(personal_dest);
        }

        // Embed Route into the flits
        // NetDest format is used by the routing table
        // Custom routing algorithms just need destID

        RouteInfo route;
        route.vnet = vnet;
        route.net_dest = new_net_msg_ptr->getDestination();
        route.src_ni = m_id;
        route.src_router = oPort->routerID();
        route.dest_ni = destID;
        route.dest_router = m_net_ptr->get_router_id(destID, vnet);
        // trace replay record index (-1 for non-trace traffic); the router
        // hook keys its relay plan on it
        route.trace_id = new_net_msg_ptr->getTraceId();

        // initialize hops_traversed to -1
        // so that the first router increments it to 0
        route.hops_traversed = -1;

        m_net_ptr->increment_injected_packets(vnet);
        m_net_ptr->update_traffic_distribution(route, new_net_msg_ptr);
        int packet_id = m_net_ptr->getNextPacketID();
        for (int i = 0; i < num_flits; i++) {
            m_net_ptr->increment_injected_flits(vnet);
            flit *fl = new flit(packet_id,
                i, vc, vnet, route, num_flits, new_msg_ptr,
                msg_bytes, oPort->bitWidth(), curTick());

            fl->set_src_delay(curTick() - msg_ptr->getTime());
            niOutVcs[vc].insert(fl);
            DPRINTF(RubyNetwork, "Creating flit: %s\n", (*fl));
        }

        m_ni_out_vcs_enqueue_time[vc] = curTick();
        // flit-datagram / VC slot-sharing: the door VC is a shared,
        // credit-gated FIFO.  Admission must depend on downstream buffer
        // space only (the credit check in scheduleOutputPort), never on
        // the one-unacked-message ACTIVE/IDLE handshake -- with it a
        // single-flit message serializes the door to one message per
        // free-signal round trip.  Keep the out-VC IDLE so calculateVC
        // always admits; the per-flit free signals then only refresh
        // credits (and the state, harmlessly).
        // slot-sharing keeps per-message VC continuity: every flit of
        // THIS message rides the picked VC in FIFO order; the next
        // message may be appended behind it in the same FIFO.
        if (!Network::getFlitDatagram() && !Network::getVcSlotSharing())
            outVcState[vc].setState(ACTIVE_, curTick());
    }
    return true ;
}

// Looking for a free output vc.
// There is no VC-class mapping: in-router fork (the multicast engine) is the
// only replication, and a branch allocates a plain free VC of its vnet
// (OutputUnit::select_free_vc(vnet)).  Injection is therefore unconstrained
// for every stream -- trace and synthetic alike -- and the channel dependency
// graph is validated per window by the plan compiler's CDG check.
int
NetworkInterface::calculateVC(int vnet, bool trace)
{
    // 'trace' no longer implies a class restriction; kept in the signature
    // because callers pass it and future policy may key on it again.
    (void)trace;

    // AIGCIC_NOC VC slot-sharing: every VC of the vnet is a shared,
    // credit-gated FIFO.  The door admits on FIFO capacity -- the whole
    // message rides the round-robin pick (per-message VC continuity;
    // packet-continuous keeps it contiguous there too: the NI out-VC
    // FIFO queues whole messages back-to-back), and the credit check at
    // send time handles the backpressure.  Same space-driven semantics
    // as flit-datagram, but message-granular.
    if (Network::getVcSlotSharing()) {
        int delta = m_vc_allocator[vnet];
        m_vc_allocator[vnet]++;
        if (m_vc_allocator[vnet] == m_vc_per_vnet)
            m_vc_allocator[vnet] = 0;
        vc_busy_counter[vnet] = 0;
        return ((vnet*m_vc_per_vnet) + delta);
    }

    for (int i = 0; i < m_vc_per_vnet; i++) {
        int delta = m_vc_allocator[vnet];
        m_vc_allocator[vnet]++;
        if (m_vc_allocator[vnet] == m_vc_per_vnet)
            m_vc_allocator[vnet] = 0;

        if (outVcState[(vnet*m_vc_per_vnet) + delta].isInState(
                    IDLE_, curTick())) {
            vc_busy_counter[vnet] = 0;
            return ((vnet*m_vc_per_vnet) + delta);
        }
    }

    vc_busy_counter[vnet] += 1;
    panic_if(vc_busy_counter[vnet] > m_deadlock_threshold,
        "%s: Possible network deadlock in vnet: %d at time: %llu \n",
        name(), vnet, curTick());

    return -1;
}

void
NetworkInterface::scheduleOutputPort(OutputPort *oPort)
{
   int vc = oPort->vcRoundRobin();

   for (int i = 0; i < niOutVcs.size(); i++) {
       vc++;
       if (vc == niOutVcs.size())
           vc = 0;

       int t_vnet = get_vnet(vc);
       if (oPort->isVnetSupported(t_vnet)) {
           // model buffer backpressure
           if (niOutVcs[vc].isReady(curTick()) &&
               outVcState[vc].has_credit()) {

               bool is_candidate_vc = true;
               int vc_base = t_vnet * m_vc_per_vnet;

               if (m_net_ptr->isVNetOrdered(t_vnet)) {
                   for (int vc_offset = 0; vc_offset < m_vc_per_vnet;
                        vc_offset++) {
                       int t_vc = vc_base + vc_offset;
                       if (niOutVcs[t_vc].isReady(curTick())) {
                           if (m_ni_out_vcs_enqueue_time[t_vc] <
                               m_ni_out_vcs_enqueue_time[vc]) {
                               is_candidate_vc = false;
                               break;
                           }
                       }
                   }
               }
               if (!is_candidate_vc)
                   continue;

               // Update the round robin arbiter
               oPort->vcRoundRobin(vc);

               outVcState[vc].decrement_credit();

               // Just removing the top flit
               flit *t_flit = niOutVcs[vc].getTopFlit();
               t_flit->set_time(clockEdge(m_ni_out_latency));

               // Scheduling the flit
               scheduleFlit(t_flit);

               if (Network::getFlitDatagram() ||
                   Network::getVcSlotSharing())
                   m_dgram_sent_mask |= (1u << t_vnet);

               if (t_flit->is_msg_tail()) {
                   m_ni_out_vcs_enqueue_time[vc] = Tick(INFINITE_);
               }

               // Done with this port, continue to schedule
               // other ports
               return;
           }
       }
   }
}



/** This function looks at the NI buffers
 *  if some buffer has flits which are ready to traverse the link in the next
 *  cycle, and the downstream output vc associated with this flit has buffers
 *  left, the link is scheduled for the next cycle
 */

void
NetworkInterface::scheduleOutputLink()
{
    // Schedule each output link
    for (auto &oPort: outPorts) {
        scheduleOutputPort(oPort);
    }
}

NetworkInterface::InputPort *
NetworkInterface::getInportForVnet(int vnet)
{
    for (auto &iPort : inPorts) {
        if (iPort->isVnetSupported(vnet)) {
            return iPort;
        }
    }

    return nullptr;
}

/*
 * This function returns the outport which supports the given vnet.
 * Currently, HeteroGarnet does not support multiple outports to
 * support same vnet. Thus, this function returns the first-and
 * only outport which supports the vnet.
 */
NetworkInterface::OutputPort *
NetworkInterface::getOutportForVnet(int vnet)
{
    for (auto &oPort : outPorts) {
        if (oPort->isVnetSupported(vnet)) {
            return oPort;
        }
    }

    return nullptr;
}
void
NetworkInterface::scheduleFlit(flit *t_flit)
{
    OutputPort *oPort = getOutportForVnet(t_flit->get_vnet());

    if (oPort) {
        DPRINTF(RubyNetwork, "Scheduling at %s time:%ld flit:%s Message:%s\n",
        oPort->outNetLink()->name(), clockEdge(m_ni_out_latency),
        *t_flit, *(t_flit->get_msg_ptr()));
        oPort->outFlitQueue()->insert(t_flit);
        oPort->outNetLink()->scheduleEventAbsolute(
            clockEdge(m_ni_out_latency));
        return;
    }

    panic("No output port found for vnet:%d\n", t_flit->get_vnet());
    return;
}

int
NetworkInterface::get_vnet(int vc)
{
    for (int i = 0; i < m_virtual_networks; i++) {
        if (vc >= (i*m_vc_per_vnet) && vc < ((i+1)*m_vc_per_vnet)) {
            return i;
        }
    }
    fatal("Could not determine vc");
}


// Wakeup the NI in the next cycle if there are waiting
// messages in the protocol buffer, or waiting flits in the
// output VC buffer.
// Also check if we have to reschedule because of a clock period
// difference.
void
NetworkInterface::checkReschedule()
{
    for (const auto& it : inNode_ptr) {
        if (it == nullptr) {
            continue;
        }

        while (it->isReady(clockEdge())) { // Is there a message waiting
            scheduleEvent(Cycles(1));
            return;
        }
    }

    for (auto& ni_out_vc : niOutVcs) {
        if (ni_out_vc.isReady(clockEdge(Cycles(1)))) {
            scheduleEvent(Cycles(1));
            return;
        }
    }

    // Check if any input links have flits to be popped.
    // This can happen if the links are operating at
    // a higher frequency.
    for (auto &iPort : inPorts) {
        NetworkLink *inNetLink = iPort->inNetLink();
        if (inNetLink->isReady(curTick())) {
            scheduleEvent(Cycles(1));
            return;
        }
    }

    for (auto &oPort : outPorts) {
        CreditLink *inCreditLink = oPort->inCreditLink();
        if (inCreditLink->isReady(curTick())) {
            scheduleEvent(Cycles(1));
            return;
        }
    }
}

void
NetworkInterface::print(std::ostream& out) const
{
    out << "[Network Interface]";
}

bool
NetworkInterface::functionalRead(Packet *pkt, WriteMask &mask)
{
    bool read = false;
    for (auto& ni_out_vc : niOutVcs) {
        if (ni_out_vc.functionalRead(pkt, mask))
            read = true;
    }

    for (auto &oPort: outPorts) {
        if (oPort->outFlitQueue()->functionalRead(pkt, mask))
            read = true;
    }

    return read;
}

uint32_t
NetworkInterface::functionalWrite(Packet *pkt)
{
    uint32_t num_functional_writes = 0;
    for (auto& ni_out_vc : niOutVcs) {
        num_functional_writes += ni_out_vc.functionalWrite(pkt);
    }

    for (auto &oPort: outPorts) {
        num_functional_writes += oPort->outFlitQueue()->functionalWrite(pkt);
    }
    return num_functional_writes;
}

int
NetworkInterface::MachineType_base_number(const MachineType& obj)
{
    return m_net_ptr->getRubySystem()->MachineType_base_number(obj);
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
