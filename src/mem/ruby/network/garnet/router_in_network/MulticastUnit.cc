#include "mem/ruby/network/garnet/router_in_network/MulticastUnit.hh"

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
    m_packets.resize(params.max_packets);
    m_slot_data.assign(params.buffer_capacity, nullptr);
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
    McAdmitResult res = m_table.admit(flow, packet_flits, branches, inport,
                                     vc, pkt);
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
    p.slot_of_flit.assign(packet_flits, -1);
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
        br.cls = src.cls;
        br.net_dest = src.net_dest;
        br.dest_router = src.dest_router;
        br.trace_id = src.trace_id;
        p.branches.push_back(br);
        m_branches.push_back(std::make_pair(pkt, b));
    }
    return true;
}

bool
MulticastUnit::storeFlit(int pkt, flit* f)
{
    assert(pkt >= 0 && pkt < (int)m_packets.size());
    McPacketState& p = m_packets[pkt];
    assert(p.valid);
    if (p.arrived >= p.length) {
        // A flit beyond the reserved packet length is a producer bug.
        return false;
    }
    const uint32_t idx = p.arrived;
    const int slot = m_table.store(pkt, idx, p.branches.size());
    assert(slot >= 0 && m_slot_data[slot] == nullptr);
    m_slot_data[slot] = f;
    p.slot_of_flit[idx] = slot;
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
    if (pkt.slot_of_flit[br.read_index] < 0)
        return false;
    if (flit_index)
        *flit_index = br.read_index;
    return true;
}

void
MulticastUnit::collectRequests(int outport,
                               std::vector<InternalOutputRequest>& out,
                               int max)
{
    if (!m_params.enabled || m_branches.empty())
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
            if (!out_unit->has_free_vc(br.vnet, br.cls)) {
                m_stats.branch_output_vc_wait_cycles++;
                m_stats.branch_stall_cycles++;
                continue;
            }
        } else if (!out_unit->has_credit(br.outvc)) {
            m_stats.branch_credit_stall_cycles++;
            m_stats.branch_stall_cycles++;
            continue;
        }

        InternalOutputRequest req;
        req.kind = InNetKind::Multicast;
        req.output_port = port;
        req.output_vc = br.outvc;
        req.vnet = br.vnet;
        req.cls = br.cls;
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
    const int slot = pkt.slot_of_flit[idx];
    assert(slot >= 0);
    flit* src = m_slot_data[slot];
    assert(src != nullptr);

    const int port = resolveOutport(br, br.vnet);
    if (port < 0)
        return nullptr;
    auto* out_unit = m_router->getOutputUnit(port);

    int outvc = br.outvc;
    if (outvc < 0) {
        outvc = out_unit->select_free_vc(br.vnet, br.cls);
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
    nf->set_outport(port);
    nf->set_vc(outvc);
    nf->advance_stage(ST_, m_router->curCycle());

    out_unit->decrement_credit(outvc);

    // The entry's reference is dropped only here, after the send is decided:
    // a grant that never reaches this point commits nothing.
    if (m_table.dropRef(slot)) {
        m_slot_data[slot] = nullptr;
        delete src;
    }
    m_stats.buffer_refcount_updates++;

    br.read_index++;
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

    // Release the packet once every branch has sent its tail flit.
    bool done = true;
    for (const auto& b : pkt.branches) {
        if (!b.tail_sent) {
            done = false;
            break;
        }
    }
    if (done) {
        m_table.releasePacket(pkt_idx);
        pkt.valid = false;
        pkt.branches.clear();
        pkt.slot_of_flit.clear();
        m_stats.packets_completed++;
        compactBranches();
        // Branch list indices may have moved; the per-port RR pointers are
        // re-based in compactBranches().
    }
    return nf;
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
    buffer_high_watermark.name(prefix + ".multicast_buffer_high_watermark");
    buffer_occupancy_avg.name(prefix + ".multicast_buffer_occupancy_avg");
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
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
