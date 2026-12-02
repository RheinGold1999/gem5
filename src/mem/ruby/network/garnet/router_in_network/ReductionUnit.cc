#include "mem/ruby/network/garnet/router_in_network/ReductionUnit.hh"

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

ReductionUnit::ReductionUnit(Router* router, const ReductionParams& params)
    : m_router(router), m_params(params),
      m_table(params.max_contexts, params.operand_buffer_bytes,
              params.max_packet_flits, params.max_contributors)
{
    m_ctx_vnet.assign(params.max_contexts, 0);
    m_ctx_route.resize(params.max_contexts);
    m_ctx_msg.resize(params.max_contexts);
    m_ctx_msgsize.assign(params.max_contexts, 0);
    m_ctx_outvc.assign(params.max_contexts, -1);
    m_ctx_gate_ok.assign(params.max_contexts, true);
    m_ctx_result_route.resize(params.max_contexts);
}

void
ReductionUnit::init()
{
    if (!m_params.enabled)
        return;

    const int router_id = m_router->get_id();
    for (const auto& entry : m_params.trees) {
        if (entry.router != router_id)
            continue;

        LocalTree lt;
        lt.entry = &entry;
        lt.root = (entry.parent_router < 0);
        // "children=*": every mesh input direction is a contributor.  The
        // producer names each contributor's slot (ReductionPacketMeta) and
        // the fan-in width is per operation, so boundary routers simply
        // offer fewer ports; only Local is excluded (local=0 here).
        const bool all_directions = (entry.child_ports.size() == 1 &&
                                     entry.child_ports[0] == "*");
        if (all_directions) {
            for (int p = 0; p < m_router->get_num_inports(); p++) {
                if (m_router->getInportDirection(p) != "Local")
                    lt.child_inports.push_back(p);
            }
        } else {
            for (const auto& c : entry.child_ports) {
                const int p = portByName(c, true);
                if (p >= 0) {
                    lt.child_inports.push_back(p);
                } else {
                    fatal("Router %d: reduction tree %d names unknown child "
                          "input port '%s'", router_id, entry.tree_id, c);
                }
            }
        }
        if (entry.local_contributor && m_params.enable_local_contributor) {
            lt.local_inport = portByName("Local", true);
            if (lt.local_inport < 0) {
                fatal("Router %d: reduction tree %d wants a local contributor "
                      "but the router has no Local input port", router_id,
                      entry.tree_id);
            }
            lt.local_slot = (int)lt.child_inports.size();
        }
        lt.n_contrib = (int)lt.child_inports.size() +
                       (lt.local_inport >= 0 ? 1 : 0);
        if (lt.n_contrib == 0) {
            fatal("Router %d: reduction tree %d has no contributors",
                  router_id, entry.tree_id);
        }
        if (lt.root) {
            // The root's result re-enters the local endpoint through this
            // router's Local output port (first Local port; v1 limitation).
            lt.parent_outport = portByName("Local", false);
            if (lt.parent_outport < 0) {
                fatal("Router %d: reduction tree %d (root) has no Local "
                      "output port", router_id, entry.tree_id);
            }
        } else {
            lt.parent_outport = portByName(entry.parent_port, false);
            if (lt.parent_outport < 0) {
                fatal("Router %d: reduction tree %d has no output port '%s'",
                      router_id, entry.tree_id, entry.parent_port);
            }
            // v1: the parent must be an adjacent router and parent_port must
            // be the physical direction toward it -- the result flit is sent
            // out that port directly (no routing-table lookup).
            const int toward =
                m_router->traceOutportForNext(entry.parent_router);
            if (toward != lt.parent_outport) {
                fatal("Router %d: reduction tree %d parent_port '%s' (port %d) "
                      "does not point toward parent router %d (port %d)",
                      router_id, entry.tree_id, entry.parent_port,
                      lt.parent_outport, entry.parent_router, toward);
            }
        }
        // A contribution can only come from a port this entry lists: a flit
        // arriving on some other port with reduction metadata is an error
        // (counted, then dropped).
        m_tree_idx[entry.tree_id] = (int)m_trees.size();
        m_trees.push_back(lt);
    }
}

int
ReductionUnit::portByName(const std::string& name, bool input) const
{
    if (name.empty() || name == "-")
        return -1;
    // Exact direction match first ("East", "West", "North", "South",
    // "Local"), then a trailing index ("Local1" = the second Local port).
    std::string dir = name;
    int want = 0;
    if (!name.empty() && std::isdigit((unsigned char)name.back())) {
        size_t pos = name.size();
        while (pos > 0 && std::isdigit((unsigned char)name[pos - 1]))
            pos--;
        want = std::atoi(name.c_str() + pos);
        dir = name.substr(0, pos);
    }
    int seen = 0;
    const int n = input ? m_router->get_num_inports()
                        : m_router->get_num_outports();
    for (int p = 0; p < n; p++) {
        PortDirection d = input ? m_router->getInportDirection(p)
                                : m_router->getOutportDirection(p);
        if (d != dir)
            continue;
        if (seen == want)
            return p;
        seen++;
    }
    return -1;
}

int
ReductionUnit::treeIndexById(uint32_t tree_id) const
{
    auto it = m_tree_idx.find(tree_id);
    return (it == m_tree_idx.end()) ? -1 : it->second;
}

bool
ReductionUnit::hasTree(uint32_t tree_id) const
{
    return treeIndexById(tree_id) >= 0;
}

bool
ReductionUnit::empty() const
{
    return m_table.activeContexts() == 0;
}

bool
ReductionUnit::handlesInport(int inport) const
{
    for (const auto& t : m_trees) {
        for (int p : t.child_inports) {
            if (p == inport)
                return true;
        }
        if (t.local_inport == inport)
            return true;
    }
    return false;
}

int
ReductionUnit::treeForInport(int inport, int& source_slot) const
{
    for (int i = 0; i < (int)m_trees.size(); i++) {
        const auto& t = m_trees[i];
        for (int k = 0; k < (int)t.child_inports.size(); k++) {
            if (t.child_inports[k] == inport) {
                source_slot = k;
                return i;
            }
        }
        if (t.local_inport == inport) {
            source_slot = t.local_slot;
            return i;
        }
    }
    return -1;
}

RedContributeResult
ReductionUnit::contribute(int inport, flit* f, bool& consumed)
{
    consumed = false;
    assert(f != nullptr);

    int source_slot = -1;
    const int tree_i = treeForInport(inport, source_slot);
    const ReductionPacketMeta meta = f->get_red_meta();
    const ReductionFlitMeta fm = f->get_red_flit();
    if (tree_i < 0 || treeIndexById(meta.tree_id) != tree_i) {
        // reduction metadata on a port that is not a contributor of this
        // router's tree: a producer/config bug, never forwarded as data
        m_stats.reduction_operation_errors++;
        consumed = true;
        return RedContributeResult::Dropped;
    }

    const LocalTree& tree = m_trees[tree_i];

    // A producer that names its own contributor placement (the trace-replay
    // hook) overrides the tree-derived slot and fan-in: one router tree can
    // host many operations whose fan-in width differs (a merge group may
    // have two or three members).
    const int n_contrib = (meta.num_contributors > 0)
                          ? (int)meta.num_contributors : tree.n_contrib;
    if (meta.source_slot >= 0) {
        source_slot = meta.source_slot;
    }
    if (source_slot < 0 || source_slot >= n_contrib ||
        n_contrib > m_params.max_contributors) {
        m_stats.reduction_operation_errors++;
        consumed = true;
        return RedContributeResult::Dropped;
    }

    int ctx = m_table.find(meta.tree_id, meta.reduction_id, meta.epoch);
    if (ctx == -2) {
        m_stats.reduction_operation_errors++;
        consumed = true;
        return RedContributeResult::Dropped;
    }
    if (ctx < 0) {
        // First flit of this operation: the whole operand reservation is
        // taken here, so a missing capacity refuses the flit before anything
        // is consumed (the contributor's input VC absorbs the backpressure).
        if (fm.flit_index != 0) {
            m_stats.reduction_operation_errors++;
            consumed = true;
            return RedContributeResult::Dropped;
        }
        ctx = m_table.begin(meta.tree_id, meta.reduction_id, meta.epoch,
                            meta.op, meta.dtype, meta.payload_flits,
                            meta.element_count, (int)n_contrib,
                            InNetPayloadBytes);
        if (ctx < 0) {
            m_stats.reduction_context_stall_cycles++;
            return RedContributeResult::Backpressure;
        }
        m_ctx_vnet[ctx] = f->get_vnet();
        m_ctx_route[ctx] = f->get_route();
        m_ctx_msg[ctx] = f->get_msg_ptr();
        m_ctx_msgsize[ctx] = f->msgSize;
        m_ctx_outvc[ctx] = -1;
        m_ctx_result_route[ctx] = f->get_red_result_route();
        // A gated operation (external after deps pending) collects its
        // payload but cannot emit until the producer releases it.  A
        // release that raced ahead of this first contributor is applied
        // here.
        m_ctx_gate_ok[ctx] = !meta.result_gated ||
                             m_pending_release.count(meta.reduction_id) > 0;
        m_pending_release.erase(meta.reduction_id);
        m_operations++;
        m_stats.reduction_operations_received++;
    } else if (!meta.result_gated) {
        // a later contributor carries a fresher view of the gate
        m_ctx_gate_ok[ctx] = true;
    }

    const int rc = m_table.contribute(ctx, fm.flit_index, source_slot,
                                     fm.payload.data(),
                                     (int)fm.valid_bytes);
    if (rc == 0) {
        consumed = true;
        return RedContributeResult::Stored;
    }
    if (rc == 2) {
        m_stats.reduction_duplicate_contributor_errors++;
    } else {
        m_stats.reduction_operation_errors++;
    }
    consumed = true;
    return RedContributeResult::Dropped;
}

void
ReductionUnit::releaseResult(uint32_t tree_id, uint64_t reduction_id,
                               uint32_t epoch)
{
    const int ctx = m_table.find(tree_id, reduction_id, epoch);
    if (ctx >= 0) {
        m_ctx_gate_ok[ctx] = true;
        // The release usually arrives as a REMOTE scheduler event: the
        // merge continuation's last external dependency arrived at some
        // other router, whose InputUnit call chain reached this unit's
        // context here.  Garnet routers are event driven -- an otherwise
        // idle router runs no output arbitration at all -- so without an
        // explicit wakeup the newly ungated ReadyToEmit context is never
        // scanned again and the result never emits (the window wedges with
        // zero flits moving; see the s1-layer-a +1-header-flit run).
        m_router->schedule_wakeup(Cycles(1));
        return;
    }
    if (ctx == -1) {
        // the release raced ahead of the first contributor: remember it (a
        // gated operation must not stay stuck because its deps cleared before
        // the payload started to arrive)
        m_pending_release.insert(reduction_id);
    }
}

int
ReductionUnit::resultOutport(int ctx) const
{
    if (ctx < 0 || ctx >= (int)m_ctx_result_route.size())
        return -1;
    const RouteInfo& r = m_ctx_result_route[ctx];
    if (r.trace_id < 0)
        return -1;
    return m_router->traceOutportForNext(r.dest_router);
}

void
ReductionUnit::collectRequests(int outport,
                               std::vector<InternalOutputRequest>& out,
                               int max)
{
    if (!m_params.enabled || m_trees.empty())
        return;

    int collected = 0;
    for (int ctx = 0; ctx < (int)m_ctx_vnet.size() && collected < max; ctx++) {
        auto& c = m_table.context(ctx);
        if (!c.valid)
            continue;
        if (c.state != RedCtxState::ReadyToEmit &&
            c.state != RedCtxState::Emitting)
            continue;
        if (c.next_emit >= c.payload_flits)
            continue;
        // A gated operation is fully collected but must not emit until its
        // external after deps clear (trace replay: the merge continuation's
        // dependencies).  The result has to become cut-through-visible only
        // after the dependency ARRIVEs, so this gate is part of the timing
        // model, not just a bookkeeping check.
        if (!m_ctx_gate_ok[ctx])
            continue;

        const int ti = treeIndexById(c.tree_id);
        if (ti < 0)
            continue;
        // A producer may name its own downstream route (trace replay: one
        // hop toward the merge continuation); the static tree path keeps
        // emitting through the tree's parent port (the Local port at a
        // root).
        const int emit_port = (resultOutport(ctx) >= 0)
                              ? resultOutport(ctx)
                              : m_trees[ti].parent_outport;
        if (emit_port != outport)
            continue;

        auto* out_unit = m_router->getOutputUnit(outport);
        if (m_ctx_outvc[ctx] < 0) {
            if (!out_unit->has_free_vc(m_ctx_vnet[ctx], -1)) {
                m_stats.reduction_output_vc_wait_cycles++;
                continue;
            }
        } else if (!out_unit->has_credit(m_ctx_outvc[ctx])) {
            m_stats.reduction_output_credit_stall_cycles++;
            continue;
        }

        InternalOutputRequest req;
        req.kind = InNetKind::Reduction;
        req.output_port = outport;
        req.output_vc = m_ctx_outvc[ctx];
        req.vnet = m_ctx_vnet[ctx];
        req.context_id = (uint64_t)ctx;
        req.request_id = c.next_emit;
        out.push_back(req);
        collected++;
    }

    if (collected == 0) {
        m_stats.reduction_contributor_wait_cycles++;
    }
}

flit*
ReductionUnit::commit(const InternalOutputRequest& req)
{
    const int ctx = (int)req.context_id;
    assert(ctx >= 0 && ctx < (int)m_ctx_vnet.size());
    auto& c = m_table.context(ctx);
    if (!c.valid)
        return nullptr;
    if (c.state != RedCtxState::ReadyToEmit &&
        c.state != RedCtxState::Emitting)
        return nullptr;

    const int ti = treeIndexById(c.tree_id);
    if (ti < 0)
        return nullptr;
    const LocalTree& tree = m_trees[ti];
    const int trace_port = resultOutport(ctx);
    const int port = (trace_port >= 0) ? trace_port : tree.parent_outport;
    auto* out_unit = m_router->getOutputUnit(port);

    int outvc = m_ctx_outvc[ctx];
    if (outvc < 0) {
        outvc = out_unit->select_free_vc(m_ctx_vnet[ctx], -1);
        if (outvc < 0)
            return nullptr;
        m_ctx_outvc[ctx] = outvc;
    } else if (!out_unit->has_credit(outvc)) {
        return nullptr;
    }

    const uint8_t* payload = nullptr;
    int valid_bytes = 0;
    const int bytes = m_table.takeResult(ctx, &payload, valid_bytes);
    if (bytes < 0)
        return nullptr;
    m_stats.reduction_compute_count++;

    const uint32_t index = c.next_emit - 1;
    const uint32_t nflits = c.payload_flits;
    flit_type ftype = BODY_;
    if (nflits == 1) {
        ftype = HEAD_TAIL_;
    } else if (index == 0) {
        ftype = HEAD_;
    } else if (index == nflits - 1) {
        ftype = TAIL_;
    }

    RouteInfo route;
    if (trace_port >= 0) {
        // producer-named downstream route: the combined payload continues
        // on the operation's continuation record, so it carries that
        // record's trace id / NetDest / destination router.
        route = m_ctx_result_route[ctx];
        route.vnet = m_ctx_vnet[ctx];
    } else {
        route = m_ctx_route[ctx];
        route.vnet = m_ctx_vnet[ctx];
        route.dest_router = tree.root ? m_router->get_id()
                                      : tree.entry->parent_router;
        route.trace_id = -1;
    }

    MsgPtr msg = m_ctx_msg[ctx] ? m_ctx_msg[ctx]->clone() : MsgPtr();
    flit* nf = new flit(/* packet id */ (int)c.reduction_id,
                        /* flit id   */ (int)index,
                        outvc, m_ctx_vnet[ctx], route,
                        (int)nflits, msg, m_ctx_msgsize[ctx],
                        m_router->getBitWidth(), m_router->curCycle());
    // A reduction result is born inside the router, not injected by a source
    // NI.  The flit ctor's stamps are therefore not usable for the NI latency
    // accounting (it subtracts them from the ejection tick, which is in
    // TICKS, while curCycle() is in cycles) and there is no source-NI
    // queueing to account for.  Stamp the flit in the tick domain and give it
    // a zero source delay; the downstream link/switch stages overwrite
    // m_time as usual.
    nf->set_enqueue_time(curTick());
    nf->set_time(curTick());
    nf->set_src_delay(0);
    nf->set_type(ftype);
    ReductionPacketMeta rmeta;
    rmeta.tree_id = c.tree_id;
    rmeta.reduction_id = c.reduction_id;
    rmeta.epoch = c.epoch;
    rmeta.op = c.op;
    rmeta.dtype = c.dtype;
    rmeta.payload_flits = c.payload_flits;
    rmeta.element_count = c.element_count;
    rmeta.is_result = true;
    nf->set_red_meta(rmeta);
    ReductionFlitMeta rfm;
    rfm.flit_index = index;
    rfm.valid_bytes = (uint32_t)valid_bytes;
    const uint32_t n = (valid_bytes > (int)InNetPayloadBytes)
                       ? InNetPayloadBytes : (uint32_t)valid_bytes;
    std::memcpy(rfm.payload.data(), payload, n);
    nf->set_red_flit(rfm);
    nf->set_in_net_kind(InNetKind::Reduction);

    nf->set_outport(port);
    nf->set_vc(outvc);
    nf->advance_stage(ST_, m_router->curCycle());
    out_unit->decrement_credit(outvc);

    m_router->grant_internal_switch(InNetKind::Reduction, nf);

    if (index == 0 && trace_port >= 0) {
        // the combined payload is on the wire: this is the merge's
        // realization point (RELAY act=REDUCE in the trace event log).
        m_router->traceReductionEmitted(c.reduction_id);
    }

    m_output_flits++;
    m_stats.reduction_output_flits++;

    DPRINTF(RubyNetwork, "Router %d: reduction tree %d op %llu flit %d/%d "
            "emitted on outport %d outvc %d\n", m_router->get_id(),
            c.tree_id, (unsigned long long)c.reduction_id, index, nflits,
            port, outvc);

    if (m_table.allEmitted(ctx)) {
        // The result is injected: the context and its leftover reservations can
        // go now.  The out-VC stays owned by the packet until the downstream
        // free-VC credit arrives (OutputUnit owns that lifetime).
        m_table.release(ctx);
        m_ctx_msg[ctx].reset();
        m_ctx_outvc[ctx] = -1;
        m_completed++;
        m_stats.reduction_operations_completed++;
    }
    return nf;
}

void
ReductionUnit::sampleStats()
{
    if (!m_params.enabled)
        return;
    m_ctx_occupancy_sum += m_table.activeContexts();
    m_cycles++;
    m_stats.reduction_operand_buffer_occupancy = m_table.usedBytes();
    m_stats.reduction_operand_buffer_reserved = m_table.reservedBytes();
}

void
ReductionUnit::collateStats()
{
    if (m_cycles > 0) {
        m_stats.reduction_context_occupancy_avg =
            (double)m_ctx_occupancy_sum / (double)m_cycles;
    }
}

void
ReductionUnit::RStats::regStats(const std::string& prefix)
{
    reduction_operations_received.name(
        prefix + ".reduction_operations_received");
    reduction_operations_completed.name(
        prefix + ".reduction_operations_completed");
    reduction_context_occupancy_avg.name(
        prefix + ".reduction_context_occupancy_avg");
    reduction_context_stall_cycles.name(
        prefix + ".reduction_context_stall_cycles");
    reduction_operand_buffer_occupancy.name(
        prefix + ".reduction_operand_buffer_occupancy");
    reduction_operand_buffer_reserved.name(
        prefix + ".reduction_operand_buffer_reserved");
    reduction_contributor_wait_cycles.name(
        prefix + ".reduction_contributor_wait_cycles");
    reduction_compute_count.name(prefix + ".reduction_compute_count");
    reduction_output_flits.name(prefix + ".reduction_output_flits");
    reduction_output_vc_wait_cycles.name(
        prefix + ".reduction_output_vc_wait_cycles");
    reduction_output_credit_stall_cycles.name(
        prefix + ".reduction_output_credit_stall_cycles");
    reduction_operation_errors.name(
        prefix + ".reduction_operation_errors");
    reduction_duplicate_contributor_errors.name(
        prefix + ".reduction_duplicate_contributor_errors");
}

void
ReductionUnit::regStats(const std::string& prefix)
{
    m_stats.regStats(prefix);
}

void
ReductionUnit::resetStats()
{
    m_cycles = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
