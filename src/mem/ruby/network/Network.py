# Copyright (c) 2009 Advanced Micro Devices, Inc.
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

from m5.objects.BasicLink import (
    BasicExtLink,
    BasicIntLink,
)
from m5.objects.BasicRouter import BasicRouter
from m5.objects.ClockedObject import ClockedObject
from m5.params import *
from m5.proxy import *


class RubyNetwork(ClockedObject):
    type = "RubyNetwork"
    cxx_class = "gem5::ruby::Network"
    cxx_header = "mem/ruby/network/Network.hh"
    abstract = True

    topology = Param.String(
        "Not Specified", "the name of the imported topology module"
    )

    number_of_virtual_networks = Param.Unsigned(
        "Number of virtual networks "
        "used by the coherence protocol in use.  The on-chip network "
        "assumes the protocol numbers vnets starting from 0.  Therefore, "
        "the number of virtual networks should be one more than the "
        "highest numbered vnet in use."
    )
    control_msg_size = Param.Int(8, "")
    ruby_system = Param.RubySystem("")

    routers = VectorParam.BasicRouter("Network routers")
    netifs = VectorParam.ClockedObject("Network Interfaces")
    ext_links = VectorParam.BasicExtLink("Links to external nodes")
    int_links = VectorParam.BasicIntLink("Links between internal nodes")

    in_port = VectorResponsePort("CPU input port")
    out_port = VectorRequestPort("CPU output port")

    data_msg_size = Param.Int(
        Parent.block_size_bytes,
        "Size of data messages. Defaults to the parent "
        "RubySystem cache line size.",
    )

    data_header_flit = Param.Bool(
        False,
        "Count the message header as its own flit for data-class "
        "messages: flits = ceil(data_size / flit_size) + 1 (stock-gem5 "
        "style). Default False keeps the payload-only sizing "
        "ceil(data_size / flit_size); control messages are never enlarged "
        "in either mode.",
    )

    flit_datagram = Param.Bool(
        False,
        "Arbitrate the network at single-flit granularity: every flit is "
        "typed HEAD_TAIL and does its own route compute and switch "
        "arbitration, so multi-flit transfers stream as independent "
        "datagram flits. Requires vcs_per_vnet == 1: the vnet's single VC "
        "is then a shared credit-gated channel — a flit is accepted "
        "whenever the downstream VC buffer has a free slot, so one VC "
        "buffer can hold flits of several packets at once (no per-packet "
        "out-VC allocation). The endpoints still see the true transfer "
        "framing (the NI reassembles message completion from the flit "
        "count). Default False keeps stock wormhole behavior.",
    )

    vc_slot_sharing_packet_interleave = Param.Bool(
        False,
        "Wormhole mode with SHARED VC buffer slots (per-message VC "
        "continuity preserved): the NI door admits a message whenever the "
        "out-VC FIFO can accept it (no one-unacked-message-per-VC "
        "ACTIVE/IDLE handshake) and every flit of the message then rides "
        "that one out-VC; a router head flit allocates an out-VC on credit "
        "availability (any VC of the vnet with a free slot, most-credits "
        "first) and its body/tail keep it.  Several messages may therefore "
        "be in flight on one VC simultaneously: each message stays an "
        "in-order (FIFO) stream on its VC, but different messages' flits "
        "INTERLEAVE on the wire (a later message's head/body can slip "
        "between an earlier message's body flits) -- hence the switch "
        "name; the endpoints recover each message's framing from the "
        "flit's own is_msg_head/is_msg_tail flags.  Removes the free-signal "
        "round-trip serialization of stock wormhole while keeping "
        "message-level (not per-flit) arbitration. Default False keeps "
        "stock wormhole behavior.",
    )

    vc_slot_sharing_packet_continuous = Param.Bool(
        False,
        "Wormhole mode with SHARED VC buffer slots and per-packet "
        "CONTIGUITY: same admission family as "
        "vc_slot_sharing_packet_interleave (the NI door admits a message "
        "whenever the out-VC FIFO can accept it, and every flit of the "
        "message then rides that one out-VC; a router head flit "
        "allocates an out-VC on credit availability, most-credits "
        "first), but the allocated out-VC is OWNED by the message from "
        "its head grant to its tail grant: no other message's flit is "
        "sent on that VC in between, so every packet's flits stay a "
        "CONTIGUOUS block in each VC buffer they occupy (per-VC wire "
        "streams are back-to-back packet blocks; the NI out-VC FIFOs "
        "likewise queue whole messages).  A new packet's head may still "
        "be admitted onto the shared VC buffer whenever a slot is free "
        "(slot sharing without the one-message-per-VC occupancy gate -- "
        "the head enters right behind the previous message's tail, no "
        "free-signal round trip).  Removes the turnaround bubble of "
        "stock wormhole while keeping packet-granular arbitration AND "
        "per-packet contiguity. Default False keeps stock wormhole "
        "behavior.",
    )
