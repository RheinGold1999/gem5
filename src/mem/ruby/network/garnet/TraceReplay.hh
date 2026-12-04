/*
 * Copyright (c) 2025 AIGCIC_NOC project.
 *
 * Trace-replay engine for the garnet network.
 *
 * Consumes the plan produced by tools/trace_plan/compile_trace_plan.py
 * (one line per trace record) and implements the in-network relay semantics:
 *
 *   * Every record is one hop. A stream injected by a tester carries the
 *     record's index in RouteInfo::trace_id. At each router the input unit
 *     consults hook() with that id:
 *       - no arrival entry  -> terminal: normal routing ejects to the dir;
 *       - single continuation -> REWRITE: the head flit's destination is
 *         rewritten to the continuation's next hop and the stream identity
 *         becomes the continuation's record (cut-through at head arrival,
 *         body/tail flits follow the input VC).  [A3] XY turn mode: the
 *         continuation may turn ROW->COL in-network (chains never turn
 *         COL->ROW, never U-turn -- the one-way row->col dependency keeps
 *         the channel graph acyclic with vcs_per_vnet == 1);
 *       - held continuation (external after deps not yet cleared, or a
 *         merge waiting for members) -> HOLD: the stream buffers in its
 *         input VC without route computation; release is driven by
 *         aftersCleared() / onArrival() (see below). Credits are not
 *         returned while held, which backpressures the upstream naturally.
 *   * Merges and after-holds: the stream is EJECTED into the local dir
 *     (no buffer slots held -- no credit/path deadlock can form); the
 *     continuation's stream is re-injected by the owning tester's dynamic
 *     leg queue when every member burst has fully arrived and the
 *     continuation's external after deps are cleared. Ejected flits
 *     cross no inter-router links, so link counts stay at the trace's.
 *   * Taps: when the arriving router is itself a message destination, the
 *     copy that the core would receive is delivered virtually (event to the
 *     scheduler at burst completion) -- no local-port flits, which keeps
 *     every inter-router link count exactly at the trace's links.csv.
 *   * Branches (one arrival, k>1 continuations): the first continuation is
 *     the rewrite; the extra legs are re-injected by the owning tester as
 *     RELAY_PUTX write requests at burst completion (scheduler relayLeg).
 *
 * All state is per window repetition; repetitions never overlap (the
 * scheduler starts the next one only after every record of the previous
 * one reached arrival completion), so windowStart() resets it.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_TRACEREPLAY_HH__
#define __MEM_RUBY_NETWORK_GARNET_TRACEREPLAY_HH__

#include <fstream>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include "base/statistics.hh"
#include "base/types.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh"

namespace gem5
{

namespace ruby
{

class TraceScheduler;

namespace garnet
{

class Router;
class GarnetNetwork;
class flit;

class TraceReplay
{
  public:
    enum HookAction { HOOK_NORMAL, HOOK_REWRITE, HOOK_EJECT };

    // One fan-out copy realized in-network (enable_multicast).  The FIRST
    // copy rides `HookResult::outport/next/net_dest` (the primary
    // continuation); the rest are listed in `HookResult::copies` and the
    // in-router multicast engine replicates the stream to each of them.
    struct CopyInfo
    {
        int cont = -1;       // global tid of the copy's record
        int next = -1;       // its destination router (one hop from here);
                             // next == this router => a LOCAL (tap) leg
        NetDest net_dest;    // routing-table destination for that hop
        int cls = -1;        // VC class of this leg (-1 = unconstrained)
    };

    struct HookResult
    {
        HookAction action = HOOK_NORMAL;
        int outport = -1;    // REWRITE: pre-computed output port
        int next = -1;       // REWRITE: rewritten dest router
        int cont = -1;       // continuation GLOBAL tid (new stream identity;
                             // RouteInfo::trace_id must stay global across
                             // window repetitions -- hooks map tid-rep_base)
        int cls = -1;        // REWRITE: dateline VC class (0/1)
        // REWRITE/EJECT: the routing-table destination (the dir agent at
        // 'next', or the local dir for EJECT); travels with every rewrite
        // exactly like dest_router.
        NetDest net_dest;
        // In-router replication (engine on): extra fan-out copies.  Empty
        // means "no replication" -- either not a branch, or the engine is
        // off (the legs are then re-injected by the owning tester) -- or
        // the fork is not replication-eligible (see ArrivalEntry).
        std::vector<CopyInfo> copies;
    };

    TraceReplay();

    void setScheduler(TraceScheduler *sched) { m_scheduler = sched; }
    // Write-ack event sink (--trace-write-ack, spec 12); null when no
    // trace replay is armed (controllers treat it as a no-op).
    TraceScheduler *scheduler() const { return m_scheduler; }

    // Write-ack eligibility (spec 12.4): in the default 'unicast' domain
    // a popped relay write is answered with a RELAY_ACK only when its
    // record is UNICAST; multicast, reduce and allreduce records are
    // fire-and-forget (no B response), counted in m_ackSuppressed.  The
    // 'all' domain (GarnetNetwork param trace_ack_domain = "all", CLI
    // --trace-ack-domain=all) restores the pre-12.4 v1 semantics: every
    // popped relay write answers, whatever the record's kind.
    // Returns true for any tid without a record (non-trace traffic never
    // calls here: the callers gate on trace_write_ack).
    bool ackEligible(long tid);
    void setAckAllKinds(bool on) { m_ack_all_kinds = on; }

    // Who realizes a plan fan-out: with the in-router multicast engine
    // enabled (--enable-multicast) the router replicates, so the hook emits
    // the fan-out as `HookResult::copies`; otherwise the owning tester
    // re-injects every branch leg as its own stream.  There is no third
    // mode: in-network replication exists only in the router engine.
    void setReplicationInRouter(bool on) { m_rep_in_router = on; }
    bool replicationInRouter() const { return m_rep_in_router; }

    // Fan-outs may also be replayed without the engine: eject at the fork
    // router and let the owning tester re-inject every non-straight leg as
    // its own stream (--trace-fanout-reinject; the legacy multicast-off
    // semantics).  This flag only relaxes the plan-load fatal -- the
    // hook/relay machinery is engine-independent either way.
    void setFanoutReinject(bool on) { m_fanout_reinject = on; }

    // Real tap delivery (GarnetNetwork param trace_tap_real): tap copies are
    // ejected through the Local output port (a Local leg in the fan-out
    // list, emitted FIRST) into the NI and the dir, instead of a virtual
    // tapDelivered event.
    void setTapReal(bool on) { m_tap_real = on; }
    bool tapReal() const { return m_tap_real; }

    // Reduction engine (GarnetNetwork param enable_reduction): a merge
    // group whose contributing members end their hop at the merge router is
    // realized by that router's in-network reduction tree instead of the
    // EJECT + tester re-inject path.  Set before loadPlan().
    void setReductionInRouter(bool on) { m_red_in_router = on; }
    bool reductionInRouter() const { return m_red_in_router; }

    // What the input unit needs to turn a merge-member burst into reduction
    // contributors.  Pure query: no events, no stats, no state change --
    // called once per member HEAD (and cached per VC by the input unit).
    struct ReductionHint
    {
        bool eligible = false;
        uint32_t tree_id = 0;         // root tree of the merge-owner router
        uint64_t reduction_id = 0;    // the merge continuation's global tid
        uint32_t epoch = 0;
        ReductionOp op = ReductionOp::Sum;
        ReductionType dtype = ReductionType::UInt64;
        uint32_t payload_flits = 0;   // == the member burst's flit count
        uint32_t element_count = 1;
        int32_t source_slot = -1;     // ordinal of this member in the group
        uint32_t num_contributors = 0;
        bool gated = false;           // continuation's after deps pending
        RouteInfo result_route;       // dest_router/trace_id/net_dest of cont
    };
    ReductionHint reductionHint(int router_id, int trace_id) const;

    // The combined payload of a trace merge is on the wire (called once per
    // operation, at its first result flit).  Logs RELAY act=REDUCE so the
    // event-log reconciliation can see the realization point.
    void reductionEmitted(uint64_t reduction_id);

    // Open the emit gate of a gated merge operation (the scheduler cleared
    // the continuation's external after deps).
    void releaseReduction(int router_id, uint64_t reduction_id);

    bool enabled() const { return m_enabled; }

    // Parse <window>/_plan/plan.txt. fabric_cols must match the network's
    // column count (router id = row * fabric_cols + col).
    void loadPlan(const std::string &plan_path, int fabric_cols,
                  int num_routers, RubySystem *rs);

    // Called at window (repetition) start: resets merge/hold state.
    // rep_base is the global record-id offset of this repetition.
    void windowStart(long rep_base);

    // Input-unit hook, invoked once per HEAD/HEAD_TAIL flit of a trace
    // stream (trace_id >= 0) before route computation.
    HookResult hook(Router *router, int inport, int vc, int trace_id,
                    flit *t_flit);

    // AIGCIC_NOC flit-datagram: every flit is HEAD_TAIL and therefore
    // takes the head path, so hook() would fire per FLIT of a record
    // while its side effects (tap delivery, RELAY events, HoldGroup
    // state, hook stats) are per RECORD AND PER ROUTER: a stream PASSes
    // through transit routers but is REWITTEN/EJECTed at its next-hop
    // (fork) router.  The cache is therefore keyed by (router, record):
    // the first flit of a record at a given router computes and caches
    // the decision, every later flit of the same record at that router
    // replays it without re-triggering side effects.  Cleared at
    // windowStart (ids are per-repetition anyway).
    std::unordered_map<uint64_t, HookResult> m_dgram_hook_cache;

    // The uncached, side-effectful hook body (wormhole mode calls this
    // directly: the head flit is the only hook consumer).
    HookResult hookCompute(Router *router, int inport, int vc, int trace_id,
                           flit *t_flit);

    // Realize one LOCAL tap copy of record 'rec' at 'router'.  Two
    // realizations (GarnetNetwork param trace_tap_copybuf):
    //   * copybuf: clone the copy into the input port's own FIFO; the local
    //     out NI reads one flit per buffer per cycle in parallel with the
    //     ordinary Local port, so the copy takes no copy leg / out-VC / SA
    //     grant / credit (the primary stream keeps no-tap timing);
    //   * otherwise: append a Local copy leg to hr.copies (the pre-existing
    //     per-flit / packet realization on the Local output port).
    void deliverLocalTap(Router *router, HookResult &hr, int inport,
                         flit *t_flit, int rec);

    // Expected flit count of the burst carrying 'tid' (spec 6: the burst
    // completion asserts the arrived flit count against the plan).
    int expectedFlits(int trace_id) const;

    // The scheduler cleared the external after deps of record 'cont' (a
    // relay continuation). May fire the re-injection leg.
    void aftersCleared(int cont);

    // Burst completion: the tail flit of record 'trace_id' was just buffered
    // at 'router_id'. Fires arrival events and merge bookkeeping.
    void onArrival(int router_id, int inport, int vc, int trace_id,
                   Router *router);

    // Global record id of a window-local index for the current repetition.
    int globalTid(int rec) const { return m_rep_base + rec; }

    // plan accessors (used by the scheduler and the testers)
    int numRecs() const { return m_recs.size(); }
    int recKind(int rec) const { return m_recs[rec].kind; }
    int recOwner(int rec) const { return m_recs[rec].owner; }
    int recNext(int rec) const { return m_recs[rec].next; }
    int recBytes(int rec) const { return m_recs[rec].bytes; }
    int recMsg(int rec) const { return m_recs[rec].msg; }
    const std::vector<int> &recAfters(int rec) const
    { return m_recs[rec].afters; }
    const std::string &recOp(int rec) const { return m_recs[rec].op; }
    const std::string &recStage(int rec) const { return m_recs[rec].stage; }

    void regStats(const std::string &prefix);

    // stats
    statistics::Scalar m_relayRewrites;
    statistics::Scalar m_relayHolds;
    statistics::Scalar m_relayDrains;
    statistics::Scalar m_relayDrainFlits;
    statistics::Scalar m_tapDelivered;
    statistics::Scalar m_tapDeliveredBytes;
    statistics::Scalar m_tapLocalDelivered;
    statistics::Scalar m_tapLocalDeliveredBytes;
    statistics::Scalar m_branchLegs;
    statistics::Scalar m_mcastCopies;
    // write-ack eligibility (spec 12.4): RelayPut pops NOT answered with
    // a RELAY_ACK because the record is multicast/reduce/allreduce
    statistics::Scalar m_ackSuppressed;

  private:
    struct TraceRec
    {
        int kind = 0;        // 0=T(send) 1=R(root) 2=F(relay)
        int owner = 0;
        int seq = 0;
        int next = 0;
        int bytes = 0;
        int tap = 0;
        int cls = 0;
        int lclock = 0;
        int msg = 0;
        std::string op;
        std::string stage;
        std::string rid;
        std::string skind;  // window-semantic kind: unicast/multicast/
                            // reduce/allreduce (write-ack eligibility)
        NetDest term_dest;   // dir-agent destination at rec.next (terminal eject)
        std::vector<int> ups;     // listed same-msg upstream arrivals
        std::vector<int> abs;     // absorbed legs (this rec is the merge cont)
        std::vector<int> afters;  // external after deps
    };

    struct TraceCont
    {
        int rec;
        bool absorb;
    };

    // What a given arriving record triggers at its next router.
    struct ArrivalEntry
    {
        // [A3] XY TURN MODE: the continuation (if any) eligible for an
        // in-network rewrite -- straight OR a single ROW->COL turn (the
        // compiler's dateline check guarantees chains never turn
        // COL->ROW and never U-turn, so the row->col one-way dependency
        // keeps the channel graph acyclic with vcs_per_vnet == 1, no VC
        // classes).  Other continuations (COL->ROW / U-turn, shouldn't
        // exist in an XY plan) split the packet (EJECT + re-inject leg);
        // -1 = none eligible.
        int straight_cont = -1;
        // in-router replication is only ever same-axis (all continuations on
        // one axis): a fan-out that spans both dimensions would make one
        // packet wait on row AND col resources at the same time, which the
        // dimension-order (row->col) deadlock argument does not cover -- the
        // s4 windows deadlock that way.  Mixed-axis forks keep the
        // tester-leg fallback, even with the engine on.
        bool replicate = false;
        std::vector<TraceCont> conts;  // empty = terminal (normal eject)
        bool tap = false;              // arriving router is a msg dst
        int hold_id = -1;              // release group (single or merge)
        // merge groups realized by an in-network reduction tree: the
        // member's contributor slot inside the operation
        int red_slot = -1;
    };

    // Release group = one continuation whose stream was ejected at this
    // router and will be re-injected when every member burst has fully
    // arrived AND the continuation's external after deps are cleared.
    struct HoldGroup
    {
        int cont = -1;
        int group_size = 0;          // ups + absorbed members
        int arrivals_remaining = 0;  // member bursts not yet fully arrived
        bool afters_ok = false;
        bool fired = false;          // re-injection leg scheduled
        // The group is realized by the merge router's in-network reduction
        // tree (contributors consumed there, the combined payload emitted
        // as the continuation stream) instead of EJECT + tester re-inject.
        bool engine = false;
    };

    void maybeFire(int cont);
    int outportForHop(int router_id, int next_router) const;

    // On-wire flit count of a trace burst: ceil(bytes / m_flit_bytes),
    // plus one header flit when the network runs in data_header_flit
    // mode (every trace message is data-class).  Must stay in sync with
    // NetworkInterface::flitisizeMessage.
    int flitsForBytes(int bytes) const;
    // [A3] XY turn mode: in-network rewrite eligibility.  (dr,dc) =
    // arrival hop delta, (cr,cc2) = continuation hop delta.  Delta
    // convention (dir_of / fabric row,col): dc != 0 = ROW segment
    // (E/W), dr != 0 = COL segment (N/S).  Allowed: straight (same
    // delta) and a single ROW->COL turn ((dr==0, dc!=0) -> (cr!=0,
    // cc2==0)).  Forbidden: COL->ROW, same-axis reversal (U-turn),
    // diagonal hops.
    static bool turn_allowed(int dr, int dc, int cr, int cc2)
    {
        if (dr == 0 && dc == 0) return false;
        if (cr == 0 && cc2 == 0) return false;
        if (dr != 0 && dc != 0) return false;   // diagonal arrival
        if (cr != 0 && cc2 != 0) return false;  // diagonal continuation
        if (dr == cr && dc == cc2) return true;            // straight
        // row->col turn: arrival on the ROW axis (dc!=0, dr==0),
        // continuation on the COL axis (cr!=0, cc2==0)
        if (dr == 0 && dc != 0 && cr != 0 && cc2 == 0) return true;
        return false;   // col->row / U-turn: never rewrite in-network
    }

    bool m_enabled = false;
    int m_fabric_cols = 8;
    int m_num_routers = 0;
    int m_n_rows = 0;
    int m_flit_bytes = 128;      // plan META flit_bytes (drain-flit accounting)
    long m_rep_base = 0;         // global tid base of the current repetition
    int m_forks = 0;             // fan-out points in the loaded plan

    std::vector<TraceRec> m_recs;
    std::vector<ArrivalEntry> m_arrival;   // indexed by arriving record
    std::vector<HoldGroup> m_groups;       // indexed by continuation record
    std::vector<int> m_rec_group;          // rec -> release group (-1 none)
    std::vector<NetDest> m_local_dest;     // per-router local dir destination

    TraceScheduler *m_scheduler = nullptr;
    bool m_rep_in_router = false;   // the router engine realizes fan-out
    bool m_fanout_reinject = false; // tester re-inject realizes fan-out
    bool m_tap_real = false;
    bool m_red_in_router = false;   // the router engine realizes merges
    bool m_ack_all_kinds = false;   // 'all' write-ack domain (spec 12.4)
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_TRACEREPLAY_HH__
