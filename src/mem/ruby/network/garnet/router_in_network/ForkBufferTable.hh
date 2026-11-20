/*
 * Shared fork buffer bookkeeping for the in-network multicast unit.
 *
 * Pure C++ (no gem5 dependency): capacity / reservation / refcount state and
 * the full-packet admission rule live here so they can be unit-tested on the
 * host (tests/router_in_network/test_fork_buffer.cc).  The gem5 side
 * (MulticastUnit) owns the parallel array of flit pointers and the per-branch
 * output-VC state; the branch read pointers live in the unit as well because
 * they only advance when a flit is really committed to the switch.
 *
 * Invariants enforced here (assert only, plus explicit failure codes):
 *   - used + reserved <= capacity,
 *   - an entry is freed only when its ref_count reaches 0,
 *   - ref_count never drops below 0 and never exceeds the branch count of its
 *     packet,
 *   - a packet is admitted atomically: capacity, packet slots, branch slots,
 *     flow quota and the max-packet-length limit are all checked first, so a
 *     failure leaves no partial reservation behind (the head then stays in
 *     the input VC and upstream credit is NOT returned).
 *
 * NOTE (per-branch-private-FIFO mode): the table is also usable as a pure
 * reservation accountant.  `admitUnits()` reserves `units` capacity units for
 * a packet of `packet_flits` real flits; MulticastUnit then keeps its own
 * per-branch FIFO slot lists instead of calling store()/dropRef().  In that
 * mode m_used stays 0 and the whole reservation is returned by
 * releasePacket().
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_FORKBUFFERTABLE_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_FORKBUFFERTABLE_HH__

#include <cassert>
#include <cstdint>
#include <vector>

namespace gem5
{
namespace ruby
{
namespace garnet
{

enum class McAdmitResult : uint8_t
{
    Admitted = 0,
    BadPacketLength,   // 0 or > multicast_max_packet_flits
    NoBranch,          // fan-out must have >= 1 branch
    NoEntries,         // buffer capacity (or flow quota) exhausted
    NoPacketSlot,      // multicast_max_packets
    NoBranchSlot,      // multicast_max_branches
    NoFlowSlot,        // multicast_max_flows
    FlowQuota,         // per-flow buffer quota
    TooManyOutstanding,// multicast_max_outstanding_flits
};

class ForkBufferTable
{
  public:
    struct Entry
    {
        bool valid = false;
        int packet = -1;
        uint32_t flit_index = 0;
        int ref_count = 0;
    };

    struct PacketCtx
    {
        bool valid = false;
        uint32_t flow = 0;
        uint32_t length = 0;
        uint32_t reserved = 0;   // entries reserved but not stored yet
        uint32_t arrived = 0;    // flits stored so far
        int branches = 0;
        int inport = -1;
        int vc = -1;
        std::vector<int> entries;   // index = flit index, -1 until stored
    };

    struct FlowCtx
    {
        bool valid = false;
        uint32_t id = 0;
        uint32_t used = 0;
        uint32_t quota = 0;
        uint32_t packets = 0;
    };

    ForkBufferTable(int capacity, int max_packet_flits, int max_flows,
                    int max_packets, int max_branches, int flow_quota,
                    int max_outstanding_flits)
        : m_capacity(capacity), m_max_packet_flits(max_packet_flits),
          m_max_flows(max_flows), m_max_packets(max_packets),
          m_max_branches(max_branches), m_flow_quota(flow_quota),
          m_max_outstanding(max_outstanding_flits)
    {
        assert(capacity > 0);
        assert(max_packet_flits > 0);
        m_entries.resize(capacity);
        m_packets.resize(max_packets);
        m_flows.resize(max_flows);
    }

    // ---- capacity view -------------------------------------------------
    int capacity() const { return m_capacity; }
    int used() const { return m_used; }
    int reserved() const { return m_reserved; }
    int activePackets() const { return m_active_packets; }
    int activeBranches() const { return m_active_branches; }
    int activeFlows() const { return m_active_flows; }

    // ---- admission -----------------------------------------------------
    // All fields are checked before anything is mutated, so a failed
    // admission leaves the table untouched (no partial packet).
    McAdmitResult
    admit(uint32_t flow, uint32_t flits, int branches, int inport, int vc,
          int &packet)
    {
        return admitUnits(flow, flits, flits, branches, inport, vc, packet);
    }

    // `units` = capacity units reserved by this packet, `packet_flits` = the
    // packet's real flit count (only checked against max_packet_flits; its
    // per-flit entries are NOT indexed by this call).  The two differ in the
    // per-branch-private-FIFO mode: the packet streams L flits but reserves
    // branches*min(L, S) slots (every live branch FIFO gets its own copy of
    // every flit it will send).
    McAdmitResult
    admitUnits(uint32_t flow, uint32_t units, uint32_t packet_flits,
               int branches, int inport, int vc, int &packet)
    {
        packet = -1;
        if (packet_flits == 0 || (int)packet_flits > m_max_packet_flits) {
            return McAdmitResult::BadPacketLength;
        }
        if (branches <= 0) {
            return McAdmitResult::NoBranch;
        }
        if (m_max_outstanding > 0 &&
                (long long)units * branches > m_max_outstanding) {
            return McAdmitResult::TooManyOutstanding;
        }
        int fslot = -1;
        for (int i = 0; i < (int)m_flows.size(); i++) {
            if (m_flows[i].valid && m_flows[i].id == flow) {
                fslot = i;
                break;
            }
        }
        if (fslot < 0) {
            for (int i = 0; i < (int)m_flows.size(); i++) {
                if (!m_flows[i].valid) {
                    fslot = i;
                    break;
                }
            }
            if (fslot < 0) {
                return McAdmitResult::NoFlowSlot;
            }
            // A new flow gets its own quota; a finite default is enforced.
            if (m_flow_quota > 0 && (int)units > m_flow_quota) {
                return McAdmitResult::FlowQuota;
            }
        } else {
            const uint32_t quota = m_flows[fslot].quota;
            if (quota > 0 && m_flows[fslot].used + units > quota) {
                return McAdmitResult::FlowQuota;
            }
        }
        if (m_used + m_reserved + (int)units > m_capacity) {
            return McAdmitResult::NoEntries;
        }
        if (m_active_packets >= (int)m_packets.size()) {
            return McAdmitResult::NoPacketSlot;
        }
        if (m_active_branches + branches > m_max_branches) {
            return McAdmitResult::NoBranchSlot;
        }

        // ---- commit (cannot fail) ----
        if (!m_flows[fslot].valid) {
            m_flows[fslot].valid = true;
            m_flows[fslot].id = flow;
            m_flows[fslot].quota = (m_flow_quota > 0) ? m_flow_quota
                                                      : m_capacity;
            m_flows[fslot].used = 0;
            m_flows[fslot].packets = 0;
            m_active_flows++;
        }
        m_flows[fslot].used += units;
        m_flows[fslot].packets++;

        for (int i = 0; i < (int)m_packets.size(); i++) {
            if (!m_packets[i].valid) {
                packet = i;
                break;
            }
        }
        assert(packet >= 0);
        PacketCtx &p = m_packets[packet];
        p = PacketCtx();
        p.valid = true;
        p.flow = flow;
        p.length = units;
        p.reserved = units;
        p.branches = branches;
        p.inport = inport;
        p.vc = vc;
        p.entries.assign(units, -1);
        m_reserved += units;
        m_active_packets++;
        m_active_branches += branches;
        return McAdmitResult::Admitted;
    }

    const PacketCtx &packet(int idx) const { return m_packets[idx]; }
    PacketCtx &packet(int idx) { return m_packets[idx]; }
    const Entry &entry(int idx) const { return m_entries[idx]; }
    Entry &entry(int idx) { return m_entries[idx]; }

    // Store one flit of an admitted packet.  Returns the entry index, or -1
    // when the packet is already full (a caller bug: asserted).
    int
    store(int packet, uint32_t flit_index, int refs)
    {
        assert(packet >= 0 && packet < (int)m_packets.size());
        PacketCtx &p = m_packets[packet];
        assert(p.valid);
        assert(flit_index < p.length);
        assert(p.entries[flit_index] < 0);
        assert(p.reserved > 0);
        int slot = -1;
        for (int i = 0; i < (int)m_entries.size(); i++) {
            if (!m_entries[i].valid) {
                slot = i;
                break;
            }
        }
        assert(slot >= 0);
        for (uint32_t i = 0; i < p.length; i++) {
            assert((int)i == (int)flit_index || p.entries[i] != slot);
        }
        Entry &e = m_entries[slot];
        e.valid = true;
        e.packet = packet;
        e.flit_index = flit_index;
        e.ref_count = refs;
        p.entries[flit_index] = slot;
        p.reserved--;
        p.arrived++;
        m_reserved--;
        m_used++;
        assert(m_used + m_reserved <= m_capacity);
        return slot;
    }

    // A branch really sent the entry: drop one reference.  Returns true when
    // the entry was freed by this call.
    bool
    dropRef(int slot)
    {
        assert(slot >= 0 && slot < (int)m_entries.size());
        Entry &e = m_entries[slot];
        assert(e.valid);
        assert(e.ref_count > 0);
        e.ref_count--;
        if (e.ref_count == 0) {
            // The slot is about to be recycled: drop the packet's flit ->
            // slot mapping too, otherwise a later dropRef() of the same flit
            // (or of a branch still holding it) would hit the recycled entry
            // and steal/corrupt another flit's reference count.
            const int pkt = e.packet;
            const int flit = e.flit_index;
            e.valid = false;
            e.packet = -1;
            e.flit_index = 0;
            e.ref_count = 0;
            m_packets[pkt].entries[flit] = -1;
            m_used--;
            return true;
        }
        return false;
    }

    // All branches of a packet are done (or the packet is being abandoned):
    // release its flow quota and the packet/branch descriptors.  Stored
    // entries must already be free (i.e. every branch sent every stored
    // flit); slots that were reserved but never stored are returned to the
    // reservation pool here so an aborted packet cannot leak capacity.
    void
    releasePacket(int packet)
    {
        assert(packet >= 0 && packet < (int)m_packets.size());
        PacketCtx &p = m_packets[packet];
        assert(p.valid);
        for (int idx : p.entries) {
            assert(idx < 0 || !m_entries[idx].valid);
        }
        m_reserved -= p.reserved;
        p.reserved = 0;
        assert(m_reserved >= 0);
        for (int i = 0; i < (int)m_flows.size(); i++) {
            if (m_flows[i].valid && m_flows[i].id == p.flow) {
                assert(m_flows[i].used >= p.length);
                m_flows[i].used -= p.length;
                assert(m_flows[i].packets > 0);
                m_flows[i].packets--;
                if (m_flows[i].packets == 0) {
                    m_flows[i].valid = false;
                    m_active_flows--;
                }
                break;
            }
        }
        m_active_packets--;
        m_active_branches -= p.branches;
        p.valid = false;
        p.entries.clear();
    }

    // Highest flit index that is available to the branches right now.
    uint32_t arrived(int packet) const
    {
        return m_packets[packet].arrived;
    }

  private:
    int m_capacity;
    int m_max_packet_flits;
    int m_max_flows;
    int m_max_packets;
    int m_max_branches;
    int m_flow_quota;
    int m_max_outstanding;
    int m_used = 0;
    int m_reserved = 0;
    int m_active_packets = 0;
    int m_active_branches = 0;
    int m_active_flows = 0;
    std::vector<Entry> m_entries;
    std::vector<PacketCtx> m_packets;
    std::vector<FlowCtx> m_flows;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_FORKBUFFERTABLE_HH__
