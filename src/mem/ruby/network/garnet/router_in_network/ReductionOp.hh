/*
 * Generic in-network reduction operators (integer + float).
 *
 * Pure C++ (no gem5 dependency) so the semantics can be unit-tested on the
 * host; see tests/router_in_network/test_reduction_op.cc.
 *
 * Semantics (documented, no undefined behaviour):
 *  - integer SUM/PROD wrap modulo 2^width (two's complement for signed
 *    types; computed in the corresponding unsigned type and converted back
 *    with memcpy, so no signed overflow UB),
 *  - BIT_AND/BIT_OR/BIT_XOR are integer-only (rejected for float types),
 *  - float SUM/PROD: NaN wins (if an operand is NaN the result is a quiet
 *    NaN); signed zeros follow IEEE 754 (0 + -0 = +0),
 *  - float MIN/MAX: std::fmin/std::fmax, i.e. IEEE 754 minimumNumber /
 *    maximumNumber: NaN operands are ignored (min(NaN, x) = x), and
 *    min(-0,+0) = -0, max(-0,+0) = +0,
 *  - the reduction order is defined by the caller: contributors are
 *    combined in ascending source-slot order (NOT arrival order), so a
 *    result is reproducible; float sums are still not associative, which is
 *    documented as a property of the operator, not a bug.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONOP_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONOP_HH__

#include <cmath>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

#include "mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh"

namespace gem5
{
namespace ruby
{
namespace garnet
{
namespace reduction
{

template <typename T>
inline T
loadVal(const uint8_t *p)
{
    T v;
    std::memcpy(&v, p, sizeof(T));
    return v;
}

template <typename T>
inline void
storeVal(uint8_t *p, T v)
{
    std::memcpy(p, &v, sizeof(T));
}

// Integer SUM/PROD/BIT ops, carried out in the unsigned counterpart so that
// overflow wraps instead of invoking UB.
template <typename T>
inline T
combineInteger(ReductionOp op, T a, T b)
{
    using U = typename std::make_unsigned<T>::type;
    U ua = static_cast<U>(a);
    U ub = static_cast<U>(b);
    U r;
    switch (op) {
      case ReductionOp::Sum: r = static_cast<U>(ua + ub); break;
      case ReductionOp::Prod: r = static_cast<U>(ua * ub); break;
      case ReductionOp::BitAnd: r = static_cast<U>(ua & ub); break;
      case ReductionOp::BitOr: r = static_cast<U>(ua | ub); break;
      case ReductionOp::BitXor: r = static_cast<U>(ua ^ ub); break;
      case ReductionOp::Min:
        return (a < b) ? a : b;
      case ReductionOp::Max:
        return (a > b) ? a : b;
      default:
        return a;
    }
    T out;
    std::memcpy(&out, &r, sizeof(T));
    return out;
}

inline bool
opSupportsType(ReductionOp op, ReductionType t)
{
    const bool is_float = reductionTypeIsFloat(t);
    if (reductionTypeSize(t) == 0) {
        return false;
    }
    if (is_float) {
        // bitwise ops are not defined for IEEE floats
        return op == ReductionOp::Sum || op == ReductionOp::Prod ||
               op == ReductionOp::Min || op == ReductionOp::Max;
    }
    return true;
}

// Combine one element: dst = op(dst, src).  dst is both accumulator and
// output (the first contributor is copied in verbatim by the caller).
inline void
combineElement(ReductionOp op, ReductionType type, uint8_t *dst,
               const uint8_t *src)
{
    switch (type) {
      case ReductionType::UInt8:
        storeVal<uint8_t>(dst, combineInteger<uint8_t>(op,
            loadVal<uint8_t>(dst), loadVal<uint8_t>(src)));
        break;
      case ReductionType::UInt16:
        storeVal<uint16_t>(dst, combineInteger<uint16_t>(op,
            loadVal<uint16_t>(dst), loadVal<uint16_t>(src)));
        break;
      case ReductionType::UInt32:
        storeVal<uint32_t>(dst, combineInteger<uint32_t>(op,
            loadVal<uint32_t>(dst), loadVal<uint32_t>(src)));
        break;
      case ReductionType::UInt64:
        storeVal<uint64_t>(dst, combineInteger<uint64_t>(op,
            loadVal<uint64_t>(dst), loadVal<uint64_t>(src)));
        break;
      case ReductionType::Int8:
        storeVal<int8_t>(dst, combineInteger<int8_t>(op,
            loadVal<int8_t>(dst), loadVal<int8_t>(src)));
        break;
      case ReductionType::Int16:
        storeVal<int16_t>(dst, combineInteger<int16_t>(op,
            loadVal<int16_t>(dst), loadVal<int16_t>(src)));
        break;
      case ReductionType::Int32:
        storeVal<int32_t>(dst, combineInteger<int32_t>(op,
            loadVal<int32_t>(dst), loadVal<int32_t>(src)));
        break;
      case ReductionType::Int64:
        storeVal<int64_t>(dst, combineInteger<int64_t>(op,
            loadVal<int64_t>(dst), loadVal<int64_t>(src)));
        break;
      case ReductionType::Float32: {
        const float a = loadVal<float>(dst);
        const float b = loadVal<float>(src);
        float r;
        if (op == ReductionOp::Sum) {
            r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<
                    float>::quiet_NaN() : (a + b);
        } else if (op == ReductionOp::Prod) {
            r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<
                    float>::quiet_NaN() : (a * b);
        } else if (op == ReductionOp::Min) {
            r = std::fmin(a, b);
            // IEEE 754 leaves min(-0,+0) implementation-defined; pin it to
            // -0 so a reduction result does not depend on the libm.
            if (a == 0.0f && b == 0.0f)
                r = (std::signbit(a) || std::signbit(b)) ? -0.0f : 0.0f;
        } else if (op == ReductionOp::Max) {
            r = std::fmax(a, b);
            if (a == 0.0f && b == 0.0f)
                r = (!std::signbit(a) || !std::signbit(b)) ? 0.0f : -0.0f;
        } else {
            r = a;
        }
        storeVal<float>(dst, r);
        break;
      }
      case ReductionType::Float64: {
        const double a = loadVal<double>(dst);
        const double b = loadVal<double>(src);
        double r;
        if (op == ReductionOp::Sum) {
            r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<
                    double>::quiet_NaN() : (a + b);
        } else if (op == ReductionOp::Prod) {
            r = (std::isnan(a) || std::isnan(b)) ? std::numeric_limits<
                    double>::quiet_NaN() : (a * b);
        } else if (op == ReductionOp::Min) {
            r = std::fmin(a, b);
            if (a == 0.0 && b == 0.0)
                r = (std::signbit(a) || std::signbit(b)) ? -0.0 : 0.0;
        } else if (op == ReductionOp::Max) {
            r = std::fmax(a, b);
            if (a == 0.0 && b == 0.0)
                r = (!std::signbit(a) || !std::signbit(b)) ? 0.0 : -0.0;
        } else {
            r = a;
        }
        storeVal<double>(dst, r);
        break;
      }
    }
}

// Reduce a whole payload buffer (n_elem elements of `type`):
// out = op(in[0], in[1], ...) in the given order.
inline void
combineBuffers(ReductionOp op, ReductionType type, uint8_t *out,
               const uint8_t *in, int n_bufs, int bytes)
{
    const int elem = reductionTypeSize(type);
    if (bytes < elem || n_bufs <= 0) {
        return;
    }
    std::memcpy(out, in, bytes);
    for (int b = 1; b < n_bufs; b++) {
        for (int off = 0; off + elem <= bytes; off += elem) {
            combineElement(op, type, out + off, in + b * bytes + off);
        }
    }
}

} // namespace reduction
} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_REDUCTIONOP_HH__
