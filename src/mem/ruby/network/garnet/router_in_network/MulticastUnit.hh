/*
 * In-router multicast engine: shared fork buffer + one independent branch
 * state per fan-out leg.
 *
 * Life of a fan-out packet at this router:
 *   1. the HEAD arrives on an input link; InputUnit peeks it, derives the
 *      MulticastRoute from the trace plan and asks this unit to admit it.
 *      Admission reserves the WHOLE packet (flits x branches entries) plus
 *      the packet / branch / flow descriptors atomically; on failure nothing
 *      is consumed and the head stays in the input link (its VC credit is not
 *      returned), so the packet is never partially admitted.
 *   2. every flit that arrives afterwards is stored once into the fork buffer
 *      (ref_count = number of branches still owing that flit) and its input-VC
 *      slot is released immediately.
 *   3. each branch advances its own read pointer, allocates its own output VC
 *      when it is ready to send its head, and sends through the unified output
 *      port arbiter of SwitchAllocator.  A grant that does not turn into a
 *      send commits nothing.
 *   4. sending a flit decrements the entry's ref_count; the entry is freed at
 *      ref_count == 0.  When every branch has sent its TAIL the packet context
 *      and its reservation are released.
 *
 * Nothing here allocates or frees output VCs or credits behind the
 * OutputUnit's back: `commit()` goes through OutputUnit::select_free_vc /
 * decrement_credit and the returning downstream credit frees the VC, exactly
 * like the normal crossbar path.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_MULTICASTUNIT_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_MULTICASTUNIT_HH__

#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/statistics.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/ForkBufferTable.hh"
#include "mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/InternalOutputRequest.hh"
#include "mem/ruby/network/garnet/router_in_network/McastRoute.hh"

namespace gem5
{
namespace ruby
{
namespace garnet
{

class Router;
class flit;

struct MulticastParams
{
    bool enabled = false;
    int buffer_capacity = 64;
    int max_packet_flits = 32;
    int max_flows = 16;
    int max_packets = 32;
    int max_branches = 8;
    int flow_buffer_quota = 0;      // 0 = whole buffer
    int max_outstanding_flits = 0;  // 0 = unlimited
    int buffer_read_ports = 1;      // reserved for v2; v1 = 1 flit/branch/cycle
    std::string admission_policy = "full_packet";
    // A LOCAL branch (trace tap copy) that stays blocked this long on an
    // out-VC / downstream credit is abandoned: its remaining fork-buffer
    // references are dropped without sending.  0 = never abandon.  This is
    // what keeps a stuck tap from pinning buffer entries (and eventually
    // back-pressuring admission) the way the copybuf FIFO's drop policy
    // avoids.
    int tap_abandon_cycles = 0;
    // Fork storage mode.  "shared" (default) = one copy of every flit with a
    // per-branch refcount; a fork entry is only freed when ALL branches have
    // sent it (a join).  "private" = every live branch owns an independent
    // FIFO holding its own flit copy; entries are freed as soon as ONE branch
    // sends them, so no in-network resource has a conjunction release
    // dependency.  Requires --allow-unsafe-vcs1 for vcs_per_vnet == 1.
    std::string fork_mode = "shared";
    // Private mode: flits per branch FIFO (0 = auto = max_packet_flits, i.e.
    // the whole packet always fits).  A smaller value streams the packet
    // through the FIFOs: an arriving flit waits (input VC holds it, no credit)
    // until every live branch FIFO has a free slot.
    int branch_fifo_size = 0;
};

/** Per-branch state.  One read pointer per branch -- never shared. */
struct McBranchState
{
    int pkt = -1;
    int branch_id = 0;
    int outport = -1;       // configured port (-1: resolve via net_dest)
    int resolved_outport = -1;
    int outvc = -1;         // owned output VC (-1: not allocated yet)
    int vnet = 0;
    NetDest net_dest;
    int dest_router = -1;
    int trace_id = -1;
    bool local = false;        // LOCAL leg (trace tap copy): abandonable
    uint64_t wait_cycles = 0;  // blocked-on-VC/credit cycles since last send
    bool abandoned = false;
    uint32_t read_index = 0;   // next flit index this branch sends
    bool head_sent = false;
    bool tail_sent = false;
    // Private-FIFO mode: this branch's own slot list (FIFO order), slots into
    // MulticastUnit::m_slot_data.  Empty in shared mode.
    std::deque<int> fifo;
};

struct McPacketState
{
    bool valid = false;
    uint32_t flow = 0;
    uint32_t length = 0;
    uint32_t arrived = 0;     // flits stored in the fork buffer
    uint32_t sent_flits = 0;  // branches x flits already transmitted
    int inport = -1;
    int vc = -1;
    std::vector<McBranchState> branches;
    std::vector<int> slot_of_flit;  // flit index -> fork buffer slot
    // flit index -> earliest cycle the fork-buffer read may serve it.  The
    // stock path parks a flit in its input VC for pipe_stages-1 cycles before
    // it may enter SA; the fork-buffer read honours the same latency so the
    // engine does not become a shortcut around the router pipeline.
    std::vector<uint64_t> flit_ready_cycle;
};

class MulticastUnit : public InternalTrafficSource
{
  public:
    MulticastUnit(Router* router, const MulticastParams& params);

    // Called from Router::init(), once every port exists.
    void init();

    bool enabled() const { return m_params.enabled; }
    const MulticastParams& params() const { return m_params; }

    InNetKind kind() const override { return InNetKind::Multicast; }
    bool empty() const override;

    // InternalTrafficSource (unified output-port arbitration)
    void collectRequests(int outport,
                         std::vector<InternalOutputRequest>& out,
                         int max = 1) override;
    flit* commit(const InternalOutputRequest& req) override;

    // Admission: reserve the whole packet or nothing at all.
    McAdmitResult admit(uint32_t flow, uint32_t packet_flits, int branches,
                        int inport, int vc, int& pkt);
    // The admitted packet's per-branch routing (built by the caller).
    bool setRoute(int pkt, const MulticastRoute& route);

    // Private-FIFO mode: may one more flit of `pkt` be taken?  True when every
    // live branch FIFO has a free slot.  In shared mode always true (the whole
    // packet was reserved at admission).  InputUnit holds the flit in the
    // input VC (no credit returned) while this is false.
    bool canStoreFlit(int pkt) const;

    // Account one cycle in which an arriving flit had to wait because a branch
    // FIFO was full (private mode only).
    void noteFifoStall();

    // Store one flit of `pkt` (in arrival order).  Ownership of `f` moves to
    // the fork buffer.  Returns false if the packet is unknown / already full.
    bool storeFlit(int pkt, flit* f);
    void noteTailStored(int pkt);

    void sampleStats();
    void regStats(const std::string& prefix);
    void collateStats();
    void resetStats();

    uint64_t flitsSent() const { return m_flits_sent; }
    uint64_t packetsCompleted() const { return m_packets_completed; }

  private:
    Router* m_router;
    MulticastParams m_params;
    ForkBufferTable m_table;

    std::vector<McPacketState> m_packets;
    // fork buffer payload storage, parallel to the accounting table's slots
    std::vector<flit*> m_slot_data;

    // per output port round-robin over the flat branch list
    std::vector<uint64_t> m_rr_branch;
    std::vector<std::pair<int, int>> m_branches;   // (packet, branch) flat

    // counters
    uint64_t m_packets_received = 0;
    uint64_t m_packets_admitted = 0;
    uint64_t m_packets_completed = 0;
    uint64_t m_tap_abandoned = 0;
    uint64_t m_tap_flits_dropped = 0;
    uint64_t m_admission_stall_cycles = 0;
    uint64_t m_admission_failures = 0;
    uint64_t m_buffer_stall_cycles = 0;
    uint64_t m_branch_stall_cycles = 0;
    uint64_t m_flits_sent = 0;
    uint64_t m_vc_wait_cycles = 0;
    uint64_t m_credit_stall_cycles = 0;
    uint64_t m_refcount_updates = 0;
    uint64_t m_occupancy_sum = 0;
    uint64_t m_cycles = 0;
    uint64_t m_high_watermark = 0;
    uint64_t m_fifo_full_stall_cycles = 0;

    // Private-FIFO slot pool (size = buffer_capacity).
    std::vector<int> m_free_slots;
    bool privateFifo() const { return m_params.fork_mode == "private"; }
    int allocSlot();
    void freeSlot(int slot);
    int fifoSize() const;
    uint32_t reserveUnits(uint32_t packet_flits, int branches) const;
    bool storeFlitShared(int pkt, flit* f);
    bool storeFlitPrivate(int pkt, flit* f);

    void compactBranches();
    void releasePacket(int pkt);
    int liveBranches(const McPacketState& p) const;
    bool packetDone(const McPacketState& p) const;
    void abandonBranch(int pkt_idx, int br_idx);
    std::vector<std::pair<int, int>> m_abandon_pending;
    int resolveOutport(const McBranchState& br, int vnet);
    bool branchReady(const McBranchState& br, const McPacketState& pkt,
                     uint32_t* flit_index) const;

    // statistics (named with a per-Router prefix in regStats)
    struct MCStats
    {
        statistics::Scalar packets_received;
        statistics::Scalar packets_admitted;
        statistics::Scalar packets_completed;
        statistics::Scalar admission_stall_cycles;
        statistics::Scalar admission_failures;
        statistics::Scalar buffer_stall_cycles;
        statistics::Scalar active_flows;
        statistics::Scalar active_packets;
        statistics::Scalar active_branches;
        statistics::Scalar branch_stall_cycles;
        statistics::Scalar branch_flits_sent;
        statistics::Scalar branch_output_vc_wait_cycles;
        statistics::Scalar branch_credit_stall_cycles;
        statistics::Scalar buffer_refcount_updates;
        statistics::Scalar tap_branch_abandoned;
        statistics::Scalar tap_flits_dropped;
        statistics::Scalar buffer_high_watermark;
        statistics::Scalar buffer_occupancy_avg;
        statistics::Scalar fifo_full_stall_cycles;
        void regStats(const std::string& prefix);
    };
    MCStats m_stats;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_MULTICASTUNIT_HH__
