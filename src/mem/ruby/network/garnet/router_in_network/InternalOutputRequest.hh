/*
 * Unified output-port arbitration request.
 *
 * Every producer of output-port traffic (the normal crossbar path, in-router
 * multicast branches and reduction result flits) submits one of these to the
 * per-output-port arbiter inside SwitchAllocator.  The arbiter grants at most
 * one request per output port per cycle; a request only becomes a *send* when
 * the switch slot is actually taken, and only a completed send is *committed*
 * (read pointer / refcount / result index advance).  In this synchronous
 * implementation Grant == Send == Commit in the same cycle, and the callers
 * advance their state only in `commit()`.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_INTERNALOUTPUTREQUEST_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_INTERNALOUTPUTREQUEST_HH__

#include <cstdint>

#include "mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh"

namespace gem5
{
namespace ruby
{
namespace garnet
{

class flit;
class InternalTrafficSource;

/** One candidate for one output port in one cycle. */
struct InternalOutputRequest
{
    InNetKind kind = InNetKind::None;
    int output_port = -1;
    int output_vc = -1;   // -1: owner has not allocated one yet
    int vnet = 0;
    int cls = -1;         // output-VC class (-1 = unconstrained)
    // unit-internal identity of the owner (branch handle / reduction context)
    uint64_t context_id = 0;
    // which flit of that owner would be sent
    uint64_t request_id = 0;
    flit* data = nullptr;
    // set by the arbiter if this request is allowed to take the slot; the
    // owner is then asked to `commit()`
    int granted_port = -1;
};

/**
 * Interface implemented by MulticastUnit and ReductionUnit: they enumerate
 * their ready branches for a given output port and commit a granted send.
 */
class InternalTrafficSource
{
  public:
    virtual ~InternalTrafficSource() = default;

    virtual InNetKind kind() const = 0;
    virtual bool empty() const = 0;

    /**
     * Collect at most `max` requests for `outport`.  Returned requests carry
     * output_vc = -1 when the owner has not allocated a VC yet; the arbiter
     * resolves/allocates it through the OutputUnit before granting.
     */
    virtual void collectRequests(int outport,
                                 std::vector<InternalOutputRequest>& out,
                                 int max = 1) = 0;

    /**
     * Perform the send of a granted request.  Returns the flit to hand to the
     * crossbar, or nullptr if the send turned out to be impossible (caller then
     * must not count it as a grant).  On success the owner advances its own
     * pointers/refcounts.
     */
    virtual flit* commit(const InternalOutputRequest& req) = 0;
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_INTERNALOUTPUTREQUEST_HH__
