/*
 * In-router multicast fan-out description carried by a HEAD flit.
 *
 * The producer of a multicast packet (the trace-replay hook today, a
 * dedicated protocol/NI producer later) stamps the whole branch set on the
 * head; every branch then receives every flit of the packet from the shared
 * fork buffer.  Branch 0 is the primary continuation.
 */

#ifndef __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_MCASTROUTE_HH__
#define __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_MCASTROUTE_HH__

#include <memory>
#include <vector>

#include "mem/ruby/network/garnet/CommonTypes.hh"

namespace gem5
{
namespace ruby
{
namespace garnet
{

struct MulticastBranch
{
    // Output port at the router that owns the fan-out.  -1 means "resolve it
    // through the routing table with net_dest" (used for Local legs: a
    // router may carry several Local output ports, one per external link,
    // and only the routing table knows which one leads to the named dir).
    int outport = -1;
    int dest_router = -1;   // next (single-hop) router, or this router
    int dest_ni = -1;
    NetDest net_dest;
    int cls = -1;           // output-VC class (-1 = unconstrained)
    int trace_id = -1;      // trace stream identity of this leg
    bool local = false;     // leg ejects at the fan-out router
};

struct MulticastRoute
{
    uint32_t flow_id = 0;
    // vnet of the stream (all branches of one packet stay in one vnet)
    int vnet = 0;
    // flits of the whole packet (shared by every branch: a fan-out copies the
    // same payload, so all legs must have the same length)
    uint32_t packet_flits = 0;
    std::vector<MulticastBranch> branches;   // branches[0] = primary
};

using MulticastRoutePtr = std::shared_ptr<const MulticastRoute>;

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_ROUTER_IN_NETWORK_MCASTROUTE_HH__
