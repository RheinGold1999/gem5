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


#include "mem/ruby/network/garnet/Router.hh"

#include <algorithm>
#include <cmath>

#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/garnet/CreditLink.hh"
#include "mem/ruby/network/garnet/GarnetNetwork.hh"
#include "mem/ruby/network/garnet/InputUnit.hh"
#include "mem/ruby/network/garnet/NetworkLink.hh"
#include "mem/ruby/network/garnet/OutputUnit.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

// Empirical quantile of a SORTED sample, linear interpolation between
// adjacent order statistics (numpy's default): q*(n-1) -> floor/ceil mix.
static double
quantile(const std::vector<uint16_t>& sorted, double q)
{
    const size_t n = sorted.size();
    assert(n > 0);
    double idx = q * (n - 1);
    size_t lo = (size_t)std::floor(idx);
    size_t hi = (size_t)std::ceil(idx);
    if (lo == hi)
        return sorted[lo];
    double frac = idx - lo;
    return sorted[lo] + frac * (sorted[hi] - sorted[lo]);
}

namespace {
// There is no VC-class mapping: a multicast branch takes a plain free output
// VC of its vnet, so it needs at least two VCs per vnet to stay off the VC
// the primary stream owns.  Kept out of the fatal_if() condition text on
// purpose: that text becomes part of the message format.
bool
badMulticastVcs(int vcs_per_vnet)
{
    return vcs_per_vnet < 2;
}
} // anonymous namespace

Router::Router(const Params &p)
  : BasicRouter(p), Consumer(this), m_latency(p.latency),
    m_virtual_networks(p.virt_nets), m_vc_per_vnet(p.vcs_per_vnet),
    m_num_vcs(m_virtual_networks * m_vc_per_vnet), m_bit_width(p.width),
    m_network_ptr(nullptr), routingUnit(this), switchAllocator(this),
    crossbarSwitch(this)
{
    m_input_unit.clear();
    m_output_unit.clear();
    m_flit_lat_count = 0;
    m_flit_lat_max = 0;
    m_flit_lat_samples.clear();

    // ---- router_in_network units -----------------------------------------
    // Constructed always, enabled by params.  With both params off they are
    // inert: no flit carries InNetKind != None, so no code path consults
    // them and the router behaves exactly like stock Garnet.
    MulticastParams mp;
    mp.enabled = p.enable_multicast;
    mp.buffer_capacity = p.multicast_buffer_capacity;
    mp.max_packet_flits = p.multicast_max_packet_flits;
    mp.max_flows = p.multicast_max_flows;
    mp.max_packets = p.multicast_max_packets;
    mp.max_branches = p.multicast_max_branches;
    mp.flow_buffer_quota = p.multicast_flow_buffer_quota;
    mp.max_outstanding_flits = p.multicast_max_outstanding_flits;
    mp.buffer_read_ports = p.multicast_buffer_read_ports;
    mp.admission_policy = p.multicast_admission_policy;
    mp.tap_abandon_cycles = p.multicast_tap_abandon_cycles;
    mp.fork_mode = p.multicast_fork_mode;
    mp.branch_fifo_size = p.multicast_branch_fifo_size;
    m_multicast_unit = std::make_unique<MulticastUnit>(this, mp);

    ReductionParams rp;
    rp.enabled = p.enable_reduction;
    rp.max_contexts = p.reduction_max_contexts;
    rp.operand_buffer_bytes = p.reduction_operand_buffer_bytes;
    rp.max_packet_flits = p.reduction_max_packet_flits;
    rp.max_contributors = p.reduction_max_contributors;
    rp.enable_local_contributor = p.reduction_enable_local_contributor;
    if (rp.enabled && !p.reduction_tree_config.empty()) {
        std::string err;
        if (!parseReductionTreeConfig(p.reduction_tree_config, rp.trees, err))
            fatal("Router %d: bad reduction_tree_config: %s", m_id, err);
    }
    m_reduction_unit = std::make_unique<ReductionUnit>(this, rp);

    // A multicast branch allocates a plain free output VC of its vnet; with
    // vcs_per_vnet == 1 it has to share the primary stream's single VC, and
    // the resulting Local<->network hold-and-wait is not proven deadlock
    // free.  Keep the gate; --allow-unsafe-vcs1 bypasses it for analysis.
    const bool unsafe_vcs = badMulticastVcs(m_vc_per_vnet);
    fatal_if(p.enable_multicast && unsafe_vcs && !p.allow_unsafe_vcs1,
             "enable_multicast requires vcs_per_vnet >= 2 (got %d); "
             "pass --allow-unsafe-vcs1 to bypass for deadlock analysis only",
             m_vc_per_vnet);
    warn_if(p.enable_multicast && p.allow_unsafe_vcs1 && unsafe_vcs &&
            m_id == 0,
            "enable_multicast at vcs_per_vnet=%d is UNSAFE: a multicast "
            "branch and the primary stream of the same vnet share the single "
            "output VC (Local<->network loop); deadlock likely",
            m_vc_per_vnet);
    fatal_if(p.trace_tap_branch && !p.enable_multicast,
             "trace_tap_branch requires enable_multicast: the tap copy is an "
             "extra LOCAL branch of the fork buffer");

    // Private-fork safety envelope.  A branch FIFO shorter than the longest
    // packet can fill mid-packet; the arriving flit then waits until EVERY
    // branch FIFO has a free slot, which is a (bounded) conjunction across
    // branches again -- the very structure private mode removes.  Measured at
    // vcs_per_vnet=1 this closes a cycle (7 of 8 dense windows froze), while
    // any size >= multicast_max_packet_flits never stalls (all 8 pass).
    const int fifo = p.multicast_branch_fifo_size > 0 ?
                     (int)p.multicast_branch_fifo_size :
                     (int)p.multicast_max_packet_flits;
    warn_if(m_id == 0 && p.enable_multicast &&
            p.multicast_fork_mode == "private" &&
            fifo < (int)p.multicast_max_packet_flits,
            "multicast private fork mode with branch_fifo_size=%d < "
            "max_packet_flits=%d: a branch FIFO can fill mid-packet and the "
            "arrival then waits for ALL branch FIFOs (a bounded conjunction); "
            "this has been measured to deadlock at vcs_per_vnet=1.  Prefer "
            "branch_fifo_size >= max_packet_flits (0 = auto).",
            fifo, (int)p.multicast_max_packet_flits);
}

void
Router::init()
{
    BasicRouter::init();

    switchAllocator.init();
    crossbarSwitch.init();
    m_multicast_unit->init();
    m_reduction_unit->init();
}

void
Router::wakeup()
{
    DPRINTF(RubyNetwork, "Router %d woke up\n", m_id);
    assert(clockEdge() == curTick());

    // check for incoming flits
    for (int inport = 0; inport < m_input_unit.size(); inport++) {
        m_input_unit[inport]->wakeup();
    }

    // check for incoming credits
    // Note: the credit update is happening before SA
    // buffer turnaround time =
    //     credit traversal (1-cycle) + SA (1-cycle) + Link Traversal (1-cycle)
    // if we want the credit update to take place after SA, this loop should
    // be moved after the SA request
    for (int outport = 0; outport < m_output_unit.size(); outport++) {
        m_output_unit[outport]->wakeup();
    }

    // Switch Allocation
    switchAllocator.wakeup();

    // Switch Traversal
    crossbarSwitch.wakeup();

    // trace_tap_copybuf: the local out NI reads every copy buffer once per
    // cycle (one flit per buffer), in parallel with the ordinary Local port.
    if (m_network_ptr->traceTapCopyBuf())
        drainTapCopy();

    // router_in_network occupancy sampling.  Router::wakeup is event driven,
    // so these averages are over active wakeups (documented in the unit
    // stats description), not over all simulated cycles.
    m_multicast_unit->sampleStats();
    m_reduction_unit->sampleStats();
}

void
Router::addInPort(PortDirection inport_dirn,
                  NetworkLink *in_link, CreditLink *credit_link)
{
    fatal_if(in_link->bitWidth != m_bit_width, "Widths of link %s(%d)does"
            " not match that of Router%d(%d). Consider inserting SerDes "
            "Units.", in_link->name(), in_link->bitWidth, m_id, m_bit_width);

    int port_num = m_input_unit.size();
    InputUnit *input_unit = new InputUnit(port_num, inport_dirn, this);

    input_unit->set_in_link(in_link);
    input_unit->set_credit_link(credit_link);
    in_link->setLinkConsumer(this);
    in_link->setVcsPerVnet(get_vc_per_vnet());
    credit_link->setSourceQueue(input_unit->getCreditQueue(), this);
    credit_link->setVcsPerVnet(get_vc_per_vnet());

    m_input_unit.push_back(std::shared_ptr<InputUnit>(input_unit));

    routingUnit.addInDirection(inport_dirn, port_num);
}

void
Router::addOutPort(PortDirection outport_dirn,
                   NetworkLink *out_link,
                   std::vector<NetDest>& routing_table_entry, int link_weight,
                   CreditLink *credit_link, uint32_t consumerVcs)
{
    fatal_if(out_link->bitWidth != m_bit_width, "Widths of units do not match."
            " Consider inserting SerDes Units");

    int port_num = m_output_unit.size();
    OutputUnit *output_unit = new OutputUnit(port_num, outport_dirn, this,
                                             consumerVcs);

    output_unit->set_out_link(out_link);
    output_unit->set_credit_link(credit_link);
    credit_link->setLinkConsumer(this);
    credit_link->setVcsPerVnet(consumerVcs);
    out_link->setSourceQueue(output_unit->getOutQueue(), this);
    out_link->setVcsPerVnet(consumerVcs);

    m_output_unit.push_back(std::shared_ptr<OutputUnit>(output_unit));

    // Record which vnets this port's link serves (an empty routing-table
    // entry means the link does not carry that vnet -- see Topology.cc's
    // per-link linkRoute).  With one link per direction (stock fabrics)
    // every vnet bit is set and the mask is never consulted.
    m_outport_vnet_mask.emplace_back();
    for (int v = 0; v < routing_table_entry.size(); v++)
        m_outport_vnet_mask.back().push_back(
            !routing_table_entry[v].isEmpty());

    routingUnit.addRoute(routing_table_entry);
    routingUnit.addWeight(link_weight);
    routingUnit.addOutDirection(outport_dirn, port_num);
}

PortDirection
Router::getOutportDirection(int outport)
{
    return m_output_unit[outport]->get_direction();
}

// ---- trace replay helpers ----

bool
Router::traceEnabled() const
{
    return m_network_ptr && m_network_ptr->traceReplay() &&
           m_network_ptr->traceReplay()->enabled();
}

TraceReplay::HookResult
Router::traceHook(int inport, int vc, int trace_id, flit *t_flit)
{
    return m_network_ptr->traceReplay()->hook(this, inport, vc, trace_id,
                                       t_flit);
}

int
Router::traceExpectedFlits(int trace_id) const
{
    return m_network_ptr->traceReplay()->expectedFlits(trace_id);
}

TraceReplay::ReductionHint
Router::traceReductionHint(int router_id, int trace_id) const
{
    return m_network_ptr->traceReplay()->reductionHint(router_id, trace_id);
}

void
Router::traceReductionEmitted(uint64_t reduction_id)
{
    m_network_ptr->traceReplay()->reductionEmitted(reduction_id);
}

void
Router::traceArrival(int inport, int vc, int trace_id)
{
    m_network_ptr->traceReplay()->onArrival(m_id, inport, vc, trace_id, this);
}

int
Router::traceOutportForNext(int next_router, int vnet) const
{
    const int cols = m_network_ptr->getNumCols();
    const int my_row = m_id / cols;
    const int my_col = m_id % cols;
    const int n_row = next_router / cols;
    const int n_col = next_router % cols;
    PortDirection dirn;
    // plan continuations are single hops: exactly one axis moves.
    // next == this router => the Local output port (toward this router's
    // NI, i.e. an in-router tap/eject leg).
    if (n_row == my_row && n_col == my_col) {
        dirn = "Local";
    } else if (n_col != my_col) {
        dirn = (n_col > my_col) ? "East" : "West";
    } else {
        dirn = (n_row > my_row) ? "North" : "South";
    }
    // Multi-channel fabrics put several parallel ports on one direction
    // (one per channel); pick the one that serves the flit's vnet.  Pass 1
    // with vnet < 0 (or when no port claims the vnet) falls back to the
    // legacy first-match, which is exact on single-link fabrics.
    int fallback = -1;
    for (size_t p = 0; p < m_output_unit.size(); p++) {
        if (m_output_unit[p]->get_direction() != dirn)
            continue;
        if (fallback < 0)
            fallback = (int)p;
        if (vnet < 0 || (vnet < (int)m_outport_vnet_mask[p].size() &&
                         m_outport_vnet_mask[p][vnet]))
            return (int)p;
    }
    if (fallback >= 0)
        return fallback;
    panic("Router %d: no output port %s toward router %d",
          m_id, dirn, next_router);
}

PortDirection
Router::getInportDirection(int inport)
{
    return m_input_unit[inport]->get_direction();
}

int
Router::route_compute(RouteInfo route, int inport, PortDirection inport_dirn)
{
    return routingUnit.outportCompute(route, inport, inport_dirn);
}

void
Router::grant_switch(int inport, flit *t_flit)
{
    crossbarSwitch.update_sw_winner(inport, t_flit);
}


bool
Router::pushTapCopy(int inport, flit *head)
{
    assert(m_network_ptr->traceTapCopyBuf());
    // `head` is the head flit of the tapped stream at this input port (the
    // hook is called after it was consumed off the input VC, so the caller
    // hands the flit over instead of peeking -- peeking an empty VC there
    // would read a garbage pointer).
    if (head == nullptr || inport < 0 ||
        inport >= (int)m_input_unit.size())
        return false;
    if (m_tap_copy_fifos.size() < m_input_unit.size())
        m_tap_copy_fifos.resize(m_input_unit.size());

    std::deque<flit *> &fifo = m_tap_copy_fifos[inport];
    if ((int)fifo.size() >= m_network_ptr->traceTapCopyBufDepth()) {
        // A copy never back-pressures the primary stream: the FIFO drops.
        m_network_ptr->noteTapCopyDropped();
        return false;
    }

    // The copy is a standalone HEAD_TAIL flit carrying its OWN Message: it
    // must not alias the primary stream's message, which keeps travelling.
    MsgPtr om = head->get_msg_ptr();
    flit *copy = head->clone(om ? om->clone() : MsgPtr());
    copy->set_type(HEAD_TAIL_);
    // Stamp the hook cycle: this is also the arrival time the NI read latency
    // is measured from.
    copy->set_enqueue_time(curTick());
    fifo.push_back(copy);
    m_network_ptr->noteTapCopyQueued((int)fifo.size());
    // Drain one flit per buffer per cycle: make sure this router wakes up.
    schedule_wakeup(Cycles(1));
    return true;
}

void
Router::drainTapCopy()
{
    // This IS the local out NI reading the copy buffers: one flit out of every
    // non-empty input-port FIFO per cycle, in parallel with (and independent
    // of) the ordinary 1 flit/cycle Local port.  The copy leaves the system
    // here -- it takes no out-VC, no credit and no protocol-buffer slot, so
    // the primary stream cannot be delayed by a pending copy.
    bool pending = false;
    for (int inport = 0; inport < (int)m_tap_copy_fifos.size(); inport++) {
        std::deque<flit *> &fifo = m_tap_copy_fifos[inport];
        if (fifo.empty())
            continue;
        flit *copy = fifo.front();
        if (copy->get_enqueue_time() >= curTick()) {
            // Hooked this very cycle: the NI read slot is one per cycle, so
            // the earliest read is the next one (latency >= 1 cycle).
            pending = true;
            continue;
        }
        fifo.pop_front();
        const int bytes = copy->msgSize;
        const Tick latency = ticksToCycles(curTick() -
                                           copy->get_enqueue_time());
        m_network_ptr->noteTapCopyRead(bytes, latency);
        delete copy;
        if (!fifo.empty())
            pending = true;  // one flit per buffer per cycle
    }
    if (pending)
        schedule_wakeup(Cycles(1));
}

void
Router::schedule_wakeup(Cycles time)
{
    // wake up after time cycles
    scheduleEvent(time);
}

std::string
Router::getPortDirectionName(PortDirection direction)
{
    // PortDirection is actually a string
    // If not, then this function should add a switch
    // statement to convert direction to a string
    // that can be printed out
    return direction;
}

void
Router::regStats()
{
    BasicRouter::regStats();

    m_buffer_reads
        .name(name() + ".buffer_reads")
        .flags(statistics::nozero)
    ;

    m_buffer_writes
        .name(name() + ".buffer_writes")
        .flags(statistics::nozero)
    ;

    m_crossbar_activity
        .name(name() + ".crossbar_activity")
        .flags(statistics::nozero)
    ;

    m_sw_input_arbiter_activity
        .name(name() + ".sw_input_arbiter_activity")
        .flags(statistics::nozero)
    ;

    m_sw_output_arbiter_activity
        .name(name() + ".sw_output_arbiter_activity")
        .flags(statistics::nozero)
    ;

    m_flit_router_latency_count
        .name(name() + ".flit_router_latency_count")
    ;

    m_flit_router_latency_max
        .name(name() + ".flit_router_latency_max")
    ;

    m_flit_router_latency_median
        .name(name() + ".flit_router_latency_median")
    ;

    m_flit_router_latency_p75
        .name(name() + ".flit_router_latency_p75")
    ;

    m_out_arb_internal_requests
        .name(name() + ".out_arb_internal_requests")
        .flags(statistics::nozero)
        .desc("router_in_network: multicast/reduction requests offered to an "
              "output port, summed over the cycle-rotating class arbitration")
    ;
    m_out_arb_multicast_grants
        .name(name() + ".out_arb_multicast_grants")
        .flags(statistics::nozero)
    ;
    m_out_arb_reduction_grants
        .name(name() + ".out_arb_reduction_grants")
        .flags(statistics::nozero)
    ;
    m_out_arb_internal_stall_cycles
        .name(name() + ".out_arb_internal_stall_cycles")
        .flags(statistics::nozero)
        .desc("router_in_network: internal grant attempts that found no "
              "out-VC/credit and were retried (Grant != Send evidence)")
    ;

    if (m_multicast_unit->enabled())
        m_multicast_unit->regStats(name());
    if (m_reduction_unit->enabled())
        m_reduction_unit->regStats(name());
}

void
Router::collateStats()
{
    for (int j = 0; j < m_virtual_networks; j++) {
        for (int i = 0; i < m_input_unit.size(); i++) {
            m_buffer_reads += m_input_unit[i]->get_buf_read_activity(j);
            m_buffer_writes += m_input_unit[i]->get_buf_write_activity(j);
        }
    }

    m_sw_input_arbiter_activity = switchAllocator.get_input_arbiter_activity();
    m_sw_output_arbiter_activity =
        switchAllocator.get_output_arbiter_activity();
    m_crossbar_activity = crossbarSwitch.get_crossbar_activity();

    m_out_arb_internal_requests = switchAllocator.get_internal_requests();
    m_out_arb_multicast_grants = switchAllocator.get_multicast_grants();
    m_out_arb_reduction_grants = switchAllocator.get_reduction_grants();
    m_out_arb_internal_stall_cycles =
        switchAllocator.get_internal_stall_cycles();

    m_flit_router_latency_count = m_flit_lat_count;
    m_flit_router_latency_max =
        m_flit_lat_count ? m_flit_lat_max : 0;
    // Median / p75: sort the samples once and linearly interpolate between
    // adjacent order statistics (standard empirical quantile, type "linear",
    // same as numpy's default). Sample of the collected residence latencies,
    // in units of 1 network cycle.
    std::vector<uint16_t>& s = m_flit_lat_samples;
    std::sort(s.begin(), s.end());
    m_flit_router_latency_median =
        m_flit_lat_count ? quantile(s, 0.5) : 0;
    m_flit_router_latency_p75 =
        m_flit_lat_count ? quantile(s, 0.75) : 0;

    m_multicast_unit->collateStats();
    m_reduction_unit->collateStats();
}

void
Router::resetStats()
{
    for (int i = 0; i < m_input_unit.size(); i++) {
            m_input_unit[i]->resetStats();
    }

    crossbarSwitch.resetStats();
    switchAllocator.resetStats();

    m_flit_lat_count = 0;
    m_flit_lat_max = 0;
    m_flit_lat_samples.clear();

    m_multicast_unit->resetStats();
    m_reduction_unit->resetStats();
}

void
Router::grant_internal_switch(InNetKind kind, flit *t_flit)
{
    // The units already own the out-VC (allocated, credit decremented) and
    // have stamped outport/vc/route/ST_ on the flit; here it just enters its
    // output port's internal crossbar slot.  kind is kept for accounting /
    // future per-class slots.
    (void)kind;
    assert(t_flit->get_outport() >= 0 &&
           t_flit->get_outport() < get_num_outports());
    crossbarSwitch.update_sw_winner_internal(t_flit->get_outport(), t_flit);
    schedule_wakeup(Cycles(1));
}

int
Router::netDestOutport(int vnet, const NetDest& dest)
{
    return routingUnit.lookupRoutingTable(vnet, dest);
}

void
Router::printFaultVector(std::ostream& out)
{
    int temperature_celcius = BASELINE_TEMPERATURE_CELCIUS;
    int num_fault_types = m_network_ptr->fault_model->number_of_fault_types;
    auto fault_vector = std::make_unique<float[]>(num_fault_types);
    get_fault_vector(temperature_celcius, fault_vector.get());
    out << "Router-" << m_id << " fault vector: " << std::endl;
    for (int i = 0; i < num_fault_types; i++) {
        out << " - probability of ("
            << m_network_ptr->fault_model->fault_type_to_string(i)
            << ") = "
            << fault_vector[i] << std::endl;
    }
}

void
Router::printAggregateFaultProbability(std::ostream& out)
{
    int temperature_celcius = BASELINE_TEMPERATURE_CELCIUS;
    float aggregate_fault_prob;
    get_aggregate_fault_probability(temperature_celcius,
                                    &aggregate_fault_prob);
    out << "Router-" << m_id << " fault probability: ";
    out << aggregate_fault_prob << std::endl;
}

bool
Router::functionalRead(Packet *pkt, WriteMask &mask)
{
    bool read = false;
    if (crossbarSwitch.functionalRead(pkt, mask))
        read = true;

    for (uint32_t i = 0; i < m_input_unit.size(); i++) {
        if (m_input_unit[i]->functionalRead(pkt, mask))
            read = true;
    }

    for (uint32_t i = 0; i < m_output_unit.size(); i++) {
        if (m_output_unit[i]->functionalRead(pkt, mask))
            read = true;
    }

    return read;
}

uint32_t
Router::functionalWrite(Packet *pkt)
{
    uint32_t num_functional_writes = 0;
    num_functional_writes += crossbarSwitch.functionalWrite(pkt);

    for (uint32_t i = 0; i < m_input_unit.size(); i++) {
        num_functional_writes += m_input_unit[i]->functionalWrite(pkt);
    }

    for (uint32_t i = 0; i < m_output_unit.size(); i++) {
        num_functional_writes += m_output_unit[i]->functionalWrite(pkt);
    }

    return num_functional_writes;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
