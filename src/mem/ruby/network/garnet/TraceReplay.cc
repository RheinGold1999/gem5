/*
 * Copyright (c) 2025 AIGCIC_NOC project.
 *
 * Trace-replay engine implementation (see TraceReplay.hh).
 */

#include "mem/ruby/network/garnet/TraceReplay.hh"

#include "mem/ruby/network/Network.hh"

#include "mem/ruby/common/MachineID.hh"
#include "mem/ruby/protocol/MachineType.hh"

#include <cassert>

#include "base/logging.hh"
#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/garnet/InputUnit.hh"
#include "mem/ruby/network/garnet/Router.hh"
#include "mem/ruby/network/garnet/router_in_network/ReductionUnit.hh"
#include "mem/ruby/structures/TraceScheduler.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

TraceReplay::TraceReplay()
{
}

void
TraceReplay::deliverLocalTap(Router *router, HookResult &hr, int inport,
                              flit *t_flit, int rec)
{
    GarnetNetwork *net = router->get_net_ptr();
    if (net->traceTapCopyBuf()) {
        // Per-input-port copy buffer: the copy is cloned into the FIFO of the
        // port the tapped stream arrived on.  It rides no copy leg, takes no
        // out-VC / SA slot / credit, and is read by the local out NI one flit
        // per buffer per cycle -- so the primary stream behaves exactly as
        // with taps off.
        if (router->pushTapCopy(inport, t_flit)) {
            m_tapLocalDelivered++;
            m_tapLocalDeliveredBytes += m_recs[rec].bytes;
        }
    } else {
        CopyInfo ti;
        ti.cont = m_rep_base + rec;
        ti.next = router->get_id();
        ti.net_dest = m_local_dest[router->get_id()];
        ti.cls = -1;              // local port: unconstrained
        hr.copies.push_back(ti);
        m_tapLocalDelivered++;
        m_tapLocalDeliveredBytes += m_recs[rec].bytes;
    }
    if (m_scheduler->logging()) {
        // Hook-time event: TAP_LOCAL records the copy's CREATION, not its
        // ejection (see the buffer/NI-read stats for the delivery side).
        m_scheduler->event("TAP_LOCAL", m_rep_base + rec, router->get_id(),
                           "eject");
    }
}

void
TraceReplay::loadPlan(const std::string &plan_path, int fabric_cols,
                      int num_routers, RubySystem *rs)
{
    std::ifstream in(plan_path);
    if (!in) {
        fatal("TraceReplay: cannot open plan file %s", plan_path);
    }

    m_fabric_cols = fabric_cols;
    m_num_routers = num_routers;

    std::string line;
    bool saw_meta = false;
    long expected_recs = -1;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') {
            continue;
        }
        std::istringstream iss(line);
        std::string tag;
        iss >> tag;
        if (tag == "META") {
            std::string kv;
            while (iss >> kv) {
                auto eq = kv.find('=');
                if (eq == std::string::npos) continue;
                if (kv.substr(0, eq) == "recs") {
                    expected_recs = std::stol(kv.substr(eq + 1));
                } else if (kv.substr(0, eq) == "flit_bytes") {
                    m_flit_bytes = std::stol(kv.substr(eq + 1));
                }
            }
            saw_meta = true;
            continue;
        }
        TraceRec rec;
        int idx = std::stoi(tag);
        std::string kind_tok;
        iss >> kind_tok >> rec.owner >> rec.seq >> rec.next >> rec.bytes
            >> rec.tap >> rec.cls;
        int n;
        iss >> n;                                            // n_ups
        rec.ups.resize(n);
        for (int i = 0; i < n; i++) iss >> rec.ups[i];
        iss >> n;                                            // n_abs
        rec.abs.resize(n);
        for (int i = 0; i < n; i++) iss >> rec.abs[i];
        iss >> n;                                            // n_after
        rec.afters.resize(n);
        for (int i = 0; i < n; i++) iss >> rec.afters[i];
        // NOTE: the msg token is "mNNNNN" (string); rec.msg keeps the
        // numeric part only. The old parse read it straight into an int,
        // which silently failed the stream and left msg/op/stage/rid
        // empty ever since -- harmless while nobody consumed them, but
        // it would also swallow the trailing skind check below.
        {
            std::string msg_tok;
            iss >> rec.lclock >> msg_tok >> rec.op >> rec.stage >> rec.rid;
            rec.msg = msg_tok.empty() ? 0
                     : std::stoi(msg_tok.substr(msg_tok.find_first_not_of("m")));
        }
        if (!(iss >> rec.skind)) {
            fatal("TraceReplay: plan record %d has no semantic kind field "
                  "(regenerate the plan with tools/trace_plan/"
                  "compile_trace_plan.py)", idx);
        }
        if (rec.skind != "unicast" && rec.skind != "multicast" &&
            rec.skind != "reduce" && rec.skind != "allreduce") {
            fatal("TraceReplay: plan record %d has unknown semantic kind "
                  "'%s'", idx, rec.skind.c_str());
        }
        rec.kind = (kind_tok == "T") ? 0 : (kind_tok == "R") ? 1 : 2;
        // terminal routing destination: the dir agent at rec.next (the dir
        // controllers are created one per router, in router order)
        MachineID dir_mid;
        dir_mid.type = MachineType_Directory;
        dir_mid.num = rec.next;
        rec.term_dest = NetDest(rs);
        rec.term_dest.add(dir_mid);

        if ((int)m_recs.size() != idx) {
            fatal("TraceReplay: plan record index %d out of order", idx);
        }
        m_recs.push_back(rec);
    }
    if (!saw_meta || expected_recs != (long)m_recs.size()) {
        fatal("TraceReplay: plan %s malformed (meta=%d, recs=%d)",
              plan_path, saw_meta, expected_recs);
    }

    // arrival-key map + release groups (one group per relay continuation)
    m_arrival.assign(m_recs.size(), ArrivalEntry());
    m_rec_group.assign(m_recs.size(), -1);
    for (size_t i = 0; i < m_recs.size(); i++) {
        TraceRec &rec = m_recs[i];
        if (rec.kind != 2) {
            continue;
        }
        if (rec.ups.empty()) {
            fatal("TraceReplay: relay rec %s has no upstream", rec.rid);
        }
        int gid = (int)m_groups.size();
        HoldGroup g;
        g.cont = (int)i;
        g.group_size = (int)(rec.ups.size() + rec.abs.size());
        // single-member groups: no arrival gate (the arriving stream IS
        // the member; cut-through rewrite at head time when deps allow).
        // merge groups: gate on every member burst's arrival.
        g.arrivals_remaining = (g.group_size > 1) ? g.group_size : 0;
        g.afters_ok = rec.afters.empty();
        g.fired = false;
        // In-network reduction realization (--enable-reduction): a genuine
        // merge whose continuation leaves this router one hop away, every
        // member burst ending its hop here on a distinct non-tapped stream,
        // and every member carrying the continuation's flit count (the
        // engine reduces flit_index-wise, so the contributors must line up).
        if (m_red_in_router && g.group_size > 1 && !rec.tap &&
            rec.owner != rec.next) {
            const int dr = rec.next / m_fabric_cols
                           - rec.owner / m_fabric_cols;
            const int dc = rec.next % m_fabric_cols
                           - rec.owner % m_fabric_cols;
            bool ok = ((dr < 0 ? -dr : dr) + (dc < 0 ? -dc : dc)) == 1;
            const int cont_flits = flitsForBytes(rec.bytes);
            for (int a : rec.ups) {
                ok = ok && m_recs[a].next == rec.owner &&
                     m_recs[a].owner != m_recs[a].next &&
                     !m_arrival[a].tap &&
                     flitsForBytes(m_recs[a].bytes) == cont_flits;
            }
            for (int a : rec.abs) {
                ok = ok && m_recs[a].next == rec.owner &&
                     m_recs[a].owner != m_recs[a].next &&
                     !m_arrival[a].tap &&
                     flitsForBytes(m_recs[a].bytes) == cont_flits;
            }
            g.engine = ok;
        }
        m_groups.push_back(g);
        m_rec_group[i] = gid;

        for (size_t k = 0; k < rec.ups.size(); k++) {
            const int a = rec.ups[k];
            m_arrival[a].conts.push_back({(int)i, false});
            m_arrival[a].hold_id = gid;
            m_arrival[a].red_slot = g.engine ? (int)k : -1;
        }
        for (size_t k = 0; k < rec.abs.size(); k++) {
            const int a = rec.abs[k];
            m_arrival[a].conts.push_back({(int)i, true});
            m_arrival[a].hold_id = gid;
            m_arrival[a].red_slot =
                g.engine ? (int)(rec.ups.size() + k) : -1;
        }
        if (rec.tap) {
            // the arriving router is a msg dst: virtual tap delivery
            m_arrival[rec.ups[0]].tap = true;
        }
    }
    // branch arrivals: every continuation shares the arrival router and
    // msg, hence the same tap flag; OR them into the member's entry
    for (const auto &rec : m_recs) {
        if (rec.kind != 2) continue;
        for (int a : rec.ups) {
            m_arrival[a].tap = m_arrival[a].tap || rec.tap;
        }
    }
    // [A3] XY TURN MODE: pre-compute each arrival's rewrite-eligible
    // continuation.  The plan guarantees chains turn at most once,
    // ROW->COL only (never COL->ROW, never U-turn) -- the compiler's
    // dateline/CDG check enforces this.  An in-network run may therefore
    // be (row-only) or (row-then-col): the single XY turn happens
    // in-network, since channel dependencies only ever flow ROW->COL
    // (one-way), the channel graph stays acyclic with vcs_per_vnet == 1
    // (no VC classes).  turn_allowed() rejects COL->ROW and U-turns.
    for (size_t a = 0; a < m_arrival.size(); a++) {
        ArrivalEntry &e = m_arrival[a];
        if (e.conts.empty()) {
            continue;
        }
        const TraceRec &arr = m_recs[a];
        int dr = arr.next / m_fabric_cols - arr.owner / m_fabric_cols;
        int dc = arr.next % m_fabric_cols - arr.owner % m_fabric_cols;
        for (auto &c : e.conts) {
            const TraceRec &cc = m_recs[c.rec];
            int cr = cc.next / m_fabric_cols - cc.owner / m_fabric_cols;
            int cc2 = cc.next % m_fabric_cols - cc.owner % m_fabric_cols;
            if (!turn_allowed(dr, dc, cr, cc2)) {
                continue;
            }
            // prefer the straight continuation if several qualify
            if (e.straight_cont < 0 || (cr == dr && cc2 == dc)) {
                e.straight_cont = c.rec;
            }
            if (cr == dr && cc2 == dc) {
                break;
            }
        }
    }

    // In-router replication eligibility: every continuation of the arrival
    // must be on the SAME axis.  Then one packet never spans both dimensions
    // and the row->col-only channel argument still holds; a mixed-axis fork
    // (row leg + col leg) that replication would have to wait for both
    // dimensions at once -- which deadlocks (measured on s4-layer-a/b) --
    // keeps the tester-leg fallback.
    //
    // Eligibility is a property of the plan shape, not of a config: the
    // in-router engine realizes an eligible fork when it is enabled, and the
    // owning tester re-injects the legs when it is not.
    {
        for (auto &e : m_arrival) {
            if (e.conts.size() < 2) {
                continue;
            }
            const TraceRec &c0 = m_recs[e.conts[0].rec];
            const int dr0 = c0.next / m_fabric_cols - c0.owner / m_fabric_cols;
            bool same_axis = true;
            for (auto &c : e.conts) {
                const TraceRec &cc = m_recs[c.rec];
                const int cr = cc.next / m_fabric_cols
                               - cc.owner / m_fabric_cols;
                if ((dr0 != 0) != (cr != 0)) {
                    same_axis = false;
                    break;
                }
            }
            // Cross-axis (mixed-dimension) replication is only safe for
            // single-flit fan-outs.  A *multi-flit* packet replicated across
            // row and col keeps both leg VCs allocated for the whole packet
            // and needs credits in both dimensions for every flit, so it ends
            // up holding a buffer slot in one dimension while waiting for the
            // other -- that two-phase hold is exactly what dimension-order
            // routing forbids, and it deadlocks (reproduced on s4-layer-a/b:
            // 14-record row-0 E/W cycle, each packet also holding an
            // already-dispatched col copy).  Single-flit cross-axis fan-outs
            // never wait across flits and were verified deadlock-free.
            const int nflits = flitsForBytes(m_recs[e.conts[0].rec].bytes);
            e.replicate = same_axis || (nflits == 1);
        }
    }

    for (const auto &rec : m_recs) {
        panic_if(rec.term_dest.getSize() == 0,
                 "TraceReplay: rec %s term_dest empty (rs %p)",
                 rec.rid, (void *)rs);
    }
    // A branch continuation (k > 1 continuations of one arrival) is
    // realized by the branch rewrite at the member's HEAD arrival --
    // external after deps cannot gate it there.  The plan compiler must
    // not emit that combination.
    for (const auto &arr : m_arrival) {
        if (arr.conts.size() > 1) {
            for (auto &c : arr.conts) {
                panic_if(!m_recs[c.rec].afters.empty(),
                         "TraceReplay: branch continuation rec %s carries "
                         "external after deps (unsupported plan shape)",
                         m_recs[c.rec].rid);
            }
        }
    }
    // per-router local dir destination (for the hold-eject path)
    m_local_dest.resize(m_num_routers);
    for (int r = 0; r < m_num_routers; r++) {
        MachineID dir_mid;
        dir_mid.type = MachineType_Directory;
        dir_mid.num = r;
        m_local_dest[r] = NetDest(rs);
        m_local_dest[r].add(dir_mid);
    }

    // Fan-out is realized in exactly one place: the in-router multicast
    // engine.  This branch has no copy-leg (serial/parallel) replication any
    // more, so a plan with a fan-out REQUIRES --enable-multicast, and an
    // engine with no fan-out in the plan would never admit a packet.
    m_forks = 0;
    for (const auto &a : m_arrival) {
        if (a.conts.size() > 1 || a.replicate)
            m_forks++;
    }
    fatal_if(!m_rep_in_router && !m_fanout_reinject && m_forks > 0,
             "TraceReplay: %s has %d fan-out point(s) but neither "
             "--enable-multicast nor --trace-fanout-reinject is set: "
             "in-router fork is the only in-network replication in this "
             "build (the legacy serial/parallel copy legs were removed)",
             plan_path, m_forks);
    fatal_if(m_rep_in_router && m_fanout_reinject,
             "TraceReplay: --enable-multicast and --trace-fanout-reinject "
             "are two different fan-out realizations (in-router fork vs "
             "eject + owning-tester re-inject); pick one", plan_path);
    fatal_if(m_rep_in_router && m_forks == 0,
             "TraceReplay: --enable-multicast is on but %s contains no "
             "fan-out point: the multicast engine would never admit a packet. "
             "Run a window with a fan-out or turn the engines off", plan_path);

    m_enabled = true;
    inform("TraceReplay: loaded %d records (%d release groups, %d fan-out "
           "points) from %s", (int)m_recs.size(), (int)m_groups.size(),
           m_forks, plan_path);
}

void
TraceReplay::windowStart(long rep_base)
{
    m_rep_base = rep_base;
    m_dgram_hook_cache.clear();
    for (auto &g : m_groups) {
        g.arrivals_remaining = g.group_size;
        g.afters_ok = m_recs[g.cont].afters.empty();
        g.fired = false;
    }
}

bool
TraceReplay::ackEligible(long tid)
{
    // Write-ack eligibility (spec 12.4): the default 'unicast' domain
    // answers only UNICAST records' popped relay writes with a RELAY_ACK;
    // multicast / reduce / allreduce records are fire-and-forget.  The
    // 'all' domain (GarnetNetwork param trace_ack_domain = "all", CLI
    // --trace-ack-domain=all) restores the pre-12.4 v1 semantics: every
    // popped relay write answers, whatever the record's kind (nothing is
    // ever counted as suppressed in that domain).
    // tid decodes as rep * n_recs + rec (reconcile_event_log.py agrees);
    // the modulo is window-independent, so the answer is stable even if
    // the pop happens during the drain tail of the previous window.
    if (tid < 0 || m_recs.empty())
        return true;
    if (m_ack_all_kinds)
        return true;
    const TraceRec &rec = m_recs[(int)(tid % (long)m_recs.size())];
    if (rec.skind != "unicast") {
        m_ackSuppressed++;
        return false;
    }
    return true;
}

TraceReplay::HookResult
TraceReplay::hook(Router *router, int inport, int vc, int trace_id,
     flit *t_flit)
{
    // AIGCIC_NOC flit-datagram: see the header.  Keyed by (router, rec):
    // a cache hit means a later flit of a record whose head was already
    // hooked AT THIS ROUTER -- replay the decision, fire no side effects.
    if (Network::getFlitDatagram()) {
        const uint64_t key =
            ((uint64_t)(unsigned)router->get_id() << 32) | (uint32_t)trace_id;
        auto it = m_dgram_hook_cache.find(key);
        if (it != m_dgram_hook_cache.end())
            return it->second;
        HookResult hr = hookCompute(router, inport, vc, trace_id, t_flit);
        m_dgram_hook_cache[key] = hr;
        return hr;
    }
    return hookCompute(router, inport, vc, trace_id, t_flit);
}

TraceReplay::HookResult
TraceReplay::hookCompute(Router *router, int inport, int vc, int trace_id,
     flit *t_flit)
{
    HookResult hr;
    int rec = (int)(trace_id - m_rep_base);
    assert(rec >= 0 && rec < (int)m_recs.size());
    if (m_recs[rec].owner == router->get_id()) {
        // The stream was just injected by this router's tester: its
        // departure identity and destination are already correct (the NI
        // stamped rec's own next hop). No rewrite here -- the record's
        // continuation is consulted when the stream ARRIVES at next.
        // SEGMENTED MODE: no VC classes -- unconstrained grant.  Every
        // in-network run is single-axis monotone (bends split the
        // packet), so the per-direction channel DAGs alone make any
        // vcs_per_vnet (including 1) deadlock-free.
        hr.cls = -1;
        DPRINTF(RubyNetwork, "trace hook router %d rec %d: source pass\n",
                router->get_id(), rec);
        if (m_scheduler->logging()) {
            m_scheduler->event("HOOK", m_rep_base + rec, router->get_id(),
                               "act=PASS");
        }
        return hr;  // HOOK_NORMAL
    }
    if (m_recs[rec].next != router->get_id()) {
        panic("trace hook: rec %d (next=%d) hooked at router %d",
              rec, m_recs[rec].next, router->get_id());
    }
    const ArrivalEntry &e = m_arrival[rec];
    DPRINTF(RubyNetwork, "trace hook router %d rec %d: %d conts\n",
            router->get_id(), rec, (int)e.conts.size());

    if (e.conts.empty()) {
        // terminal: normal routing ejects the stream into the local dir.
        // With trace_tap_real this eject IS the tap delivery (the stream
        // ends at this dst router); without it the delivery stays virtual.
        if (e.tap) {
            m_tapDelivered++;
            m_tapDeliveredBytes += m_recs[rec].bytes;
            if (m_tap_real) {
                m_tapLocalDelivered++;
                m_tapLocalDeliveredBytes += m_recs[rec].bytes;
            }
            m_scheduler->tapDelivered(m_rep_base + rec, m_recs[rec].bytes);
        }
        if (m_scheduler->logging()) {
            m_scheduler->event("HOOK", m_rep_base + rec, router->get_id(),
                               "act=TERMINAL");
        }
        return hr;  // HOOK_NORMAL
    }

    if (e.conts.size() == 1) {
        // Single continuation.  Two cases (trace-replay-spec.md 5.1):
        //
        // * single-member group (plain relay / after-hold): cut-through
        //   REWRITE when the continuation's external deps are already
        //   cleared; otherwise EJECT into the local dir -- the continuation
        //   is then realized by one re-injection leg once this burst has
        //   fully arrived (the one-member gate is armed here) and the deps
        //   clear.  No buffer slots are held while waiting, so no credit
        //   deadlock can form.
        //
        // * multi-member group (merge, group_size > 1): a member stream is
        //   NEVER rewritten at head arrival.  The continuation is realized
        //   exactly once, by a re-injection leg, after EVERY member burst
        //   has fully arrived: the group gate was armed to group_size at
        //   load/windowStart and each member's arrival completion
        //   decrements it in onArrival().  Members are ejected to the
        //   local dir and drained; touching arrivals_remaining here would
        //   clobber the group's member count.
        const TraceRec &cont = m_recs[e.conts[0].rec];
        HoldGroup &g = m_groups[m_rec_group[e.conts[0].rec]];
        DPRINTF(RubyNetwork, "trace hook router %d rec %d single cont %d "
                "size %d rem %d afters_ok %d\n", router->get_id(), rec,
                g.cont, g.group_size, g.arrivals_remaining, g.afters_ok);
        // [A3] XY TURN MODE: the continuation may turn ROW->COL in-network
        // (the plan's chains are row-then-col; channel deps stay one-way
        // row->col, so vcs_per_vnet == 1 remains deadlock-free).  Only a
        // COL->ROW turn or a same-axis reversal (U-turn -- must not exist
        // in an XY plan; turn_allowed() is the runtime guard) splits the
        // packet.
        const TraceRec &arr_rec = m_recs[rec];
        int dr = arr_rec.next / m_fabric_cols - arr_rec.owner / m_fabric_cols;
        int dc = arr_rec.next % m_fabric_cols
                 - arr_rec.owner % m_fabric_cols;
        int cr = cont.next / m_fabric_cols - cont.owner / m_fabric_cols;
        int cc = cont.next % m_fabric_cols - cont.owner % m_fabric_cols;
        bool bend = !turn_allowed(dr, dc, cr, cc);
        if (g.group_size == 1 && g.afters_ok && !bend) {
            hr.action = HOOK_REWRITE;
            hr.outport = router->traceOutportForNext(cont.next,
                                                    t_flit->get_vnet());
            hr.next = cont.next;
            hr.cont = m_rep_base + g.cont;
            hr.cls = -1;                  // segmented: no VC classes
            hr.net_dest = cont.term_dest;
            // real tap: a copy of this stream is ejected through the Local
            // output port.  It is the FIRST leg (before the in-network one)
            // so in serial mode the local delivery starts in the same cycle
            // as the forward hop and stays aligned with the virtual-tap
            // timing (TAP at ARRIVE, not half a packet later).
            if (e.tap && m_tap_real)
                deliverLocalTap(router, hr, inport, t_flit, rec);
            g.fired = true;   // realized by this rewrite; no re-inject leg
            m_relayRewrites++;
            if (m_scheduler->logging()) {
                m_scheduler->event("RELAY", m_rep_base + rec,
                                   router->get_id(),
                                   "act=REWRITE cont=" +
                                   std::to_string(hr.cont));
            }
            return hr;
        }
        if (g.group_size == 1) {
            // single member with deps pending: arm the one-member gate --
            // this burst's arrival completion is the group's only arrival
            g.arrivals_remaining = 1;
        } else {
            m_relayDrainFlits += flitsForBytes(m_recs[rec].bytes);
        }
        hr.action = HOOK_EJECT;
        hr.cls = -1;                  // segmented: no VC classes
        hr.cont = m_rep_base + g.cont;
        hr.net_dest = m_local_dest[router->get_id()];
        m_relayHolds++;
        if (m_scheduler->logging()) {
            m_scheduler->event("RELAY", m_rep_base + rec, router->get_id(),
                               std::string("act=EJECT cont=") +
                               std::to_string(hr.cont) +
                               (bend ? " bend=1" : ""));
        }
        return hr;
    }

    // branch arrival (k > 1 continuations).  [A3] XY TURN MODE: any
    // rewrite-eligible continuation (straight or row->col turn) may be
    // realized by the cut-through rewrite -- e.straight_cont holds the
    // preferred one (straight preferred over turn); all other
    // continuations are re-injected as legs by their owning testers when
    // this burst completes.
    for (auto &c : e.conts) {
        m_groups[m_rec_group[c.rec]].fired = true;
    }
    // No VC class mapping: every leg (the primary and any fan-out copy) is
    // granted unconstrained.  Fan-out copies are realized by the in-router
    // engine, whose branches allocate a plain free VC of their vnet.

    // which continuation is realized by the in-network rewrite here
    int primary = e.straight_cont;
    if (primary < 0 && e.replicate && m_rep_in_router) {
        // replication needs a primary stream to carry the arriving burst;
        // any rewrite-eligible continuation works (turn_allowed is checked by
        // the compiler's F17 gate)
        primary = e.conts[0].rec;
    }
    if (primary >= 0) {
        const TraceRec &cont = m_recs[primary];
        const int pdr = cont.next / m_fabric_cols - cont.owner / m_fabric_cols;
        hr.action = HOOK_REWRITE;
        hr.outport = router->traceOutportForNext(cont.next,
                                                t_flit->get_vnet());
        hr.next = cont.next;
        hr.cont = m_rep_base + primary;
        hr.cls = -1;
        hr.net_dest = cont.term_dest;
        // real tap: the Local copy is the FIRST fan-out leg (serial order:
        // local before the network legs), for the same timing reason as the
        // single-continuation path above.
        if (e.tap && m_tap_real)
            deliverLocalTap(router, hr, inport, t_flit, rec);
        m_relayRewrites++;
        if (e.replicate && m_rep_in_router) {
            // In-router replication: the arriving burst is also copied to
            // every other continuation's output port (each copy keeps its
            // own record id, so the scheduler's arrival bookkeeping is
            // unchanged).  onArrival() does NOT dispatch tester legs here.
            for (auto &c : e.conts) {
                if (c.rec == primary) {
                    continue;
                }
                const TraceRec &cp = m_recs[c.rec];
                CopyInfo ci;
                ci.cont = m_rep_base + c.rec;
                ci.next = cp.next;
                ci.net_dest = cp.term_dest;
                ci.cls = -1;
                hr.copies.push_back(ci);
                m_mcastCopies++;
                if (m_scheduler->logging()) {
                    m_scheduler->event("RELAY", m_rep_base + rec,
                                       router->get_id(),
                                       "act=COPY cont=" +
                                       std::to_string(ci.cont));
                }
            }
        }
        if (m_scheduler->logging()) {
            m_scheduler->event("RELAY", m_rep_base + rec, router->get_id(),
                               "act=BRANCH cont=" + std::to_string(hr.cont));
        }
        return hr;
    }
    // no straight continuation: eject; onArrival dispatches legs for all
    hr.action = HOOK_EJECT;
    hr.cls = -1;
    hr.net_dest = m_local_dest[router->get_id()];
    m_relayHolds++;
    if (m_scheduler->logging()) {
        m_scheduler->event("RELAY", m_rep_base + rec, router->get_id(),
                           "act=BRANCH cont=" + std::to_string(hr.cont));
    }
    return hr;
}

int
TraceReplay::flitsForBytes(int bytes) const
{
    int flits = (bytes + m_flit_bytes - 1) / m_flit_bytes;
    if (Network::getDataHeaderFlit())
        flits += 1;
    return flits;
}

int
TraceReplay::expectedFlits(int trace_id) const
{
    int rec = (int)(trace_id - m_rep_base);
    assert(rec >= 0 && rec < (int)m_recs.size());
    return flitsForBytes(m_recs[rec].bytes);
}

void
TraceReplay::releaseReduction(int router_id, uint64_t reduction_id)
{
    if (!m_scheduler || !m_red_in_router)
        return;
    GarnetNetwork *net = m_scheduler->network();
    if (!net)
        return;
    Router *router = net->getRouter(router_id);
    ReductionUnit *ru = router ? router->getReductionUnit() : nullptr;
    if (ru && ru->enabled()) {
        // epoch is always 0 in trace replay: the reduction id (the merge
        // continuation's global tid) is unique per window repetition
        ru->releaseResult((uint32_t)router_id, reduction_id, 0);
    }
}

void
TraceReplay::reductionEmitted(uint64_t reduction_id)
{
    if (!m_scheduler || !m_scheduler->logging())
        return;
    const long tid = (long)reduction_id;
    const int rec = (int)(tid - m_rep_base);
    if (rec < 0 || rec >= (int)m_recs.size())
        return;
    // RELAY act=REDUCE: the merge's realization point -- the combined payload
    // is being emitted as the continuation stream (no tester re-inject leg).
    m_scheduler->event("RELAY", tid, m_recs[rec].owner,
                       "act=REDUCE cont=" + std::to_string(tid));
}

// Map a plan op id (A16, M03, ...) to the reduction op the engine applies.
// Only the flit stream matters for timing; the payload itself is synthetic
// (32 B per flit), so A/M/P select a combine function and everything else
// falls back to Sum.
static ReductionOp
reductionOpFor(const std::string &op)
{
    if (op.empty())
        return ReductionOp::Sum;
    switch (op[0]) {
      case 'P': return ReductionOp::Prod;
      case 'M': return ReductionOp::Max;
      case 'N': return ReductionOp::Min;
      default:  return ReductionOp::Sum;
    }
}

TraceReplay::ReductionHint
TraceReplay::reductionHint(int router_id, int trace_id) const
{
    ReductionHint h;
    if (!m_enabled || !m_red_in_router || trace_id < 0)
        return h;
    const int rec = (int)(trace_id - m_rep_base);
    if (rec < 0 || rec >= (int)m_recs.size())
        return h;
    const TraceRec &r = m_recs[rec];
    // Only a burst that ENDS its hop at this router can be consumed here (a
    // source pass or a transiting stream keeps following its own hop).
    if (r.owner == router_id || r.next != router_id)
        return h;
    const ArrivalEntry &e = m_arrival[rec];
    if (e.hold_id < 0 || e.conts.size() != 1 || e.tap || e.red_slot < 0)
        return h;
    const HoldGroup &g = m_groups[e.hold_id];
    if (!g.engine)
        return h;
    const TraceRec &cont = m_recs[g.cont];
    const int flits = flitsForBytes(r.bytes);
    if (flits != flitsForBytes(cont.bytes))
        return h;

    h.eligible = true;
    // one root tree per merge-owner router: its id is the router id (the
    // driver generates this tree from the plan, see
    // --reduction-tree-from-plan)
    h.tree_id = (uint32_t)router_id;
    h.reduction_id = (uint64_t)(m_rep_base + g.cont);
    h.epoch = 0;
    h.op = reductionOpFor(cont.op);
    h.dtype = ReductionType::UInt64;
    h.element_count = InNetPayloadBytes / 8;
    h.payload_flits = (uint32_t)flits;
    h.source_slot = e.red_slot;
    h.num_contributors = (uint32_t)g.group_size;
    h.gated = !g.afters_ok;
    h.result_route.dest_router = cont.next;
    h.result_route.trace_id = m_rep_base + g.cont;
    h.result_route.net_dest = cont.term_dest;
    h.result_route.vnet = -1;
    return h;
}

void
TraceReplay::onArrival(int router_id, int inport, int vc, int trace_id,
                       Router *router)
{
    int rec = (int)(trace_id - m_rep_base);
    assert(rec >= 0 && rec < (int)m_recs.size());
    if (m_recs[rec].owner == router_id) {
        // tail buffered at the SOURCE router: the burst was just injected
        // (all flits entered the source's input unit); the record's
        // delivery event fires when it reaches its next hop
        return;
    }
    // the stream identified by 'rec' must arrive at the record's own next
    // hop; a mismatch means an identity/routing bug upstream
    if (m_recs[rec].next != router_id) {
        panic("trace arrival: rec %d (next=%d) arrived at router %d",
              rec, m_recs[rec].next, router_id);
    }
    const ArrivalEntry &e = m_arrival[rec];
    DPRINTF(RubyNetwork, "trace arrival router %d rec %d\n", router_id, rec);

    m_scheduler->arrivalDone(m_rep_base + rec);

    if (e.conts.empty()) {
        return;
    }

    if (e.tap && !m_tap_real) {
        // virtual tap delivery (trace_tap_real=false): counted here, at the
        // burst-completion arrival.  With tap_real the delivery is counted
        // where the copy is ejected (hook: TAP_LOCAL / terminal).
        m_tapDelivered++;
        m_tapDeliveredBytes += m_recs[rec].bytes;
        m_scheduler->tapDelivered(m_rep_base + rec, m_recs[rec].bytes);
    }
    if (e.conts.size() > 1 && !(e.replicate && m_rep_in_router)) {
        // branch: every continuation except the straight one (realized by
        // the hook's rewrite) is re-injected by its owning tester -- either
        // because the engine is off or because the fork is not
        // replication-eligible (mixed-axis multi-flit)
        for (size_t i = 0; i < e.conts.size(); i++) {
            if (e.conts[i].rec == e.straight_cont) {
                continue;
            }
            m_branchLegs++;
            m_scheduler->relayLeg(m_rep_base + e.conts[i].rec);
        }
    }

    if (e.hold_id >= 0) {
        HoldGroup &g = m_groups[e.hold_id];
        if (g.arrivals_remaining > 0) {
            g.arrivals_remaining--;
            if (g.arrivals_remaining == 0) {
                // maybeFire takes the CONTINUATION REC index (it maps it
                // through m_rec_group); e.hold_id is the GROUP id -- the
                // two id spaces are unrelated and were previously mixed,
                // which silently gated every merge/after-hold release.
                maybeFire(g.cont);
            }
        }
    }
}

void
TraceReplay::aftersCleared(int cont)
{
    int gid = m_rec_group[cont];
    if (gid < 0) {
        return;
    }
    HoldGroup &g = m_groups[gid];
    g.afters_ok = true;
    if (g.engine) {
        // open the emit gate as early as possible: the operation may already
        // be fully collected and waiting only on this dependency
        releaseReduction(m_recs[cont].owner, m_rep_base + cont);
    }
    maybeFire(cont);
}

// The release of an ejected continuation: every member burst fully
// arrived at this router AND the continuation's external after deps are
// cleared -> the owning tester re-injects the continuation's stream.
void
TraceReplay::maybeFire(int cont)
{
    int gid = m_rec_group[cont];
    if (gid < 0) {
        return;
    }
    HoldGroup &g = m_groups[gid];
    DPRINTF(RubyNetwork, "trace maybeFire rec %d: rem %d afters %d "
            "fired %d\n", cont, g.arrivals_remaining, g.afters_ok, g.fired);
    if (g.fired || g.arrivals_remaining > 0 || !g.afters_ok) {
        return;
    }
    g.fired = true;
    if (g.engine) {
        // the merge router's reduction tree emits the combined payload as the
        // continuation stream; there is no tester re-inject leg
        releaseReduction(m_recs[g.cont].owner, m_rep_base + g.cont);
        return;
    }
    m_relayDrains++;
    m_scheduler->relayLeg(m_rep_base + g.cont);
}

void
TraceReplay::regStats(const std::string &prefix)
{
    m_relayRewrites
        .name(prefix + ".trace_relay_rewrites")
        .desc("trace replay: head-flit destination rewrites")
        ;
    m_relayHolds
        .name(prefix + ".trace_relay_holds")
        .desc("trace replay: streams ejected at merge/after-hold points "
              "(realized via re-inject legs)")
        ;
    m_relayDrains
        .name(prefix + ".trace_relay_drains")
        .desc("trace replay: continuations realized via re-inject legs "
              "(merge/after-hold releases)")
        ;
    m_relayDrainFlits
        .name(prefix + ".trace_relay_drain_flits")
        .desc("trace replay: merge member-stream flits ejected at the "
              "merge router (dropped, not continued)")
        ;
    m_tapDelivered
        .name(prefix + ".trace_tap_delivered")
        .desc("trace replay: virtual tap deliveries (msg dst arrivals)")
        ;
    m_tapDeliveredBytes
        .name(prefix + ".trace_tap_delivered_bytes")
        .desc("trace replay: bytes delivered virtually at taps "
              "(trace_tap_real=false only)")
        ;
    m_tapLocalDelivered
        .name(prefix + ".trace_tap_local_delivered")
        .desc("trace replay: tap copies delivered locally (trace_tap_real="
              "true): through the per-input-port copy buffer (copybuf mode: "
              "no Local port, no VC/credit) or as an extra LOCAL branch of "
              "the multicast engine (branch mode: real Local port packet)")
        ;
    m_tapLocalDeliveredBytes
        .name(prefix + ".trace_tap_local_delivered_bytes")
        .desc("trace replay: bytes of the tap copies counted by "
              "trace_tap_local_delivered (copy buffer in copybuf, Local port "
              "packet in branch)")
        ;
    m_branchLegs
        .name(prefix + ".trace_branch_legs")
        .desc("trace replay: branch legs re-injected by testers (mixed-axis "
              "forks the same-axis engine cannot cover; a plan with a fan-out "
              "requires the engine)")
        ;
    m_mcastCopies
        .name(prefix + ".trace_mcast_copies")
        .desc("trace replay: same-axis fan-out copies emitted in-router "
              "(multicast engine on)")
        ;
    m_ackSuppressed
        .name(prefix + ".trace_ack_suppressed")
        .desc("trace replay: RelayPut pops NOT answered with a RELAY_ACK "
              "(--trace-write-ack): the record is multicast/reduce/"
              "allreduce (unicast-only ack domain, spec 12.4; always 0 "
              "under --trace-ack-domain=all)")
        ;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
