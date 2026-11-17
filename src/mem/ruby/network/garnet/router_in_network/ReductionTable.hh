/*
 * In-network reduction operand buffer / context bookkeeping.
 *
 * Pure C++ (no gem5 dependency): contributor matching by payload-flit index,
 * duplicate-contributor detection, epoch isolation, operator invocation and
 * the READY_TO_EMIT / emit cursor live here so they can be unit-tested on the
 * host (tests/router_in_network/test_reduction_table.cc).
 *
 * Invariants:
 *   - the context key is (tree_id, reduction_id, epoch): a different epoch
 *     never mixes into an existing operation,
 *   - each payload-flit index is computed only once, and only when every
 *     configured contributor slot has delivered (received_mask == expected),
 *   - the combine order is the ascending source-slot order (not arrival
 *     order), so a result is reproducible,
 *   - a whole operation reserves
 *       payload_flits * payload_bytes * n_contributors (+ result bytes)
 *     up front; if that does not fit, the FIRST flit is refused so the input
 *     VC keeps back-pressuring instead of partially accepting an operation,
 *   - a contributor flit is acknowledged as soon as it is stored here, i.e.
 *     the input VC never waits for the other contributors or the operator.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONTABLE_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONTABLE_HH__

#include <cassert>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mem/ruby/network/garnet/router_in_network/ReductionOp.hh"

namespace gem5
{
namespace ruby
{
namespace garnet
{

enum class RedCtxState : uint8_t
{
    Collecting = 0,
    ReadyToEmit = 1,   // every payload index combined
    Emitting = 2,
    Complete = 3,
    Error = 4,
};

class ReductionTable
{
  public:
    struct Slot
    {
        uint32_t flit_index = 0;
        uint32_t received_mask = 0;
        uint32_t valid_bytes = 0;
        bool ready = false;
        // n_contrib * payload_bytes, contributor slots in ascending order
        std::vector<uint8_t> operands;
        std::vector<uint8_t> result;
    };

    struct Context
    {
        bool valid = false;
        uint32_t tree_id = 0;
        uint64_t reduction_id = 0;
        uint32_t epoch = 0;
        ReductionOp op = ReductionOp::Sum;
        ReductionType dtype = ReductionType::UInt64;
        uint32_t payload_flits = 0;
        uint32_t element_count = 0;
        uint32_t payload_bytes = 0;
        uint32_t n_contrib = 0;
        uint32_t expected_mask = 0;
        RedCtxState state = RedCtxState::Collecting;
        uint32_t reserved_bytes = 0;
        uint32_t computed = 0;
        uint32_t next_emit = 0;
        std::vector<Slot> slots;   // index = payload flit index
    };

    struct Stats
    {
        uint64_t operations = 0;
        uint64_t completed = 0;
        uint64_t duplicate_contributors = 0;
        uint64_t epoch_mismatch = 0;
        uint64_t index_out_of_range = 0;
        uint64_t reservation_failures = 0;
        uint64_t computes = 0;
        uint64_t contributor_wait_cycles = 0;
    };

    ReductionTable(int max_contexts, int capacity_bytes,
                   int max_payload_flits, int max_contributors)
        : m_max_contexts(max_contexts), m_capacity_bytes(capacity_bytes),
          m_max_payload_flits(max_payload_flits),
          m_max_contributors(max_contributors)
    {
        assert(max_contexts > 0);
        assert(capacity_bytes > 0);
        m_contexts.resize(max_contexts);
    }

    // ---- view ----------------------------------------------------------
    int usedBytes() const { return m_used_bytes; }
    int reservedBytes() const { return m_reserved_bytes; }
    int capacityBytes() const { return m_capacity_bytes; }
    int activeContexts() const { return m_active; }
    const Stats &stats() const { return m_stats; }
    const Context &context(int idx) const { return m_contexts[idx]; }
    Context &context(int idx) { return m_contexts[idx]; }

    int
    find(uint32_t tree_id, uint64_t reduction_id, uint32_t epoch) const
    {
        for (int i = 0; i < (int)m_contexts.size(); i++) {
            const Context &c = m_contexts[i];
            if (c.valid && c.tree_id == tree_id &&
                    c.reduction_id == reduction_id) {
                // Same operation id with a different epoch is a protocol
                // error, never a mix-in: report it as a mismatch.
                return (c.epoch == epoch) ? i : -2;
            }
        }
        return -1;
    }

    // Begin (or join) one reduction operation.  Returns the context index, or
    // -1 when there is no context slot / no room to reserve the whole
    // operation (-2 = epoch mismatch of an existing operation id).
    int
    begin(uint32_t tree_id, uint64_t reduction_id, uint32_t epoch,
          ReductionOp op, ReductionType dtype, uint32_t payload_flits,
          uint32_t element_count, uint32_t n_contrib, int payload_bytes)
    {
        if (payload_flits == 0 || (int)payload_flits > m_max_payload_flits ||
                n_contrib == 0 || (int)n_contrib > m_max_contributors ||
                payload_bytes <= 0 ||
                (int)element_count * reductionTypeSize(dtype) >
                    payload_bytes ||
                !reduction::opSupportsType(op, dtype)) {
            return -1;
        }
        const int found = find(tree_id, reduction_id, epoch);
        if (found == -2) {
            m_stats.epoch_mismatch++;
            return -2;
        }
        if (found >= 0) {
            return found;
        }
        const long long need =
            (long long)payload_flits * payload_bytes * n_contrib +
            (long long)payload_flits * payload_bytes;
        int slot = -1;
        for (int i = 0; i < (int)m_contexts.size(); i++) {
            if (!m_contexts[i].valid) {
                slot = i;
                break;
            }
        }
        if (slot < 0 ||
                m_used_bytes + m_reserved_bytes + need > m_capacity_bytes) {
            m_stats.reservation_failures++;
            return -1;
        }
        Context &c = m_contexts[slot];
        c = Context();
        c.valid = true;
        c.tree_id = tree_id;
        c.reduction_id = reduction_id;
        c.epoch = epoch;
        c.op = op;
        c.dtype = dtype;
        c.payload_flits = payload_flits;
        c.element_count = element_count;
        c.payload_bytes = payload_bytes;
        c.n_contrib = n_contrib;
        c.expected_mask = (n_contrib >= 32) ? 0xffffffffu
                                            : ((1u << n_contrib) - 1u);
        c.state = RedCtxState::Collecting;
        c.reserved_bytes = (uint32_t)need;
        c.slots.resize(payload_flits);
        m_reserved_bytes += c.reserved_bytes;
        m_active++;
        m_stats.operations++;
        return slot;
    }

    // Deliver one contributor's payload flit.  Returns 0 on success, 1 when
    // the context could not be created (-1 return of begin), 2 for a
    // duplicate contributor, 3 for an out-of-range index, 4 for an internal
    // error (unknown contributor slot / bad context).
    int
    contribute(int ctx, uint32_t flit_index, int source_slot,
               const uint8_t *payload, int valid_bytes)
    {
        if (ctx < 0 || ctx >= (int)m_contexts.size() ||
                !m_contexts[ctx].valid) {
            return 4;
        }
        Context &c = m_contexts[ctx];
        if (c.state != RedCtxState::Collecting &&
                c.state != RedCtxState::ReadyToEmit &&
                c.state != RedCtxState::Emitting) {
            return 4;
        }
        if (flit_index >= c.payload_flits) {
            m_stats.index_out_of_range++;
            return 3;
        }
        if (source_slot < 0 || (uint32_t)source_slot >= c.n_contrib) {
            return 4;
        }
        Slot &s = c.slots[flit_index];
        if (s.operands.empty()) {
            // Payload bytes are accounted per slot once the first
            // contributor of that index arrives; the reservation already
            // covers the whole operation, so this never overflows.
            s.flit_index = flit_index;
            s.operands.assign((size_t)c.n_contrib * c.payload_bytes, 0);
            s.result.assign(c.payload_bytes, 0);
        }
        const uint32_t bit = 1u << source_slot;
        if (s.received_mask & bit) {
            m_stats.duplicate_contributors++;
            return 2;
        }
        const uint32_t bytes = (valid_bytes < 0) ? c.payload_bytes
                              : (uint32_t)valid_bytes;
        const uint32_t n = (bytes > c.payload_bytes) ? c.payload_bytes
                                                     : bytes;
        std::memcpy(&s.operands[(size_t)source_slot * c.payload_bytes],
                    payload, n);
        if (n < c.payload_bytes) {
            std::memset(&s.operands[(size_t)source_slot * c.payload_bytes] + n,
                        0, c.payload_bytes - n);
        }
        s.received_mask |= bit;
        if (s.valid_bytes == 0 || n < s.valid_bytes) {
            s.valid_bytes = n;
        }
        if (s.received_mask == c.expected_mask) {
            // combine in ascending source-slot order (reproducible)
            reduction::combineBuffers(c.op, c.dtype, s.result.data(),
                                      s.operands.data(), (int)c.n_contrib,
                                      (int)c.payload_bytes);
            s.ready = true;
            m_stats.computes++;
            // the operand space of this slot becomes result space
            m_used_bytes += (int)c.payload_bytes;
            m_reserved_bytes -= (int)c.payload_bytes;
            assert(c.reserved_bytes >= c.payload_bytes);
            c.reserved_bytes -= c.payload_bytes;
            c.computed++;
            bool all = true;
            for (const Slot &sl : c.slots) {
                if (!sl.ready) {
                    all = false;
                    break;
                }
            }
            if (all) {
                c.state = RedCtxState::ReadyToEmit;
            }
        }
        return 0;
    }

    // Emit the next result flit.  Returns the payload bytes (>= 0) and sets
    // `payload`/`valid_bytes`; returns -1 when the operation has no more
    // results (caller then releases the context).  Only a READY_TO_EMIT
    // context emits.
    int
    takeResult(int ctx, const uint8_t **payload, int &valid_bytes)
    {
        if (ctx < 0 || !m_contexts[ctx].valid) {
            return -1;
        }
        Context &c = m_contexts[ctx];
        if (c.state == RedCtxState::ReadyToEmit ||
                c.state == RedCtxState::Emitting) {
            if (c.next_emit < c.payload_flits) {
                c.state = RedCtxState::Emitting;
                Slot &s = c.slots[c.next_emit];
                assert(s.ready);
                *payload = s.result.data();
                valid_bytes = (int)s.valid_bytes;
                c.next_emit++;
                if (c.next_emit == c.payload_flits) {
                    c.state = RedCtxState::Complete;
                    m_stats.completed++;
                }
                return (int)c.payload_bytes;
            }
        }
        return -1;
    }

    bool allEmitted(int ctx) const
    {
        return m_contexts[ctx].state == RedCtxState::Complete;
    }

    void
    release(int ctx)
    {
        if (ctx < 0 || !m_contexts[ctx].valid) {
            return;
        }
        Context &c = m_contexts[ctx];
        // Whatever is still reserved (slots that never completed) is dropped
        // here; every computed result space is already charged to
        // m_used_bytes and is freed with the context (the caller copies the
        // emitted payload into its flit before releasing).
        assert(m_reserved_bytes >= c.reserved_bytes);
        m_reserved_bytes -= c.reserved_bytes;
        c.reserved_bytes = 0;
        m_used_bytes -= (int)(c.computed * c.payload_bytes);
        assert(m_used_bytes >= 0);
        c.valid = false;
        c.computed = 0;
        c.slots.clear();
        m_active--;
    }

  private:
    int m_max_contexts;
    int m_capacity_bytes;
    int m_max_payload_flits;
    int m_max_contributors;
    int m_used_bytes = 0;
    int m_reserved_bytes = 0;
    int m_active = 0;
    std::vector<Context> m_contexts;
    Stats m_stats;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONTABLE_HH__
