// Host unit tests for the in-network reduction operand/context bookkeeping
// (src/mem/ruby/network/garnet/router_in_network/ReductionTable.hh).
//
// Covers the spec's reduction cases at the bookkeeping level:
//   R1  2->1 SUM
//   R2  N->1 with 4 contributors, several payload flits
//   R3  asynchronous arrival (a partial index set must not compute)
//   R4  concurrent reduction_ids in the same router
//   R5  epoch isolation (same id, different epoch => mismatch, no mixing)
//   R8  whole-operation operand-buffer reservation / backpressure
// plus duplicate-contributor detection and the ascending-slot combine order.

#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>

#include "mem/ruby/network/garnet/router_in_network/ReductionTable.hh"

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

static const uint32_t kPayloadBytes = 32;   // InNetPayloadBytes

static void
putU64(uint8_t *p, uint64_t v)
{
    std::memcpy(p, &v, sizeof(v));
}

static uint64_t
getU64(const uint8_t *p)
{
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
    return v;
}

static void
test_two_contributors_sum()
{
    std::printf("R1: 2->1 SUM, one payload flit\n");
    ReductionTable t(/*max_contexts*/ 4, /*capacity*/ 1024,
                     /*max_payload_flits*/ 8, /*max_contributors*/ 4);
    const int ctx = t.begin(/*tree*/ 0, /*id*/ 1, /*epoch*/ 0,
                            ReductionOp::Sum, ReductionType::UInt64,
                            /*payload_flits*/ 1, /*element_count*/ 4,
                            /*n_contrib*/ 2, kPayloadBytes);
    CHECK(ctx == 0);
    CHECK(t.activeContexts() == 1);
    CHECK(t.context(ctx).state == RedCtxState::Collecting);

    uint8_t a[kPayloadBytes] = {}, b[kPayloadBytes] = {};
    putU64(a, 10);
    putU64(a + 8, 20);
    putU64(b, 1);
    putU64(b + 8, 2);
    CHECK(t.contribute(ctx, 0, /*slot*/ 0, a, 16) == 0);
    CHECK(t.context(ctx).state == RedCtxState::Collecting);
    CHECK(t.contribute(ctx, 0, /*slot*/ 1, b, 16) == 0);
    CHECK(t.context(ctx).state == RedCtxState::ReadyToEmit);
    CHECK(t.stats().computes == 1);

    const uint8_t *out = nullptr;
    int vb = 0;
    CHECK(t.takeResult(ctx, &out, vb) == (int)kPayloadBytes);
    CHECK(vb == 16);
    CHECK(getU64(out) == 11);
    CHECK(getU64(out + 8) == 22);
    CHECK(t.allEmitted(ctx));
    t.release(ctx);
    CHECK(t.activeContexts() == 0);
    CHECK(t.usedBytes() == 0);
    CHECK(t.reservedBytes() == 0);
    CHECK(t.stats().completed == 1);
}

static void
test_four_contributors_out_of_order()
{
    std::printf("R2/R3: 4->1, 2 payload flits, asynchronous arrival\n");
    ReductionTable t(4, 4096, 8, 4);
    const int ctx = t.begin(0, 42, 7, ReductionOp::Max, ReductionType::Int32,
                            /*payload_flits*/ 2, /*element_count*/ 8,
                            /*n_contrib*/ 4, kPayloadBytes);
    CHECK(ctx >= 0);

    // contributors 2 and 0 arrive first: neither index is complete, so no
    // operator may run yet (R3).
    auto contribution = [&](int slot, uint32_t idx, int32_t val) {
        uint8_t buf[kPayloadBytes] = {};
        std::memcpy(buf, &val, sizeof(val));
        return t.contribute(ctx, idx, slot, buf, sizeof(val));
    };
    CHECK(contribution(2, 0, 5) == 0);
    CHECK(contribution(0, 0, 7) == 0);
    CHECK(t.stats().computes == 0);
    CHECK(t.context(ctx).state == RedCtxState::Collecting);

    // a duplicate contribution to the same (index, slot) is rejected and
    // counted, and it does not disturb the received mask.
    CHECK(contribution(0, 0, 99) == 2);
    CHECK(t.stats().duplicate_contributors == 1);
    CHECK(t.context(ctx).state == RedCtxState::Collecting);

    // index 1 completes before index 0
    CHECK(contribution(1, 1, 3) == 0);
    CHECK(contribution(3, 1, 8) == 0);
    CHECK(contribution(2, 1, 1) == 0);
    CHECK(contribution(0, 1, 4) == 0);
    CHECK(t.stats().computes == 1);
    CHECK(t.context(ctx).state == RedCtxState::Collecting);

    CHECK(contribution(1, 0, 2) == 0);
    CHECK(contribution(3, 0, 1) == 0);
    CHECK(t.stats().computes == 2);
    CHECK(t.context(ctx).state == RedCtxState::ReadyToEmit);

    // result index 0 = max over the ascending source-slot order
    const uint8_t *out = nullptr;
    int vb = 0;
    CHECK(t.takeResult(ctx, &out, vb) == (int)kPayloadBytes);
    int32_t r0 = 0;
    std::memcpy(&r0, out, sizeof(r0));
    CHECK(r0 == 7);
    CHECK(t.takeResult(ctx, &out, vb) == (int)kPayloadBytes);
    int32_t r1 = 0;
    std::memcpy(&r1, out, sizeof(r1));
    CHECK(r1 == 8);
    CHECK(t.takeResult(ctx, &out, vb) == -1);   // no more results
    CHECK(t.allEmitted(ctx));
    t.release(ctx);
    CHECK(t.usedBytes() == 0 && t.reservedBytes() == 0);
}

static void
test_concurrent_ids()
{
    std::printf("R4: concurrent reduction ids in one router\n");
    ReductionTable t(4, 4096, 4, 2);
    const int c1 = t.begin(0, 1, 0, ReductionOp::Sum, ReductionType::UInt32,
                           1, 1, 2, kPayloadBytes);
    const int c2 = t.begin(0, 2, 0, ReductionOp::Sum, ReductionType::UInt32,
                           1, 1, 2, kPayloadBytes);
    CHECK(c1 >= 0 && c2 >= 0 && c1 != c2);
    CHECK(t.activeContexts() == 2);
    uint8_t x[kPayloadBytes] = {}, y[kPayloadBytes] = {};
    putU64(x, 1);
    putU64(y, 2);
    CHECK(t.contribute(c1, 0, 0, x, 8) == 0);
    CHECK(t.contribute(c2, 0, 0, y, 8) == 0);
    CHECK(t.contribute(c1, 0, 1, y, 8) == 0);
    CHECK(t.contribute(c2, 0, 1, x, 8) == 0);
    CHECK(t.context(c1).state == RedCtxState::ReadyToEmit);
    CHECK(t.context(c2).state == RedCtxState::ReadyToEmit);
    const uint8_t *out = nullptr;
    int vb = 0;
    CHECK(t.takeResult(c1, &out, vb) == (int)kPayloadBytes);
    CHECK(getU64(out) == 3);
    t.release(c1);
    CHECK(t.activeContexts() == 1);
    t.release(c2);
    CHECK(t.activeContexts() == 0);
}

static void
test_epoch_isolation()
{
    std::printf("R5: epoch isolation\n");
    ReductionTable t(4, 4096, 4, 2);
    CHECK(t.begin(0, 9, /*epoch*/ 0, ReductionOp::Sum, ReductionType::UInt32,
                  1, 1, 2, kPayloadBytes) >= 0);
    // same (tree, id) with a different epoch: mismatch, never a new context
    CHECK(t.begin(0, 9, /*epoch*/ 1, ReductionOp::Sum, ReductionType::UInt32,
                  1, 1, 2, kPayloadBytes) == -2);
    CHECK(t.find(0, 9, 0) == 0);
    CHECK(t.find(0, 9, 1) == -2);
    CHECK(t.find(0, 99, 0) == -1);
}

static void
test_reservation_backpressure()
{
    std::printf("R8: whole-operation reservation, backpressure on overflow\n");
    // room for one operation only: 2 contribs * 2 flits * 32 B + 2*32 B
    ReductionTable t(/*contexts*/ 2, /*capacity*/ 192, /*flits*/ 4, /*contrib*/ 2);
    const int c1 = t.begin(0, 1, 0, ReductionOp::Sum, ReductionType::UInt8,
                           2, 2, 2, kPayloadBytes);
    CHECK(c1 >= 0);
    CHECK(t.reservedBytes() == 192);
    // a second operation cannot reserve its whole operand buffer -> -1
    CHECK(t.begin(0, 2, 0, ReductionOp::Sum, ReductionType::UInt8,
                  2, 2, 2, kPayloadBytes) == -1);
    CHECK(t.stats().reservation_failures == 1);
    CHECK(t.activeContexts() == 1);
    // a too-long payload is rejected by the max-packet-flits limit
    t.release(c1);
    CHECK(t.begin(0, 3, 0, ReductionOp::Sum, ReductionType::UInt8,
                  /*payload_flits*/ 5, 1, 2, kPayloadBytes) == -1);
    // an operator that does not support the type is rejected
    CHECK(t.begin(0, 4, 0, ReductionOp::BitAnd, ReductionType::Float32,
                  1, 1, 2, kPayloadBytes) == -1);
}

int
main()
{
    test_two_contributors_sum();
    test_four_contributors_out_of_order();
    test_concurrent_ids();
    test_epoch_isolation();
    test_reservation_backpressure();
    if (g_failures) {
        std::printf("REDUCTION TABLE: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("REDUCTION TABLE: all checks passed\n");
    return 0;
}
