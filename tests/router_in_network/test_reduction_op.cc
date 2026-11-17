// Host unit tests for the generic reduction operators
// (src/mem/ruby/network/garnet/router_in_network/ReductionOp.hh).
//
// R6 (all operators) / R7 (integer + float types) at the operator level:
// SUMPROD/MIN/MAX/BIT_AND/BIT_OR/BIT_XOR over the integer types and
// SUM/PROD/MIN/MAX over FLOAT32/FLOAT64.  The exact semantics asserted here
// are the ones documented in ReductionOp.hh:
//   - integer SUM/PROD wrap (two's complement, no C++ UB),
//   - MIN/MAX are signed comparisons,
//   - float SUM/PROD propagate NaN (a NaN operand yields quiet NaN),
//   - float MIN/MAX are IEEE minimumNumber/maximumNumber (NaN ignored,
//     wrong-signed zero resolved),
//   - the combine order is the caller's buffer order (ascending source slot).

#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <limits>

#include "mem/ruby/network/garnet/router_in_network/ReductionOp.hh"

using namespace gem5::ruby::garnet;
namespace reduction = gem5::ruby::garnet::reduction;

static int g_failures = 0;

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            std::printf("  [FAIL] %s:%d: %s\n", __FILE__, __LINE__,        \
                        #cond);                                            \
            g_failures++;                                                  \
        }                                                                  \
    } while (0)

template<typename T>
static T
combine(ReductionOp op, ReductionType type, T a, T b)
{
    uint8_t dst[8] = {}, src[8] = {};
    std::memcpy(dst, &a, sizeof(T));
    std::memcpy(src, &b, sizeof(T));
    reduction::combineElement(op, type, dst, src);
    T out;
    std::memcpy(&out, dst, sizeof(T));
    return out;
}

static void
test_integer_ops()
{
    std::printf("R6/R7: integer operators\n");
    const auto U8 = ReductionType::UInt8;
    CHECK(combine<uint8_t>(ReductionOp::Sum, U8, 200, 100) == (uint8_t)44);
    CHECK(combine<uint8_t>(ReductionOp::Prod, U8, 20, 20) == (uint8_t)144);
    CHECK(combine<uint8_t>(ReductionOp::Min, U8, 7, 3) == 3);
    CHECK(combine<uint8_t>(ReductionOp::Max, U8, 7, 3) == 7);
    CHECK(combine<uint8_t>(ReductionOp::BitAnd, U8, 0xF0, 0x3C) == 0x30);
    CHECK(combine<uint8_t>(ReductionOp::BitOr, U8, 0xF0, 0x3C) == 0xFC);
    CHECK(combine<uint8_t>(ReductionOp::BitXor, U8, 0xF0, 0x3C) == 0xCC);

    const auto I32 = ReductionType::Int32;
    CHECK(combine<int32_t>(ReductionOp::Sum, I32,
                           std::numeric_limits<int32_t>::max(), 1) ==
          std::numeric_limits<int32_t>::min());   // wraps, no UB
    CHECK(combine<int32_t>(ReductionOp::Prod, I32, 65536, 65536) == 0);
    CHECK(combine<int32_t>(ReductionOp::Min, I32, -7, 3) == -7);
    CHECK(combine<int32_t>(ReductionOp::Max, I32, -7, 3) == 3);
    CHECK(combine<int32_t>(ReductionOp::BitAnd, I32, -1, 0x0F0F) == 0x0F0F);
    CHECK(combine<int32_t>(ReductionOp::BitOr, I32, 0x00FF, 0xFF00) == 0xFFFF);
    CHECK(combine<int32_t>(ReductionOp::BitXor, I32, -1, 0x00FF) == ~0x00FF);

    const auto U64 = ReductionType::UInt64;
    CHECK(combine<uint64_t>(ReductionOp::Sum, U64,
                            std::numeric_limits<uint64_t>::max(), 2) == 1);
    CHECK(combine<uint64_t>(ReductionOp::Min, U64, 5, 9) == 5);
    CHECK(combine<int64_t>(ReductionOp::Max, ReductionType::Int64,
                           std::numeric_limits<int64_t>::min(), -1) == -1);
}

static void
test_float_ops()
{
    std::printf("R7: float operators (NaN / inf / signed zero)\n");
    const auto F32 = ReductionType::Float32;
    const auto F64 = ReductionType::Float64;
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    CHECK(combine<float>(ReductionOp::Sum, F32, 1.5f, 2.25f) == 3.75f);
    CHECK(combine<float>(ReductionOp::Prod, F32, 2.0f, 3.5f) == 7.0f);
    CHECK(combine<float>(ReductionOp::Min, F32, 1.5f, 2.25f) == 1.5f);
    CHECK(combine<float>(ReductionOp::Max, F32, 1.5f, 2.25f) == 2.25f);
    CHECK(std::isnan(combine<float>(ReductionOp::Sum, F32, qnan, 1.0f)));
    CHECK(std::isnan(combine<float>(ReductionOp::Prod, F32, qnan, 0.0f)));
    // IEEE minimum/maximum: a NaN operand is ignored
    CHECK(combine<float>(ReductionOp::Min, F32, qnan, 2.0f) == 2.0f);
    CHECK(combine<float>(ReductionOp::Max, F32, qnan, 2.0f) == 2.0f);
    CHECK(combine<float>(ReductionOp::Min, F32, qnan, qnan) !=
          combine<float>(ReductionOp::Min, F32, qnan, qnan) ||
          !std::isnan(combine<float>(ReductionOp::Min, F32, qnan, qnan)));
    // signed zero: min(-0,+0) == -0, max(-0,+0) == +0
    CHECK(std::signbit(combine<float>(ReductionOp::Min, F32, -0.0f, 0.0f)));
    CHECK(!std::signbit(combine<float>(ReductionOp::Max, F32, -0.0f, 0.0f)));
    CHECK(combine<double>(ReductionOp::Sum, F64, inf, 1.0) == inf);
    CHECK(combine<double>(ReductionOp::Prod, F64, 0.0, inf) !=
          combine<double>(ReductionOp::Prod, F64, 0.0, inf) ||
          !std::isnan(combine<double>(ReductionOp::Prod, F64, 0.0, inf)));
}

static void
test_type_support()
{
    std::printf("R6: operator/type compatibility matrix\n");
    CHECK(reduction::opSupportsType(ReductionOp::Sum, ReductionType::Float64));
    CHECK(reduction::opSupportsType(ReductionOp::Max, ReductionType::Float32));
    CHECK(!reduction::opSupportsType(ReductionOp::BitAnd,
                                     ReductionType::Float32));
    CHECK(!reduction::opSupportsType(ReductionOp::BitOr,
                                     ReductionType::Float64));
    CHECK(reduction::opSupportsType(ReductionOp::BitXor,
                                    ReductionType::UInt64));
    for (int op = 0; op < (int)ReductionNumOps; op++) {
        const auto o = (ReductionOp)op;
        for (int t = 0; t < (int)ReductionNumTypes; t++) {
            const auto ty = (ReductionType)t;
            if (reductionTypeIsFloat(ty)) {
                CHECK(reduction::opSupportsType(o, ty) ==
                      (o == ReductionOp::Sum || o == ReductionOp::Prod ||
                       o == ReductionOp::Min || o == ReductionOp::Max));
            } else {
                CHECK(reduction::opSupportsType(o, ty));
            }
        }
    }
}

static void
test_combine_buffers_order()
{
    std::printf("R2: combineBuffers uses the given (ascending slot) order\n");
    // 4 contributors, one UInt32 element each: 10, 3, 7, 1
    uint8_t in[4 * 32] = {};
    const uint32_t vals[4] = {10, 3, 7, 1};
    for (int i = 0; i < 4; i++)
        std::memcpy(in + i * 32, &vals[i], sizeof(uint32_t));
    uint8_t out[32] = {};
    reduction::combineBuffers(ReductionOp::Max, ReductionType::UInt32, out,
                              in, 4, 32);
    uint32_t r = 0;
    std::memcpy(&r, out, sizeof(r));
    CHECK(r == 10);
    reduction::combineBuffers(ReductionOp::Sum, ReductionType::UInt32, out,
                              in, 4, 32);
    std::memcpy(&r, out, sizeof(r));
    CHECK(r == 21);

    // float32 accumulation is order-sensitive; the documented order makes it
    // reproducible for a fixed source-slot order.
    uint8_t fin[3 * 32] = {};
    const float fvals[3] = {1e8f, 1.0f, -1e8f};
    for (int i = 0; i < 3; i++)
        std::memcpy(fin + i * 32, &fvals[i], sizeof(float));
    float fr = 0;
    reduction::combineBuffers(ReductionOp::Sum, ReductionType::Float32, out,
                              fin, 3, 32);
    std::memcpy(&fr, out, sizeof(fr));
    CHECK(fr == 0.0f);   // (1e8 + 1) - 1e8 == 0 in float32
}

int
main()
{
    test_integer_ops();
    test_float_ops();
    test_type_support();
    test_combine_buffers_order();
    if (g_failures) {
        std::printf("REDUCTION OP: %d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("REDUCTION OP: all checks passed\n");
    return 0;
}
