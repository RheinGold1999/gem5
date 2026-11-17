// Host unit tests for the multicast shared fork buffer bookkeeping
// (src/mem/ruby/network/garnet/router_in_network/ForkBufferTable.hh).
//
// Covers the spec's admission cases M1-M7 at the bookkeeping level:
//   M1/M2  fan-out with 2 and N branches, refcount per entry
//   M4     buffer smaller than the packet => the WHOLE packet is refused
//   M5     capacity exactly equal to the packet
//   M6     per-flow quota
//   M7     concurrent packets / FIFO admission
// plus the reservation/occupancy/refcount invariants (no partial admission,
// free only at refcount 0, never negative).

#include <cstdio>
#include <cstdlib>

#include "mem/ruby/network/garnet/router_in_network/ForkBufferTable.hh"

using namespace gem5::ruby::garnet;

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("  [FAIL] %s:%d: %s\n", __FILE__, __LINE__,        \
                        #cond);                                            \
            g_failures++;                                                  \
        }                                                                  \
    } while (0)

static void
test_admit_two_branches()
{
    std::printf("M1: 1->2 fork, 4-flit packet, 64-entry buffer\n");
    ForkBufferTable t(/*capacity*/ 64, /*max_packet_flits*/ 32,
                      /*max_flows*/ 4, /*max_packets*/ 8,
                      /*max_branches*/ 16, /*flow_quota*/ 0,
                      /*max_outstanding*/ 0);
    int pkt = -1;
    CHECK(t.admit(/*flow*/ 7, /*flits*/ 4, /*branches*/ 2, 0, 0, pkt) ==
          McAdmitResult::Admitted);
    CHECK(pkt == 0);
    CHECK(t.reserved() == 4);
    CHECK(t.used() == 0);
    CHECK(t.activeBranches() == 2);

    int slots[4];
    for (int i = 0; i < 4; i++) {
        slots[i] = t.store(pkt, i, 2);
        CHECK(slots[i] >= 0);
        CHECK(t.entry(slots[i]).ref_count == 2);
    }
    CHECK(t.reserved() == 0);
    CHECK(t.used() == 4);

    // Two branches send every flit: each entry survives the first branch and
    // is freed by the second.
    for (int b = 0; b < 2; b++) {
        for (int i = 0; i < 4; i++) {
            const bool freed = t.dropRef(slots[i]);
            CHECK(freed == (b == 1));
            if (b == 0)
                CHECK(t.entry(slots[i]).valid);
        }
    }
    CHECK(t.used() == 0);
    t.releasePacket(pkt);
    CHECK(t.activePackets() == 0);
    CHECK(t.activeBranches() == 0);
}

static void
test_full_packet_admission()
{
    std::printf("M4/M5: buffer < packet refused; buffer == packet admitted\n");
    {
        ForkBufferTable t(4, 8, 4, 8, 16, 0, 0);
        int pkt = -1;
        // 8-flit packet into a 4-entry buffer: refused, nothing reserved.
        CHECK(t.admit(1, 8, 2, 0, 0, pkt) == McAdmitResult::NoEntries);
        CHECK(pkt == -1);
        CHECK(t.reserved() == 0);
        CHECK(t.used() == 0);
        CHECK(t.activePackets() == 0);
        CHECK(t.activeBranches() == 0);
        CHECK(t.activeFlows() == 0);
    }
    {
        ForkBufferTable t(4, 8, 4, 8, 16, 0, 0);
        int pkt = -1;
        CHECK(t.admit(1, 4, 2, 0, 0, pkt) == McAdmitResult::Admitted);
        CHECK(t.reserved() == 4);
        // a second packet of 1 flit does not fit while all 4 are reserved
        int pkt2 = -1;
        CHECK(t.admit(2, 1, 2, 0, 0, pkt2) == McAdmitResult::NoEntries);
        CHECK(pkt2 == -1);
    }
    {
        // max-packet-length limit is a hard reject, not a silent degrade
        ForkBufferTable t(64, /*max_packet_flits*/ 8, 4, 8, 16, 0, 0);
        int pkt = -1;
        CHECK(t.admit(1, 9, 2, 0, 0, pkt) ==
              McAdmitResult::BadPacketLength);
        CHECK(t.admit(1, 0, 2, 0, 0, pkt) ==
              McAdmitResult::BadPacketLength);
        CHECK(t.admit(1, 4, 0, 0, 0, pkt) == McAdmitResult::NoBranch);
    }
}

static void
test_flow_quota()
{
    std::printf("M6: per-flow quota\n");
    ForkBufferTable t(/*capacity*/ 32, 16, /*max_flows*/ 4, /*max_packets*/ 8,
                      /*max_branches*/ 16, /*flow_quota*/ 6, 0);
    int pktA = -1, pktB = -1, pktC = -1;
    CHECK(t.admit(/*flow*/ 1, 6, 2, 0, 0, pktA) == McAdmitResult::Admitted);
    // flow 1 already uses 6 of its 6-entry quota
    CHECK(t.admit(1, 2, 2, 1, 1, pktB) == McAdmitResult::FlowQuota);
    CHECK(pktB == -1);
    // another flow has its own quota
    CHECK(t.admit(2, 6, 2, 2, 2, pktC) == McAdmitResult::Admitted);
    CHECK(t.activeFlows() == 2);
    t.releasePacket(pktA);
    t.releasePacket(pktC);
    CHECK(t.activeFlows() == 0);
}

static void
test_no_partial_admission()
{
    std::printf("M7: concurrent packets, no partial admission\n");
    {
        // Capacity 8: a 5-flit packet cannot share with a reserved 4-flit one.
        ForkBufferTable t(/*capacity*/ 8, /*max_packet_flits*/ 8,
                          /*max_flows*/ 4, /*max_packets*/ 2,
                          /*max_branches*/ 4, 0, 0);
        int p0 = -1, p1 = -1;
        CHECK(t.admit(1, 4, 2, 0, 0, p0) == McAdmitResult::Admitted);
        CHECK(t.admit(2, 5, 2, 0, 0, p1) == McAdmitResult::NoEntries);
        CHECK(p1 == -1);
        // nothing was reserved by the failed admission
        CHECK(t.reserved() == 4);
        // exactly the remaining 4 entries fit -> second packet slot
        CHECK(t.admit(2, 4, 2, 0, 0, p1) == McAdmitResult::Admitted);
        CHECK(p1 != p0);
        t.releasePacket(p0);
        t.releasePacket(p1);
        CHECK(t.activePackets() == 0);
        CHECK(t.reserved() == 0);
        CHECK(t.used() == 0);
    }
    {
        // Capacity 16: descriptors run out before entries do.
        ForkBufferTable t(16, 8, 4, /*max_packets*/ 3, /*max_branches*/ 4,
                          0, 0);
        int p0 = -1, p1 = -1, p2 = -1;
        CHECK(t.admit(1, 4, 2, 0, 0, p0) == McAdmitResult::Admitted);
        CHECK(t.admit(2, 4, 2, 0, 0, p1) == McAdmitResult::Admitted);
        CHECK(t.activeBranches() == 4);
        // packet slots (2) and branch slots (2*2 == max_branches) exhausted
        CHECK(t.admit(3, 1, 2, 0, 0, p2) == McAdmitResult::NoBranchSlot);
        CHECK(p2 == -1);
        t.releasePacket(p0);
        t.releasePacket(p1);
        CHECK(t.activeBranches() == 0);
        // with the descriptors freed the same packet is admissible again
        CHECK(t.admit(3, 1, 2, 0, 0, p2) == McAdmitResult::Admitted);
    }
}

static void
test_outstanding_limit()
{
    std::printf("M: multicast_max_outstanding_flits\n");
    ForkBufferTable t(64, 32, 4, 8, 32, 0, /*max_outstanding*/ 8);
    int pkt = -1;
    CHECK(t.admit(1, 4, 2, 0, 0, pkt) == McAdmitResult::Admitted);
    // 4 flits * 3 branches = 12 > 8
    CHECK(t.admit(1, 4, 3, 0, 0, pkt) ==
          McAdmitResult::TooManyOutstanding);
}

static void
test_slot_recycling()
{
    std::printf("M: freed entry reused while the packet is still in flight\n");
    ForkBufferTable t(2, 4, 2, 4, 4, 0, 0);
    int p = -1;
    // A two-flit packet reserves both entries; the first entry is freed as
    // soon as every branch has sent flit 0, so the entry is legitimately
    // reused for flit 1 (reservation guarantees space, not residency).
    CHECK(t.admit(1, 2, 2, 0, 0, p) == McAdmitResult::Admitted);
    int s0 = t.store(p, 0, 2);
    CHECK(s0 >= 0);
    CHECK(t.dropRef(s0) == false);
    CHECK(t.dropRef(s0) == true);
    CHECK(!t.entry(s0).valid);
    int s1 = t.store(p, 1, 2);
    CHECK(s1 >= 0);
    // the recycled slot's refcount belongs to flit 1 only
    CHECK(t.entry(s1).ref_count == 2);
    CHECK(t.dropRef(s1) == false);
    CHECK(t.dropRef(s1) == true);
    t.releasePacket(p);
    CHECK(t.used() == 0);
    CHECK(t.reserved() == 0);
    CHECK(t.activePackets() == 0);

    // The same with one branch: the slot of a fully sent packet is reused
    // for the next packet, and its refcount belongs to the new flit only.
    int q = -1;
    int r = -1;
    CHECK(t.admit(2, 1, 1, 0, 0, q) == McAdmitResult::Admitted);
    int r0 = t.store(q, 0, 1);
    CHECK(t.dropRef(r0) == true);
    t.releasePacket(q);
    CHECK(t.admit(3, 1, 1, 0, 0, r) == McAdmitResult::Admitted);
    int r1 = t.store(r, 0, 1);
    CHECK(r1 >= 0 && t.entry(r1).ref_count == 1);
    CHECK(t.dropRef(r1) == true);
    t.releasePacket(r);
    CHECK(t.activePackets() == 0);
    CHECK(t.used() == 0 && t.reserved() == 0);
}

int
main()
{
    test_admit_two_branches();
    test_full_packet_admission();
    test_flow_quota();
    test_no_partial_admission();
    test_outstanding_limit();
    test_slot_recycling();
    if (g_failures) {
        std::printf("FORK BUFFER: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("FORK BUFFER: all checks passed\n");
    return 0;
}
