#include "mem/ruby/network/garnet/router_in_network/MulticastUnit.hh"

#include <algorithm>

#include "base/trace.hh"
#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/garnet/OutputUnit.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/network/garnet/flit.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

MulticastUnit::MulticastUnit(Router* router, const MulticastParams& params)
    : m_router(router), m_params(params),
      m_table(params.buffer_capacity, params.max_packet_flits,
              params.max_flows, params.max_packets, params.max_branches,
              params.flow_buffer_quota, params.max_outstanding_flits)
{
    fatal_if(params.admission_policy != "full_packet",
             "MulticastUnit: unsupported admission_policy '%s' "
             "(v1 only implements full_packet: a packet is admitted "
             "atomically or not at all)", params.admission_policy);
    fatal_if(params.fork_mode != "shared" && params.fork_mode != "private",
             "MulticastUnit: unsupported fork_mode '%s' "
             "(implemented: shared | private)", params.fork_mode);
    m_packets.resize(params.max_packets);
    m_slot_data.assign(params.buffer_capacity, nullptr);
    // Private-FIFO slot pool.  The pool is the same physical store as the
    // shared buffer's entries: one slot holds one flit for one branch.
    for (int i = params.buffer_capacity - 1; i >= 0; i--)
        m_free_slots.push_back(i);
}

int
MulticastUnit::fifoSize() const
{
    if (m_params.branch_fifo_size > 0)
        return m_params.branch_fifo_size;
    return m_params.max_packet_flits;
}

uint32_t
MulticastUnit::reserveUnits(uint32_t packet_flits, int branches) const
{
    // Private mode: every live branch holds its own copy of every flit it will
    // send, so the packet needs branches*min(L, S) slots at most (a FIFO of S
    // slots streams a longer packet instead of buffering all of it).
    const uint32_t per_branch =
        std::min<uint32_t>(packet_flits, (uint32_t)fifoSize());
    return per_branch * (uint32_t)branches;
}

int
MulticastUnit::allocSlot()
{
    if (m_free_slots.empty()) {
        panic("Router %d: private-FIFO slot pool exhausted "
              "(reservation accounting bug)", m_router->get_id());
    }
    const int slot = m_free_slots.back();
    m_free_slots.pop_back();
    assert(m_slot_data[slot] == nullptr);
    return slot;
}

void
MulticastUnit::freeSlot(int slot)
{
    assert(slot >= 0 && slot < (int)m_slot_data.size());
    assert(m_slot_data[slot] == nullptr);
    m_free_slots.push_back(slot);
}

void
MulticastUnit::init()
{
    m_rr_branch.assign(m_router->get_num_outports(), 0);
}

bool
MulticastUnit::empty() const
{
    return m_branches.empty();
}

McAdmitResult
MulticastUnit::admit(uint32_t flow, uint32_t packet_flits, int branches,
                     int inport, int vc, int& pkt)
{
    m_stats.packets_received++;
    McAdmitResult res;
    if (privateFifo()) {
        res = m_table.admitUnits(flow, reserveUnits(packet_flits, branches),
                                 packet_flits, branches, inport, vc, pkt);
    } else {
        res = m_table.admit(flow, packet_flits, branches, inport, vc, pkt);
    }
    if (res != McAdmitResult::Admitted) {
        m_stats.admission_failures++;
        return res;
    }

    assert(pkt >= 0 && pkt < (int)m_packets.size());
    McPacketState& p = m_packets[pkt];
    p = McPacketState();
    p.valid = true;
    p.flow = flow;
    p.length = packet_flits;
    p.arrived = 0;
    p.sent_flits = 0;
    p.inport = inport;
    p.vc = vc;
    if (!privateFifo())
        p.slot_of_flit.assign(packet_flits, -1);
    p.flit_ready_cycle.assign(packet_flits, 0);
    m_stats.packets_admitted++;
    return McAdmitResult::Admitted;
}

bool
MulticastUnit::setRoute(int pkt, const MulticastRoute& route)
{
    assert(pkt >= 0 && pkt < (int)m_packets.size());
    McPacketState& p = m_packets[pkt];
    assert(p.valid);
    if ((int)route.branches.size() != m_table.packet(pkt).branches)
        return false;

    p.branches.clear();
    p.branches.reserve(route.branches.size());
    for (int b = 0; b < (int)route.branches.size(); b++) {
        const MulticastBranch& src = route.branches[b];
        McBranchState br;
        br.pkt = pkt;
        br.branch_id = b;
        br.outport = src.outport;
        br.vnet = route.vnet;
        br.net_dest = src.net_dest;
        br.dest_router = src.dest_router;
        br.trace_id = src.trace_id;
        br.local = src.local;
        p.branches.push_back(br);
        m_branches.push_back(std::make_pair(pkt, b));
    }
    return true;
}

bool
MulticastUnit::canStoreFlit(int pkt) const
{
    assert(pkt >= 0 && pkt < (int)m_packets.size());
    const McPacketState& p = m_packets[pkt];
    assert(p.valid);
    if (!privateFifo())
        return true;   // whole packet reserved at admission
    const int size = fifoSize();
    for (const auto& br : p.branches) {
        if (br.abandoned || br.tail_sent)
            continue;
        if ((int)br.fifo.size() >= size)
            return false;
    }
    return true;
}

bool
MulticastUnit::storeFlit(int pkt, flit* f)
{
    return privateFifo() ? storeFlitPrivate(pkt, f) : storeFlitShared(pkt, f);
}

bool
MulticastUnit::storeFlitShared(int pkt, flit* f)
{
    assert(pkt >= 0 && pkt < (int)m_packets.size());
    McPacketState& p = m_packets[pkt];
    assert(p.valid);
    if (p.arrived >= p.length) {
        // A flit beyond the reserved packet length is a producer bug.
        return false;
    }
    const uint32_t idx = p.arrived;
    // ref_count excludes branches already abandoned: they will never send this
    // flit, so counting them would leak the entry.
    const int slot = m_table.store(pkt, idx, liveBranches(p));
    assert(slot >= 0 && m_slot_data[slot] == nullptr);
    m_slot_data[slot] = f;
    p.slot_of_flit[idx] = slot;
    // Mirror the stock input-VC staging: a flit stored at cycle T becomes
    // readable at T + pipe_stages-1, exactly when the ordinary path would
    // first offer the flit to SA (InputUnit advances SA_ to clockEdge(
    // pipe_stages-1)).  With router_latency==1 this is a no-op.
    p.flit_ready_cycle[idx] = (uint64_t)m_router->curCycle() +
                              (uint64_t)m_router->get_pipe_stages() - 1;
    p.arrived++;
    return true;
}

bool
MulticastUnit::storeFlitPrivate(int pkt, flit* f)
{
    assert(pkt >= 0 && pkt < (int)m_packets.size());
    McPacketState& p = m_packets[pkt];
    assert(p.valid);
    if (p.arrived >= p.length)
        return false;   // producer bug: more flits than the reserved packet
    if (!canStoreFlit(pkt))
        return false;   // a branch FIFO is full: caller must hold the flit

    const uint32_t idx = p.arrived;
    // Hand the arriving flit object to the first live branch and give every
    // other live branch its OWN copy.  Each copy is freed independently when
    // that branch sends it -- there is no shared entry and therefore no join.
    bool taken = false;
    for (auto& br : p.branches) {
        if (br.abandoned || br.tail_sent)
            continue;
        flit* copy = taken ? f->clone(f->get_msg_ptr()) : f;
        assert(copy != nullptr);
        const int slot = allocSlot();
        m_slot_data[slot] = copy;
        br.fifo.push_back(slot);
        taken = true;
    }
    panic_if(!taken, "Router[%d]: multicast packet %d has no live branch to "
             "own flit %d", m_router->get_id(), pkt, (int)idx);

    p.flit_ready_cycle[idx] = (uint64_t)m_router->curCycle() +
                              (uint64_t)m_router->get_pipe_stages() - 1;
    p.arrived++;
    return true;
}

void
MulticastUnit::noteTailStored(int pkt)
{
    assert(pkt >= 0 && pkt < (int)m_packets.size());
    assert(m_packets[pkt].valid);
    assert(m_packets[pkt].arrived == m_packets[pkt].length);
}

int
MulticastUnit::resolveOutport(const McBranchState& br, int vnet)
{
    if (br.resolved_outport >= 0)
        return br.resolved_outport;
    int port = br.outport;
    if (port < 0) {
        // Local legs: a router may carry several Local output ports (one per
        // external link); only the routing table knows which one leads to the
        // dir named by net_dest.
        port = m_router->netDestOutport(vnet, br.net_dest);
    }
    return port;
}

bool
MulticastUnit::branchReady(const McBranchState& br, const McPacketState& pkt,
                           uint32_t* flit_index) const
{
    if (!pkt.valid || br.tail_sent)
        return false;
    if (br.read_index >= pkt.arrived)
        return false;   // flit has not arrived yet
    if (privateFifo()) {
        if (br.fifo.empty())
            return false;   // not stored yet (or already sent)
    } else if (pkt.slot_of_flit[br.read_index] < 0) {
        return false;
    }
    if (m_router->curCycle() < pkt.flit_ready_cycle[br.read_index])
        return false;   // still inside the pipe_stages-1 staging window
    if (flit_index)
        *flit_index = br.read_index;
    return true;
}

void
MulticastUnit::collectRequests(int outport,
                               std::vector<InternalOutputRequest>& out,
                               int max)
{
    if (!m_params.enabled)
        return;

    // Local (tap) branches that hit their abandonment threshold are retired
    // here, before the branch list is walked: abandoning can complete a packet
    // and compact the flat branch list, which a walker must not observe.
    if (!m_abandon_pending.empty()) {
        std::vector<std::pair<int, int>> pending;
        pending.swap(m_abandon_pending);
        for (const auto& a : pending)
            abandonBranch(a.first, a.second);
    }
    if (m_branches.empty())
        return;

    const int n = (int)m_branches.size();
    uint64_t start = m_rr_branch[outport];
    if (start >= (uint64_t)n)
        start = 0;

    int collected = 0;
    for (int i = 0; i < n && collected < max; i++) {
        const int idx = (start + i) % n;
        const int pkt_idx = m_branches[idx].first;
        const int br_idx = m_branches[idx].second;
        McPacketState& pkt = m_packets[pkt_idx];
        if (!pkt.valid || br_idx >= (int)pkt.branches.size())
            continue;
        McBranchState& br = pkt.branches[br_idx];
        if (!branchReady(br, pkt, nullptr))
            continue;

        const int port = resolveOutport(br, br.vnet);
        if (port < 0 || port != outport)
            continue;

        auto* out_unit = m_router->getOutputUnit(port);
        if (br.outvc < 0) {
            if (!out_unit->has_free_vc(br.vnet)) {
                m_stats.branch_output_vc_wait_cycles++;
                m_stats.branch_stall_cycles++;
                br.wait_cycles++;
                if (br.local && m_params.tap_abandon_cycles > 0 &&
                    br.wait_cycles >= (uint64_t)m_params.tap_abandon_cycles) {
                    m_abandon_pending.push_back(std::make_pair(pkt_idx, br_idx));
                }
                continue;
            }
        } else if (!out_unit->has_credit(br.outvc)) {
            m_stats.branch_credit_stall_cycles++;
            m_stats.branch_stall_cycles++;
            // A branch that already holds an out-VC is NEVER abandoned: the
            // downstream input VC is only freed by the free-signal of a TAIL
            // flit, so a truncated packet would either leak the out-VC (our
            // side stays ACTIVE_) or -- if forced IDLE_ locally -- hand the
            // downstream VC to a new packet while its state is still taken.
            // The wait here is bounded by downstream liveness, exactly like
            // an ordinary Garnet packet waiting for a TAIL credit.
            br.wait_cycles++;
            continue;
        }

        InternalOutputRequest req;
        req.kind = InNetKind::Multicast;
        req.output_port = port;
        req.output_vc = br.outvc;
        req.vnet = br.vnet;
        req.context_id = ((uint64_t)pkt_idx << 32) | (uint32_t)br_idx;
        req.request_id = br.read_index;
        out.push_back(req);

        collected++;
        m_rr_branch[outport] = (idx + 1) % n;
    }
}

flit*
MulticastUnit::commit(const InternalOutputRequest& req)
{
    const int pkt_idx = (int)(req.context_id >> 32);
    const int br_idx = (int)(req.context_id & 0xffffffff);
    assert(pkt_idx >= 0 && pkt_idx < (int)m_packets.size());
    McPacketState& pkt = m_packets[pkt_idx];
    assert(pkt.valid);
    assert(br_idx >= 0 && br_idx < (int)pkt.branches.size());
    McBranchState& br = pkt.branches[br_idx];

    if (!branchReady(br, pkt, nullptr))
        return nullptr;

    const uint32_t idx = br.read_index;
    assert(idx < pkt.length);
    int slot;
    if (privateFifo()) {
        assert(!br.fifo.empty());
        slot = br.fifo.front();
    } else {
        slot = pkt.slot_of_flit[idx];
    }
    assert(slot >= 0);
    flit* src = m_slot_data[slot];
    assert(src != nullptr);

    const int port = resolveOutport(br, br.vnet);
    if (port < 0)
        return nullptr;
    auto* out_unit = m_router->getOutputUnit(port);

    int outvc = br.outvc;
    if (outvc < 0) {
        outvc = out_unit->select_free_vc(br.vnet);
        if (outvc < 0)
            return nullptr;   // no free VC this cycle: nothing committed
        br.outvc = outvc;
    } else if (!out_unit->has_credit(outvc)) {
        return nullptr;       // downstream credit not available: retry
    }

    // Every branch gets its own flit AND its own Message object: output units
    // hold raw flit pointers and the per-replica enqueue/dequeue bookkeeping
    // is per Message (identical to what the trace replication path does).
    const MsgPtr& m = src->get_msg_ptr();
    flit* nf = src->clone(m ? m->clone() : MsgPtr());
    assert(nf != nullptr);

    RouteInfo route = nf->get_route();
    route.trace_id = br.trace_id;
    route.dest_router = br.dest_router;
    route.net_dest = br.net_dest;
    nf->set_route(route);
    // The clone inherits the SOURCE flit's stamp (the stored copy carries
    // InNetKind::Multicast); what leaves the router is ordinary downstream
    // traffic again, so a fan-out at a later router is seen by the engine
    // there, not by the plain path.
    nf->set_in_net_kind(InNetKind::None);
    nf->set_outport(port);
    nf->set_vc(outvc);
    nf->advance_stage(ST_, m_router->curCycle());

    out_unit->decrement_credit(outvc);

    // The entry's reference is dropped only here, after the send is decided:
    // a grant that never reaches this point commits nothing.  In private-FIFO
    // mode the slot belongs to THIS branch alone, so the send frees it with
    // no reference counting and no dependence on the sibling branches.
    if (privateFifo()) {
        br.fifo.pop_front();
        m_slot_data[slot] = nullptr;
        freeSlot(slot);
        delete src;
    } else if (m_table.dropRef(slot)) {
        // Clear the mapping together with the entry: the slot is free to be
        // recycled for a later flit index immediately.
        pkt.slot_of_flit[idx] = -1;
        m_slot_data[slot] = nullptr;
        delete src;
    }
    m_stats.buffer_refcount_updates++;

    br.read_index++;
    br.wait_cycles = 0;
    if (idx == 0)
        br.head_sent = true;
    if (idx + 1 == pkt.length)
        br.tail_sent = true;
    pkt.sent_flits++;
    m_stats.branch_flits_sent++;

    m_router->grant_internal_switch(InNetKind::Multicast, nf);

    DPRINTF(RubyNetwork, "Router %d: multicast branch %d of packet %d sent "
            "flit %d/%d on outport %d outvc %d\n", m_router->get_id(),
            br_idx, pkt_idx, idx, pkt.length, port, outvc);

    // Release the packet once every branch has sent (or abandoned) its tail.
    if (packetDone(pkt)) {
        m_table.releasePacket(pkt_idx);
        pkt.valid = false;
        pkt.branches.clear();
        pkt.slot_of_flit.clear();
        pkt.flit_ready_cycle.clear();
        m_stats.packets_completed++;
        compactBranches();
        // Branch list indices may have moved; the per-port RR pointers are
        // re-based in compactBranches().
    }
    return nf;
}

int
MulticastUnit::liveBranches(const McPacketState& p) const
{
    // Only branches that will still send this (not yet stored) flit count:
    // a branch that already sent its TAIL, or was abandoned, never gets
    // another ref and would otherwise leak the entry.
    int n = 0;
    for (const auto& b : p.branches) {
        if (!b.abandoned && !b.tail_sent)
            n++;
    }
    return n;
}

bool
MulticastUnit::packetDone(const McPacketState& p) const
{
    for (const auto& b : p.branches) {
        if (!b.tail_sent)
            return false;
    }
    return true;
}

void
MulticastUnit::abandonBranch(int pkt_idx, int br_idx)
{
    McPacketState& pkt = m_packets[pkt_idx];
    if (!pkt.valid || br_idx >= (int)pkt.branches.size())
        return;
    McBranchState& br = pkt.branches[br_idx];
    if (br.abandoned || br.tail_sent)
        return;
    // Only a branch that has not put a single flit on the wire may be
    // abandoned; once br.outvc is held the VC can only be released by the
    // downstream free-signal of a TAIL flit.
    assert(br.outvc < 0 && br.read_index == 0);

    // Drop this branch's reference on every flit it will never send.  Flits
    // that have not arrived yet are covered by liveBranches() at store time,
    // so the entry they create will start without this reference.
    if (privateFifo()) {
        // Private FIFOs hold this branch's OWN copies: dropping them touches
        // no sibling and frees nothing the packet still needs.
        while (!br.fifo.empty()) {
            const int slot = br.fifo.front();
            br.fifo.pop_front();
            assert(m_slot_data[slot] != nullptr);
            delete m_slot_data[slot];
            m_slot_data[slot] = nullptr;
            freeSlot(slot);
            m_tap_flits_dropped++;
            m_stats.tap_flits_dropped++;
        }
    } else {
        for (uint32_t idx = br.read_index; idx < pkt.length; idx++) {
            const int slot = pkt.slot_of_flit[idx];
            if (slot < 0)
                continue;
            assert(m_slot_data[slot] != nullptr);
            m_stats.buffer_refcount_updates++;
            if (m_table.dropRef(slot)) {
                pkt.slot_of_flit[idx] = -1;
                delete m_slot_data[slot];
                m_slot_data[slot] = nullptr;
            }
            m_tap_flits_dropped++;
            m_stats.tap_flits_dropped++;
        }
    }

    br.abandoned = true;
    br.tail_sent = true;
    br.read_index = pkt.length;
    m_tap_abandoned++;
    m_stats.tap_branch_abandoned++;

    DPRINTF(RubyNetwork, "Router %d: LOCAL multicast branch %d of packet %d "
            "abandoned after %llu blocked cycles (%llu flits dropped)\n",
            m_router->get_id(), br_idx, pkt_idx,
            (unsigned long long)br.wait_cycles,
            (unsigned long long)m_tap_flits_dropped);

    if (packetDone(pkt)) {
        m_table.releasePacket(pkt_idx);
        pkt.valid = false;
        pkt.branches.clear();
        pkt.slot_of_flit.clear();
        pkt.flit_ready_cycle.clear();
        m_stats.packets_completed++;
        compactBranches();
    }
}

void
MulticastUnit::compactBranches()
{
    std::vector<std::pair<int, int>> kept;
    kept.reserve(m_branches.size());
    for (const auto& b : m_branches) {
        const auto& pkt = m_packets[b.first];
        if (pkt.valid && b.second < (int)pkt.branches.size() &&
            !pkt.branches[b.second].tail_sent) {
            kept.push_back(b);
        }
    }
    m_branches.swap(kept);
    for (auto& rr : m_rr_branch) {
        if (m_branches.empty())
            rr = 0;
        else if (rr >= m_branches.size())
            rr = rr % m_branches.size();
    }
}

void
MulticastUnit::sampleStats()
{
    if (!m_params.enabled)
        return;
    const int used = m_table.used();
    const int reserved = m_table.reserved();
    m_occupancy_sum += used;
    m_cycles++;
    if (used > (int)m_high_watermark) {
        m_stats.buffer_high_watermark += used - m_high_watermark;
        m_high_watermark = used;
    }
    if (used + reserved >= m_params.buffer_capacity)
        m_stats.buffer_stall_cycles++;
}

void
MulticastUnit::collateStats()
{
    if (m_cycles > 0) {
        m_stats.buffer_occupancy_avg =
            (double)m_occupancy_sum / (double)m_cycles;
    }
    m_stats.active_flows = m_table.activeFlows();
    m_stats.active_packets = m_table.activePackets();
    m_stats.active_branches = m_table.activeBranches();
}

void
MulticastUnit::noteFifoStall()
{
    m_stats.fifo_full_stall_cycles++;
}

void
MulticastUnit::MCStats::regStats(const std::string& prefix)
{
    packets_received.name(prefix + ".multicast_packets_received");
    packets_admitted.name(prefix + ".multicast_packets_admitted");
    packets_completed.name(prefix + ".multicast_packets_completed");
    admission_stall_cycles.name(prefix + ".multicast_admission_stall_cycles");
    admission_failures.name(prefix + ".multicast_admission_failures");
    buffer_stall_cycles.name(prefix + ".multicast_buffer_stall_cycles");
    active_flows.name(prefix + ".multicast_active_flows");
    active_packets.name(prefix + ".multicast_active_packets");
    active_branches.name(prefix + ".multicast_active_branches");
    branch_stall_cycles.name(prefix + ".multicast_branch_stall_cycles");
    branch_flits_sent.name(prefix + ".multicast_branch_flits_sent");
    branch_output_vc_wait_cycles.name(
        prefix + ".multicast_branch_output_vc_wait_cycles");
    branch_credit_stall_cycles.name(
        prefix + ".multicast_branch_credit_stall_cycles");
    buffer_refcount_updates.name(
        prefix + ".multicast_buffer_refcount_updates");
    tap_branch_abandoned.name(
        prefix + ".multicast_tap_branch_abandoned");
    tap_flits_dropped.name(prefix + ".multicast_tap_flits_dropped");
    buffer_high_watermark.name(prefix + ".multicast_buffer_high_watermark");
    buffer_occupancy_avg.name(prefix + ".multicast_buffer_occupancy_avg");
    fifo_full_stall_cycles.name(prefix + ".multicast_fifo_full_stall_cycles");
}

void
MulticastUnit::regStats(const std::string& prefix)
{
    m_stats.regStats(prefix);
}

void
MulticastUnit::resetStats()
{
    m_cycles = 0;
    m_occupancy_sum = 0;
    m_high_watermark = 0;
    m_tap_abandoned = 0;
    m_tap_flits_dropped = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
