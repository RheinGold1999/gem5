/*
 * In-router reduction engine (single reduction tree per router).
 *
 * Contributors are flits that arrive on the ports named as children of a
 * configured tree and that carry ReductionPacketMeta / ReductionFlitMeta
 * (stamped by the producer: the trace-replay hook today).  A contribution is
 * stored into the operand buffer at (reduction_id, epoch, payload flit index,
 * source slot) and the flit is dropped immediately (its input-VC slot is
 * released right away -- it must NOT wait for the other contributors, the
 * operator, or the result).  The operator runs once every configured source
 * slot delivered that index; results are emitted toward the tree's parent port
 * (the Local port at the root), each one allocating its own output VC only
 * when it is ready to send, through the unified output-port arbiter.
 *
 * The key is (tree_id, reduction_id, epoch): the epoch makes a stale
 * contributor of an earlier operation of the same id fail instead of mixing
 * with the new one.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONUNIT_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONUNIT_HH__

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "base/statistics.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/InternalOutputRequest.hh"
#include "mem/ruby/network/garnet/router_in_network/ReductionTable.hh"
#include "mem/ruby/slicc_interface/Message.hh"

namespace gem5
{
namespace ruby
{
namespace garnet
{

class Router;
class flit;

struct ReductionParams
{
    bool enabled = false;
    int max_contexts = 8;
    int operand_buffer_bytes = 4096;
    int max_packet_flits = 32;
    int max_contributors = 8;
    bool enable_local_contributor = false;
    // parsed from reduction_tree_config; only entries whose router is this
    // router are kept, the rest are used to validate the tree shape.
    std::vector<ReductionTreeEntry> trees;
};

enum class RedContributeResult
{
    Stored,        // payload accepted, input VC may release the flit
    Backpressure,  // operand reservation failed: keep the flit upstream
    Dropped,       // malformed / stale / duplicate: counted, flit dropped
};

class ReductionUnit : public InternalTrafficSource
{
  public:
    ReductionUnit(Router* router, const ReductionParams& params);

    void init();

    bool enabled() const { return m_params.enabled; }
    InNetKind kind() const override { return InNetKind::Reduction; }
    bool empty() const override;

    void collectRequests(int outport,
                         std::vector<InternalOutputRequest>& out,
                         int max = 1) override;
    flit* commit(const InternalOutputRequest& req) override;

    /**
     * Offer one reduction flit that arrived on `inport`.
     * `consumed` is set when the caller must drop the flit (Stored/Dropped).
     */
    RedContributeResult contribute(int inport, flit* f, bool& consumed);

    bool handlesInport(int inport) const;
    bool hasTree(uint32_t tree_id) const;

    /**
     * Open the emit gate of a gated operation.  The trace-replay producer
     * calls this when the merge continuation's external after deps clear.
     * It may arrive BEFORE the operation's first contributor: the release is
     * remembered and applied when the context is created.
     */
    void releaseResult(uint32_t tree_id, uint64_t reduction_id,
                       uint32_t epoch);

    /**
     * Output port the combined payload must leave through for `ctx`: the
     * route named by the producer (trace replay: one hop toward the merge
     * continuation) when it set one, else the static tree's parent port.
     * -1 = no such context / not a result-producing one.
     */
    int resultOutport(int ctx) const;

    void sampleStats();
    void regStats(const std::string& prefix);
    void collateStats();
    void resetStats();

  private:
    struct LocalTree
    {
        const ReductionTreeEntry* entry = nullptr;
        int parent_outport = -1;      // resolved from entry->parent_port
        std::vector<int> child_inports;
        int local_inport = -1;
        int local_slot = -1;          // source slot of the local contributor
        int n_contrib = 0;
        bool root = false;
        uint32_t rr_ctx = 0;
    };

    Router* m_router;
    ReductionParams m_params;
    ReductionTable m_table;

    std::vector<LocalTree> m_trees;
    std::map<uint32_t, int> m_tree_idx;   // tree_id -> m_trees index

    // per context data that does not belong in the pure table
    std::vector<int> m_ctx_vnet;
    std::vector<RouteInfo> m_ctx_route;
    std::vector<MsgPtr> m_ctx_msg;
    std::vector<int> m_ctx_msgsize;
    std::vector<int> m_ctx_outvc;   // parent out-VC of the context, -1 = not yet
    // Emit gate and downstream route named by the producer (trace replay).
    // A gated context is fully collected but must not emit until released.
    std::vector<bool> m_ctx_gate_ok;
    std::vector<RouteInfo> m_ctx_result_route;
    std::set<uint64_t> m_pending_release;  // releases for not-yet-started ops

    uint64_t m_ctx_occupancy_sum = 0;
    uint64_t m_cycles = 0;
    uint64_t m_operations = 0;
    uint64_t m_completed = 0;
    uint64_t m_output_flits = 0;

    int portByName(const std::string& name, bool input) const;
    int treeForInport(int inport, int& source_slot) const;
    int treeIndexById(uint32_t tree_id) const;

    struct RStats
    {
        statistics::Scalar reduction_operations_received;
        statistics::Scalar reduction_operations_completed;
        statistics::Scalar reduction_context_occupancy_avg;
        statistics::Scalar reduction_context_stall_cycles;
        statistics::Scalar reduction_operand_buffer_occupancy;
        statistics::Scalar reduction_operand_buffer_reserved;
        statistics::Scalar reduction_contributor_wait_cycles;
        statistics::Scalar reduction_compute_count;
        statistics::Scalar reduction_output_flits;
        statistics::Scalar reduction_output_vc_wait_cycles;
        statistics::Scalar reduction_output_credit_stall_cycles;
        statistics::Scalar reduction_operation_errors;
        statistics::Scalar reduction_duplicate_contributor_errors;
        void regStats(const std::string& prefix);
    };
    RStats m_stats;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONUNIT_HH__
