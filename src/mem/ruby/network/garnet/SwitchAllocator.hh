/*
 * Copyright (c) 2020 Inria
 * Copyright (c) 2016 Georgia Institute of Technology
 * Copyright (c) 2008 Princeton University
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */


#ifndef __MEM_RUBY_NETWORK_GARNET_0_SWITCHALLOCATOR_HH__
#define __MEM_RUBY_NETWORK_GARNET_0_SWITCHALLOCATOR_HH__

#include <iostream>
#include <vector>

#include "mem/ruby/common/Consumer.hh"
#include "mem/ruby/network/garnet/CommonTypes.hh"
#include "mem/ruby/network/garnet/router_in_network/InternalOutputRequest.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

class Router;
class InputUnit;
class OutputUnit;

class SwitchAllocator : public Consumer
{
  public:
    SwitchAllocator(Router *router);
    void wakeup();
    void init();
    void clear_request_vector();
    void check_for_wakeup();
    int get_vnet (int invc);
    void print(std::ostream& out) const {};
    void arbitrate_inports();
    void arbitrate_outports();
    bool send_allowed(int inport, int invc, int outport, int outvc,
                      int req_cls = -1);
    int vc_allocate(int outport, int inport, int invc);

    inline double
    get_input_arbiter_activity()
    {
        return m_input_arbiter_activity;
    }
    inline double
    get_output_arbiter_activity()
    {
        return m_output_arbiter_activity;
    }
    inline uint64_t
    get_perflit_tap_retries()
    {
        return m_perflit_tap_retries;
    }

    inline uint64_t
    get_primary_vc_retries()
    {
        return m_primary_vc_retries;
    }

    // router_in_network unified output arbitration counters
    inline uint64_t get_internal_requests() const
    { return m_internal_requests; }
    inline uint64_t get_multicast_grants() const
    { return m_multicast_grants; }
    inline uint64_t get_reduction_grants() const
    { return m_reduction_grants; }
    inline uint64_t get_internal_stall_cycles() const
    { return m_internal_stall_cycles; }

    void resetStats();

  private:
    int m_num_inports, m_num_outports;
    int m_num_vcs, m_vc_per_vnet;
    SwitchArbiterPolicy m_switch_arbiter;

    double m_input_arbiter_activity, m_output_arbiter_activity;
    // per-flit tap copies (trace_tap_perflit): cycles in which a copy leg
    // won SA but no Local out-VC was free, so the grant was retried.  A
    // non-zero value means the per-flit release is being exercised as a
    // real backpressure point; a persistently growing value means the Local
    // port is saturated.
    uint64_t m_perflit_tap_retries = 0;

    // trace_tap_bw (mixed slots): cycles in which the ordinary slot's flit won
    // SA but found no free out-VC at that port because a tap copy took the
    // last one earlier in the same cycle; the grant is retried next cycle.
    uint64_t m_primary_vc_retries = 0;

    Router *m_router;
    std::vector<int> m_round_robin_invc;
    std::vector<int> m_round_robin_inport;

    // router_in_network: per-output-port class rotation (0 = normal first,
    // 1 = multicast first, 2 = reduction first) so the three traffic classes
    // share one port without starving each other, and the unified-grant
    // counters (at most one grant per port per cycle across all classes).
    std::vector<int> m_internal_rr;
    uint64_t m_internal_requests = 0;
    uint64_t m_multicast_grants = 0;
    uint64_t m_reduction_grants = 0;
    uint64_t m_internal_stall_cycles = 0;

    // SA request of one input port this cycle: an output port + the input VC
    // + which leg of that VC's fan-out to send (leg < copies.size() = an
    // in-router multicast copy, leg == copies.size() = the primary stream).
    // Non-replicating traffic always produces exactly one request per input
    // port, i.e. the pre-existing behaviour.
    struct PortRequest
    {
        int outport = -1;
        int invc = -1;
        int leg = 0;
    };
    std::vector<std::vector<PortRequest>> m_requests;

    // leg helpers (leg index semantics as in PortRequest)
    int legOutport(int inport, int invc, int leg);
    int legOutvc(int inport, int invc, int leg);
    // perform one switch grant for (inport, invc, leg) toward outport
    bool grantLeg(int inport, int outport, int invc, int leg);
    // router_in_network: try to grant one multicast-branch or reduction-result
    // request on this output port.  Returns true if a flit was committed.
    bool grantInternal(int outport, InNetKind kind);
};

} // namespace garnet
} // namespace ruby
} // namespace gem5

#endif // __MEM_RUBY_NETWORK_GARNET_0_SWITCHALLOCATOR_HH__
