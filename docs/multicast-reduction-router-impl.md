# In-router multicast + in-network reduction (Garnet) — implementation notes

Status: implemented on branch `multicast-reduction-router`, validated on the
default trace `traffic/trace/noc-trace-4x6-xy/` (4 windows), unit-tested on
the host for both bookkeeping tables and the operator library.

Two independent switches, both default **off**:

| switch | effect when off |
|---|---|
| `--enable-multicast` | every flit takes the stock Garnet path (normal crossbar request only); the fork buffer / branch machinery does not exist at runtime |
| `--enable-reduction` | no reduction input port is claimed, no operand buffer is allocated; normal flits are untouched |

Note: `--enable-multicast` off does NOT disable fan-out replication in the
driver. The driver's default `--trace-fanout-reinject` replays a plan
fan-out by eject + owning-tester re-injection; the engine-off row above
describes the ROUTER only.

Both off ⇒ the router is bit-identical to the pre-change Garnet router. This
is verified below (all four trace windows reproduce the reference makespan
and the reference per-link flit counts exactly).

## 1. Module map

| file | role |
|---|---|
| `src/mem/ruby/network/garnet/router_in_network/InNetworkTypes.hh` | `InNetKind`, `ReductionPacketMeta`, `ReductionFlitMeta`, tree-config grammar + validator, `InNetPayloadBytes = 32` |
| `.../ForkBufferTable.hh` | pure full-packet admission / reservation / refcount bookkeeping (host-testable) |
| `.../ReductionTable.hh` | pure reduction context / operand-slot / compute-once bookkeeping (host-testable) |
| `.../ReductionOp.hh` | generic operator library (int + float, defined semantics) |
| `.../McastRoute.hh` | gem5-side fan-out descriptor (`MulticastBranch`, `MulticastRoute`) |
| `.../InternalOutputRequest.hh` | the single request type the per-output arbiter serves (`InternalTrafficSource`) |
| `.../MulticastUnit.{hh,cc}` | shared fork buffer engine: admission, store/refcount, per-branch independent send, out-VC allocation, stats |
| `.../ReductionUnit.{hh,cc}` | reduction engine: tree config resolution, contributor matching, operator, result emission, stats |
| `InputUnit.{hh,cc}` | consume-side integration: peek→admit/backpressure for multicast heads, contributor path for reduction flits, per-flit credit return |
| `SwitchAllocator.{hh,cc}` | unified per-output-port arbitration across normal / multicast / reduction |
| `CrossbarSwitch.{hh,cc}` | two extra per-port switch buffers for internally generated flits |
| `Router.{hh,cc}` | owns both units, `grant_internal_switch()`, `netDestOutport()`, parameter plumbing, stats |
| `flit.{hh,cc}` | `InNetKind` + reduction metadata fields (copied by `clone()`) |
| `GarnetNetwork.py`, `GarnetRouter`, `configs/network/Network.py` | SimObject params + CLI options |
| `tests/router_in_network/*.cc` | host unit tests (no gem5 binary needed) |
| `tools/trace_plan/check_link_flits.py` | per-link flit fidelity check (runtime vs the compiled window) |

## 2. Multicast engine

### 2.1 What engages it

Engagement is driven by the trace hook, and only there: a **head flit whose
`HookResult.copies` is non-empty**. The engine is the OPT-IN fan-out path;
the default is eject + owning-tester re-inject (`--trace-fanout-reinject`,
auto-on when `--enable-multicast` is off). The legacy copy-leg replication
(`serial`/`parallel`), the `perflit`/`packet` tap shapes and
`--trace-tap-bw` were removed (see §11), and the two current paths are
mutually exclusive (fatal if both are set). A plan with a fan-out fatals at
load only when NEITHER is set. Every other flit — body/tail of a non-fan-out packet, all synthetic traffic, all
cross-die traffic — takes the stock path untouched.

Because admission must be decided *before* the head is popped (a rejected
head must stay in the input VC and must **not** return upstream credit), the
head is `peekLink()`-ed. The hook result is computed once and cached per
`(inport, vc)` in `InputUnit::m_mc_plan`; the hook has side effects
(`TraceReplay::deliverLocalTap` logs `TAP_LOCAL`, copybuf FIFO push), so it
must not run twice for the same head [m00298+ summary: reuse condition is
`plan.valid && plan.trace_id == tid`].

### 2.2 Data structures

Three levels, exactly as specified:

* `ForkBufferTable::FlowCtx {id, used, quota, packets}` — `flow_id` is the
  source NI id in v1.
* `ForkBufferTable::PacketCtx {flow, length, reserved, arrived, branches,
  inport, vc, entries[]}`.
* `McBranchState {pkt, branch_id, outport, resolved_outport, outvc, vnet,
  cls, net_dest, dest_router, trace_id, read_index, head_sent, tail_sent}` —
  **one read pointer per branch**, never shared. Branch 0 is the primary
  continuation, branches 1..N the copies.

Entry: `{valid, packet, flit_index, ref_count}`; `ref_count` = number of
branches that must still send that flit. An entry is freed only when
`ref_count` reaches 0 (`dropRef()` decrements only on a real send).

`MulticastRoute` is built by `InputUnit` from the hook result:
`packet_flits = traceExpectedFlits(header's record)`; every copy leg must
have the same `traceExpectedFlits()` (panic otherwise — a shared fork buffer
cannot serve different lengths).

### 2.3 Admission (full-packet, atomic)

`ForkBufferTable::admit(flow, flits, branches, inport, vc, &pkt)` checks, in
order, and **before touching any state**:

1. `0 < flits <= multicast_max_packet_flits` (`BadPacketLength`),
2. `branches >= 1` (`NoBranch`),
3. `flits*branches <= multicast_max_outstanding_flits` when that cap is
   non-zero (`TooManyOutstanding`),
4. per-flow quota (`FlowQuota`), including the "new flow cannot fit its own
   packet into the quota" case,
5. `used + reserved + flits <= multicast_buffer_capacity` (`NoEntries`),
6. packet context slots (`NoPacketSlot`), branch slots (`NoBranchSlot`),
   flow slots (`NoFlowSlot`).

Only then is everything committed at once, so a failure leaves the table
untouched — no partial packet. On failure `InputUnit` keeps the head in the
link, returns no credit, and re-schedules itself one cycle later; the cached
plan is reused (head-of-line blocking on that VC is accepted by design).

`multicast_max_packet_flits` is a hard limit: a longer packet is refused
(`BadPacketLength`), never silently truncated or partially admitted.

### 2.4 Storing flits and credit flow

`InputUnit` stores the head **and** every body/tail of an admitted packet
into the fork buffer as they arrive (`storeFlit` moves ownership) and returns
the upstream credit **immediately, one credit per flit**. There is no
wait-for-branch condition on the input side: input VC occupancy is
decoupled from branch progress by construction (that is what the shared fork
buffer buys).

Order matters: `setRoute()` (which installs the branch descriptors) runs
before the first `storeFlit()`, because `storeFlit` sets the entry's
`ref_count` from `branches.size()`.

### 2.5 Branch send (independent, Garnet-conformant)

Each branch advances its own `read_index` when it is ready. A branch:

* allocates its **own output VC only at send time** (`select_free_vc(vnet,
  cls)`) — never pre-reserved at admission,
* waits independently when there is no free VC (counted in
  `branch_output_vc_wait_cycles`) or no downstream credit (`branch_credit_stall_cycles`),
* emits a clone of the flit with the branch's own route/outport and the
  branch's class, and keeps the out-VC until its TAIL (normal Garnet
  down-stream free-VC protocol; the branch never bypasses VC allocation).

The copy branches clone the `Message` (`msg->clone()`); the primary keeps the
original `MsgPtr`. This mirrors the existing per-replica tap reasoning: gem5
message enqueue/dequeue bookkeeping is per clone.

`outport == -1` in a branch descriptor means "resolve with the routing
table" (`Router::netDestOutport(vnet, net_dest)`), which is required for
Local legs (a router may have several local ports).

### 2.6 Output-VC / credit lifetime (multicast)

```
input VC: head..tail consumed  -> credit returned per flit (immediate)
fork buffer entry: ref_count = #branches, freed at 0 (last branch's send)
branch out-VC: allocated at first send of that branch, held to its TAIL,
               credit consumed per flit (decrement_credit), freed by the
               downstream free-VC path as in stock Garnet
packet context: released when every branch has sent its TAIL
```

## 3. Reduction engine

### 3.1 Tree configuration

`--reduction-tree-config` is a `;`-separated list of records:

```
tree=<id>,router=<r>,rank=<n>,parent=<port|->,parent_router=<r|->,children=<p1|p2|...|->,local=<0|1>
```

Example (2-level tree, root at router 0):

```
tree=0,router=0,rank=0,parent=-,parent_router=-,children=East,local=0;
tree=0,router=1,rank=1,parent=West,parent_router=0,children=-,local=1
```

Validation in `parseReductionTreeConfig()` and `ReductionUnit::init()`:

* exactly one root (`parent_router=-`) per tree, unique router per tree,
* the parent must exist in the tree and `parent.rank < entry.rank`
  (a per-tree acyclic ordering — **not** a whole-NoC deadlock proof, see §6),
* port names are `PortDirection` strings (`Local`/`East`/`West`/`North`/
  `South`) plus an optional trailing occurrence index (`Local1`),
* a non-root's `parent_port` must physically point toward its parent router
  (`traceOutportForNext(parent_router)`), else the router fatals,
* a non-root must have at least one child port or `local=1`,
* the root emits through its **Local** output port.

Everything is resolved once at `init()`; a bad config fatals at
configuration time, not at runtime.

### 3.2 Context key and lifecycle

Key = `(tree_id, reduction_id, epoch)`. `ReductionTable::find()` returns the
context index, `-1` (new), or `-2` when the same `(tree, id)` exists with a
different epoch — an epoch mismatch is an error, never a mix-in.

States: `Collecting → ReadyToEmit → Emitting → Complete` (plus `Error`).
Several operations may be in flight concurrently (`reduction_max_contexts`).

### 3.3 Whole-operation reservation

`begin()` reserves, up front,
`payload_flits * payload_bytes * n_contributors + payload_flits *
payload_bytes` (operands + result space). If it does not fit, the **first**
flit is refused (`RedContributeResult::Backpressure`) and the input VC keeps
back-pressuring — the operation is never partially accepted.

### 3.4 Contributor path (input VC released immediately)

`InputUnit::inNetPreConsume()` sees `InNetKind::Reduction` on a port that is
a configured child (or the local contributor) and calls
`ReductionUnit::contribute()`. On `Stored` the flit is consumed and its
credit returned **at once** — the input VC never waits for the other
contributors, the operator, or the result. On `Backpressure` the flit stays
in the link and the input VC is not credited. On `Dropped` (error: duplicate
contributor, out-of-range index, epoch mismatch) the flit is consumed and
counted, because a protocol error must not wedge the router.

Contributions may arrive in any cycle and any order. A slot computes only
when `received_mask == expected_source_mask` (all configured contributors
for that payload index), in **ascending source-slot order**, so a result is
reproducible for a fixed tree (float results are order-sensitive;
`combineBuffers()` is explicit about it).

### 3.5 Operators (`ReductionOp.hh`)

Integer: `Sum Prod Min Max BitAnd BitOr BitXor` over `UInt8/16/32/64`,
`Int8/16/32/64`; float: `Sum Prod Min Max` over `Float32/Float64`.

Defined semantics (all unit-tested):

* integer `Sum`/`Prod` wrap through the unsigned counterpart
  (`std::make_unsigned` + `memcpy`) — no C++ UB; `Min`/`Max` are signed,
* float `Sum`/`Prod` propagate quiet NaN if any operand is NaN; `inf`
  follows IEEE arithmetic,
* float `Min`/`Max` are `std::fmin`/`std::fmax` with an explicit signed-zero
  tie-break (`min(-0,+0) = -0`, `max(-0,+0) = +0`) so the result does not
  depend on libm,
* `opSupportsType()` rejects bitwise ops on float types (the config check
  refuses such an operation rather than silently doing something).

### 3.6 Result emission

Results are emitted only from `ReadyToEmit`/`Emitting`, one payload flit per
grant, each allocating its own out-VC **when it is ready** (not while
waiting). The result flit carries `ReductionPacketMeta{is_result=true}` +
`ReductionFlitMeta{flit_index, valid_bytes, payload[32]}`, is stamped
`InNetKind::Reduction` while in the router, and is sent out the parent port
(root: the Local port) through the unified arbiter. The context is released
as soon as the last result flit has been committed to the switch — it is not
held for downstream free-VC credit.

## 4. Unified output-port arbitration

One arbiter per output port, at most **one grant per port per cycle**, over
three request classes:

1. normal flits (`SwitchAllocator::arbitrate_inports` requests),
2. multicast branch sends (`MulticastUnit::collectRequests`),
3. reduction result sends (`ReductionUnit::collectRequests`).

Class arbitration is round-robin per port (`m_internal_rr[port] % 3`: normal-
first / multicast-first / reduction-first, rotated each cycle) and internally
round-robin over the eligible requesters (inport for normal, branch for
multicast, context for reduction). A normal request is only granted while the
ordinary switch slot is free (one flit per output port per cycle; there are no
extra tap-copy slots any more).

Eligibility for an internal request requires a valid flit, VC ownership
(already allocated by the unit or allocatable now), downstream credit, and
OutputUnit acceptance. The grant/send/commit split of the spec is realised as
follows: `collectRequests()` only *offers* a request; `grantInternal()`
re-checks eligibility and calls `commit()`, which performs
`select_free_vc`/`decrement_credit`/`grant_switch`/`advance_stage(ST_)` in one
step. `commit()` returns `nullptr` on a failed re-check and the request is
dropped **without** advancing the read pointer, the refcount or the
round-robin state — so “granted but not sent” never commits. In this
synchronous call chain Grant == Send == Commit; the separation is explicit in
the code so a future pipelined arbiter cannot silently lose the distinction.

The OutputUnit remains the owner of out-VC state and credits; no unit touches
out-VC state directly.

## 5. Configuration reference

| option | default | meaning |
|---|---|---|
| `--enable-multicast` | off | enable the fork-buffer engine |
| `--multicast-buffer-capacity` | 128 | shared fork buffer entries |
| `--multicast-max-packet-flits` | 32 | hard max packet length (flits) |
| `--multicast-max-flows` | 16 | concurrent flows |
| `--multicast-max-packets` | 32 | concurrent packet contexts |
| `--multicast-max-branches` | 32 | table-wide resident branch descriptors (not per packet) |
| `--multicast-flow-buffer-quota` | 0 | per-flow quota (0 = whole buffer) |
| `--multicast-max-outstanding-flits` | 0 | per-packet cap `length*branches` (0 = unlimited) |
| `--multicast-buffer-read-ports` | 1 | reserved for v2; v1 = 1 flit/branch/cycle |
| `--multicast-admission-policy` | full_packet | v1 supports `full_packet` only (fatal otherwise) |
| `--enable-reduction` | off | enable the reduction engine |
| `--reduction-max-contexts` | 8 | concurrent operations |
| `--reduction-operand-buffer-bytes` | 4096 | operand + result buffer bytes |
| `--reduction-max-packet-flits` | 32 | payload flits per operation |
| `--reduction-max-contributors` | 8 | source slots per tree node |
| `--reduction-tree-config` | "" | tree records, see §3.1 |
| `--reduction-enable-local-contributor` | off | allow `local=1` nodes |

Fan-out realization (driver level): engine off → driver default
`--trace-fanout-reinject` auto-on; engine on → reinject forced off. Tap
default `copybuf` (depth 32); `branch` requires the engine.

Additional fatal checks: `--enable-multicast` requires
`--vcs-per-vnet >= 2` (a branch must own an out-VC of its vnet instead of
sharing the primary stream's only one; there are no VC classes any more).
`--allow-unsafe-vcs1` (a driver flag, hidden from `--help`; sets the
`allow_unsafe_vcs1` Garnet param) bypasses that gate for deadlock analysis at
`vcs_per_vnet=1` — see §6.1 for the measured result; never use it for
reference numbers. Also fatal: `--enable-multicast` together with
`--trace-fanout-reinject`; a plan with a fan-out when NEITHER is set (§9.2);
and `--trace-tap-copy-mode=branch` without `--enable-multicast`.

## 6. Deadlock analysis

Resource graph per flit: input VC → shared fork buffer entry → branch →
output VC → downstream input VC. The additions do not create a new cycle
*inside* the router:

* input VC → fork buffer is strictly downstream (credit returned at store,
  never after branch progress), so it cannot depend on the branch side;
* the fork buffer is not a shared resource between packets that could be held
  while waiting for a downstream VC: a branch only *waits* on a resource it
  does not yet own (free out-VC / credit), and it never holds an out-VC while
  waiting for another one — one branch, one VC, allocated at send time;
* reduction results use the same out-VC/credit path and release their operand
  reservation only after the result is committed, so they cannot hold operand
  space while waiting for output resources beyond their own emission.

System-level hazards and how they are handled:

* **HOL on the input VC** (multicast head refused): the VC stalls, which can
  block other flows sharing it. Mitigation implemented: the refusal is
  local to one `(inport, vc)` and the router re-schedules every cycle; the
  spec's escape-VC/VNet-isolation options are not needed for the measured
  traces (admission failures were 0 on all four windows).
* **Output-VC/credit dependency**: the arbiter grants at most one request per
  port per cycle across the three classes and never grants a request that
  cannot immediately consume credit; the normal class is not starved (the
  class order rotates, and a cycle with no normal grant still feeds the
  starvation probe).
* **Per-tree rank ordering** (`parent.rank < child.rank`) is validated, but
  as the spec states it is *only* a single-tree acyclicity argument — not a
  whole-NoC proof. The four trace windows and the synthetic smoke runs show
  no deadlock; that is evidence, not proof. A general proof would need the
  escape-VC / dedicated-VNet construction listed in the spec.

### 6.1 `vcs_per_vnet=1` — measured once, still gated

There are **no VC classes** in the current build: a branch allocates a plain
free out-VC of its vnet (`OutputUnit::select_free_vc(vnet)`) and trace
injection is unconstrained (`NetworkInterface::calculateVC`). What remains at
`vcs_per_vnet=1` is a pure hold-and-wait shape: a LOCAL tap branch may hold
the vnet's only Local out-VC until its TAIL while the ordinary EJECT of the
same vnet needs that very VC. `--enable-multicast` therefore requires
`vcs_per_vnet >= 2`; `--allow-unsafe-vcs1` bypasses the Router-constructor
gate (one warning per run) for deadlock analysis only.

The experiment below was run **before** the copy-leg removal, when row/col
classes still existed and serial mode stamped every leg `cls=-1`; it is kept
as evidence that the four windows do not close a cycle at vcs=1, not as a
proof. (The old class-offset aliasing argument — `cls=1` mapping onto the
next vnet's VC — is obsolete because classes and the `even vcs_per_vnet`
requirement are gone.)

| window | engine off | copybuf + multicast | branch + multicast |
|---|---|---|---|
| s1-layer-a | 2 757 000 | 2 720 000 | 2 870 000 |
| s1-layer-b | 2 349 000 | 2 318 000 | 2 421 000 |
| s4-layer-a | 8 098 000 | 8 202 000 | 8 516 000 |
| s4-layer-b | 7 553 000 | 7 503 000 | 7 838 000 |

All eight multicast runs finished their window ("trace replay complete", no
`Possible network deadlock in vnet ...` panic at the 50 000-cycle threshold),
`reconcile_event_log.py` A–F PASS and per-link flits EXACT (13 633 / 11 920 /
47 636 / 42 904). Contention was measurable but never closed a cycle: 0
admission failures and 0 abandoned branches on every run; branch out-VC waits
/ credit stalls were 1472 / 420 (s1-layer-a) and 3057 / 3365 (s4-layer-a) in
branch mode, 89 / 15 (s4-layer-a) in copybuf mode.

So **no deadlock was observed at `vcs_per_vnet=1`**; the gate stays because
the LOCAL-branch-vs-EJECT hold-and-wait loop is real and this window set is
evidence, not a proof. `--allow-unsafe-vcs1` is for deadlock analysis and
experiments only, never for reference numbers.

## 7. Statistics

Per router, registered only when the corresponding engine is enabled (so a
both-off run has no extra stats and `stats.txt` is unchanged):

Multicast: `multicast_packets_received|admitted|completed`,
`multicast_admission_failures`, `multicast_admission_stall_cycles`,
`multicast_buffer_stall_cycles`, `multicast_buffer_high_watermark`,
`multicast_buffer_occupancy_avg`, `multicast_buffer_refcount_updates`,
`multicast_active_flows|packets|branches`, `multicast_branch_stall_cycles`,
`multicast_branch_flits_sent`, `multicast_branch_output_vc_wait_cycles`,
`multicast_branch_credit_stall_cycles`.

Reduction: `reduction_operations_received|completed`,
`reduction_compute_count`, `reduction_context_occupancy_avg`,
`reduction_context_stall_cycles`, `reduction_contributor_wait_cycles`,
`reduction_operand_buffer_occupancy|reserved`,
`reduction_output_flits`, `reduction_output_vc_wait_cycles`,
`reduction_output_credit_stall_cycles`,
`reduction_operation_errors`, `reduction_duplicate_contributor_errors`.

Arbiter (router level): `out_arb_internal_requests`,
`out_arb_multicast_grants`, `out_arb_reduction_grants`,
`out_arb_internal_stall_cycles`.

## 8. Assertions (always on)

Fork buffer: `used + reserved <= capacity`; `ref_count > 0` on drop and
`<= branch count`; an entry is freed only at `ref_count == 0`; no `store()`
without a reservation; `store()` never overwrites a stored flit;
`releasePacket()` only after every stored entry is free (unused reservations
are returned to the pool, so an aborted packet cannot leak capacity).

Reduction: unique context key; no duplicate contribution to one
(index, slot); index in range; the operator runs only on the full mask;
`takeResult()` only from `READY_TO_EMIT`/`EMITTING`; the emit index only
increases; epoch mismatch never mixes; reservations are all released.

Arbiter: at most one successful send per port per cycle; internal requests
only when the unit is enabled and holds an eligible branch/context; a failed
commit neither advances the read pointer/refcount nor the round-robin state;
credits are consumed exactly once per flit.

## 9. Validation

### 9.1 Host unit tests (no gem5 build needed)

```
g++ -std=c++17 -O2 -I src -o /tmp/t_fork  tests/router_in_network/test_fork_buffer.cc
g++ -std=c++17 -O2 -I src -o /tmp/t_table tests/router_in_network/test_reduction_table.cc
g++ -std=c++17 -O2 -I src -o /tmp/t_op    tests/router_in_network/test_reduction_op.cc
```

All three pass. Coverage:

* fork buffer — M1 (1→2), M4/M5 (buffer < packet refused / == packet
  admitted), M6 (flow quota), M7 (concurrent packets, no partial admission,
  descriptor exhaustion), outstanding cap, refcount lifecycle;
* reduction table — R1 (2→1 SUM), R2/R3 (4 contributors, 2 payload flits,
  out-of-order arrival, duplicate contributor, compute only on the full
  mask), R4 (concurrent ids), R5 (epoch isolation), R8 (whole-operation
  reservation refusal / backpressure, unsupported op/type);
* operators — every integer op per type (incl. wrap at INT32_MAX and
  UINT64_MAX), float NaN/inf/signed-zero rules, the op×type matrix,
  `combineBuffers()` order semantics.

### 9.2 Trace replay (default trace `noc-trace-4x6-xy`, repeat=1)

Command template (engine on shown; omit `--enable-multicast` for the
current-default reinject path):

```
./build/NULL_AIGCIC_NOC/gem5.opt -d <dir> configs/example/aigcic_noc_synth_traffic.py \
  --synthetic=trace --trace-plan=traffic/trace/noc-trace-4x6-xy/<win>/_plan/plan.txt \
  --trace-repeat=1 --sim-cycles=<N> --trace-event-log=<dir>/events.txt [--enable-multicast]
python3 tools/trace_plan/reconcile_event_log.py <dir>/events.txt traffic/trace/noc-trace-4x6-xy/<win>
python3 tools/trace_plan/check_link_flits.py <dir>/stats.txt <dir>/config.ini traffic/trace/noc-trace-4x6-xy/<win>
```

The table is the **engine-on** reference (old driver config: vcs=2,
router_latency=2); it is not the current default. The current default is
engine off + `--trace-fanout-reinject` (eject + tester leg), tap `copybuf`
depth 32; its replay numbers have not been re-taken. A plan with a fan-out
fatals only when both reinject and engine are off.

| window | branch (engine on) | copybuf | reconcile | per-link flits |
|---|---|---|---|---|
| s1-layer-a | 2 131 000 | 2 156 000 | A–F PASS | exact (13633) |
| s1-layer-b | 1 821 000 | 1 819 000 | A–F PASS | exact (11920) |
| s4-layer-a | 6 502 000 | 6 439 000 | A–F PASS | exact (47636) |
| s4-layer-b | 5 928 000 | 5 891 000 | A–F PASS | exact (42904) |

The driver-default tap shape is now **`copybuf`** (depth 32); **`branch`**
is the opt-in engine-on shape: a tap copy is a first-class packet of the
in-router engine (fork buffer → Local out-VC → Local port → NI), so it shows
up in the network stats and in `int_links`/Local-link accounting. `copybuf`
remains available for causality-free tap accounting and for reproducing
no-tap timing bit for bit.

**Router-pipeline alignment (post 125678f75b):** a flit stored into the fork
buffer becomes branch-readable only at `arrival + pipe_stages-1`
(`McPacketState::flit_ready_cycle`, checked in `branchReady()`), and
`InputUnit::inNetPreConsume` schedules the matching router wakeup. This mirrors
exactly the stock input-VC staging (`advance_stage(SA_, clockEdge(
pipe_stages-1))`), so the engine no longer saves 1 cycle per hop; with
`router_latency=1` the check is a no-op. Without it the engine path was a
shortcut around the router pipeline (makespans 2 167k/1 822k/6 431k/5 888k
copybuf vs 2 072k/1 779k/6 318k/5 780k branch — the branch advantage was a
scheduling phase effect, not tap transport).

`check_link_flits.py` rebuilds the static per-link flit count from
`records.csv` as `sum(ceil(bytes / ni_flit_size))` per `(router, next)`,
cross-checks that rebuild against `links.csv` (records + bytes), and then
compares every active link (`int_links<NNN>.network_link.flits` mapped through
`config.ini`'s `src_node`/`dst_node`) one by one. Note the fabric is 4×8 while
the emulated mesh is 4×6: router ids are row-major over the **fabric**
columns, and the 28 inactive-mesh links are ignored.

Multicast stats on s1-layer-a (`--enable-multicast`, branch): 56 packets
received/admitted/completed, 152 branch flits sent, 152 refcount updates, peak
buffer occupancy 4, 13 cycles of branch out-VC wait, 0 admission failures.
s4-layer-a: 184 packets admitted, 552 branch flits, 68 credit-stall cycles,
0 failures/abandonments.

### 9.3 Tap copies as a multicast branch (`--trace-tap-copy-mode=branch`)

With `--enable-multicast` the tap copy can ride the multicast engine instead of
the copy buffer. `TraceReplay::deliverLocalTap` already puts a Local `CopyInfo`
into `HookResult.copies` whenever copybuf is off, so **no new datapath was
needed**: the branch mode is (a) a driver/network gate that makes the shape
explicit and safe, and (b) an abandonment policy so a stuck tap cannot pin the
fork buffer forever.

* **Shape.** The copy is one extra branch of the tapped packet, sharing the
  fork buffer with the in-network legs and then sent as a real multi-flit
  packet through the **Local output port** — own out-VC (class `-1`), credit,
  unified output arbitration. Nothing is cloned at hook time and there is no
  per-input-port FIFO. Tap legs are byte-identical in count to copybuf
  (`trace_tap_local_delivered` 1067/830/2086/1849, 259 056/222 176/794 304/
  646 784 bytes on the four windows).
* **Gates** (all fatal at config time): requires `--trace-tap-real` and
  `--enable-multicast`; the only tap shapes are `copybuf` and `branch`
  (`perflit`/`packet`/`--trace-tap-bw` were removed with the copy legs). A
  branch holds the Local out-VC for the whole copy, and `--enable-multicast`
  itself requires `vcs_per_vnet >= 2`.
* **Abandonment** (`--multicast-tap-abandon-cycles`, **default 0 = never
  abandon**, i.e. the tap copy is lossless; `N>0` opts into the only lossy
  path): only **LOCAL** branches are abandonable, and only **before they put a
  single flit on the wire** (`br.outvc < 0`, blocked waiting for a Local
  out-VC).
  After that many blocked cycles the branch drops its reference on every flit
  it will never send (entries are freed when the last reference goes away, so
  the primary/in-network legs are unaffected), is marked `tail_sent`, and the
  packet is released once all branches are done. Counted in
  `multicast_tap_branch_abandoned` / `multicast_tap_flits_dropped`; flits that
  had not arrived yet are stored with `ref_count` = live branches, i.e. the
  abandoned branch is excluded at store time.
  * A branch that already owns an out-VC is **never** abandoned. Garnet's out-VC
    is released only by the downstream free-signal of a **TAIL** flit; a
    truncated packet would either leak the VC forever (our side stays
    `ACTIVE_`) or — if forced `IDLE_` locally — hand the downstream input VC to
    a new packet while its state is still taken. Such a branch just waits for
    credit like an ordinary Garnet packet; the wait is bounded by downstream
    liveness (the NI credits non-TAIL flits immediately, so only the TAIL can
    wedge, and it wedges on both sides symmetrically).
  * Measured on s4-layer-a with a threshold of 8: 12 branches abandoned (all
    pre-head; the `assert(br.outvc < 0 && br.read_index == 0)` in
    `abandonBranch()` proves it), 81 flits dropped, all 793 packets completed,
    reconcile A–F PASS, makespan 6 829 000 (vs 6 847 000 without abandonment).
* **Slot recycling.** Because a freed fork-buffer entry can be reused for a
  *later flit of the same packet* (reservation guarantees space, not residency),
  `dropRef()` clears the packet's `flit → slot` mapping together with the
  entry, and so does the unit's `slot_of_flit[]`. Without that, a branch's
  `dropRef` can hit a recycled entry and corrupt another flit's refcount
  (this was the first crash of the branch mode: the fork-buffer assert
  `idx < 0 || !m_entries[idx].valid` in `releasePacket`).

Comparison, `--enable-multicast` in both columns, identical plan/repeat and
`--sim-cycles`, all four windows validated (reconcile A–F PASS, per-link flits
EXACT — tap copies travel the Local **ext** link, so `int_links` are unaffected):

| window | copybuf | branch | branch vs copybuf |
|---|---|---|---|
| s1-layer-a | 2 156 000 | 2 131 000 | −1.2% |
| s1-layer-b | 1 819 000 | 1 821 000 | +0.1% |
| s4-layer-a | 6 439 000 | 6 502 000 | +1.0% |
| s4-layer-b | 5 891 000 | 5 927 000 | +0.6% |

With the pipeline aligned the two shapes are within ±1.2% of each other: what
remains is the actual tap transport — a branch copy holds a Local out-VC and
serialises on the Local port, while a copybuf copy drains a parallel FIFO
without touching the port. `branch` is the faithful shape (the copy is real
network traffic, visible to the NI and to every stat), `copybuf` the cheaper
one. The engine is never the bottleneck: 0 admission failures, 0 abandonments
at the default 0 (never), peak per-router buffer occupancy 2/2/5/5.

The old both-off reference is gone from this build: a plan with a fan-out
and BOTH fan-out paths off (engine off + `--no-trace-fanout-reinject`) makes
TraceReplay fatal at load. The disabled router path is still stock — a
synthetic run with both engines off injects the same 434 flits and registers
no `multicast_*`/`reduction_*` stats.

## 10. Limitations / follow-ups

1. **The trace-replay producer is wired (branch `trace-reduce-producer`).**
   The merge point of the default plan now feeds the engine: the input unit
   at the merge-owner router recognises a merge-member burst, stamps it with
   `ReductionPacketMeta` (tree = owner router, `reduction_id` = continuation
   trace id, per-operation `num_contributors`/`source_slot`) plus
   `ReductionFlitMeta`, and contributes it instead of ejecting it. The root
   emits the combined stream as the continuation, on the plan's single
   next hop (`red_result_route`), so per-link flit counts stay exact. Ops
   with pending `afters` are gated (`result_gated` + `releaseResult`).
   `--reduction-tree-from-plan` derives one root entry per merge-owner
   router (`children=*`, every non-Local input), so 2- and 3-member merges
   share a tree. The result realization is logged as `RELAY act=REDUCE`.
   Payload bytes are structural: Ruby flits carry no data payload, so the
   producer stamps zero-filled 32 B words and the engine combines those —
   the timing/topology is modelled, the arithmetic is not. A protocol-level
   collective (real payloads) remains follow-up work.
2. `multicast_buffer_read_ports` is reserved (v1 reads one flit per branch per
   cycle; the arbiter already serialises to one grant per port per cycle).
3. `multicast_admission_policy` only supports `full_packet` (fatal otherwise).
4. Flow quota is static per router (no dynamic borrowing): the spec allows
   v1 to do this.
5. Reduction result re-enters the local endpoint as an ordinary flit carrying
   the contributor's template message; a protocol-side consumer (and the
   message de-duplication it implies) is follow-up work.
6. Long stress runs are not a formal deadlock proof (§6).
7. `--multicast-tap-abandon-cycles` is the only lossy path: an abandoned tap
   copy loses its remaining flits (counted) instead of back-pressuring the
   primary stream. Abandonment applies to LOCAL branches only — in-network
   branches are never dropped, so a trace stream's fan-out is always complete.

## 11. Legacy replication removal (serial/parallel, perflit, packet, tap-bw)

The pre-engine `TraceVc` replication is gone. Two mutually exclusive fan-out
paths remain: the default eject + owning-tester re-inject, and the opt-in
`MulticastUnit` fork engine. Removed:

* `TraceReplay` classes (`cls_row`/`cls_col` mapping) and every
  `HookResult.copies` consumer in the allocator — `hr.copies` now only
  carries engine branches (in-network legs + the optional Local tap branch).
* `InputUnit::TraceVc` copy state (`copies`, `copy_pos`, `primary_sent`,
  `replicating`, `nextLeg()`, `flitDone()`); a trace VC now records only
  `{rec, dest, flits}` for the arriving burst.
* `SwitchAllocator`: `PortRequest.leg`, `legOutport()`/`legOutvc()`,
  `grantLeg(...)`, the multi-leg (parallel) request set, the tap-bw slot
  logic and the perflit/primary retry counters. `arbitrate_outports()` grants
  one normal flit per port per cycle plus, through the unified arbiter, one
  internal (multicast/reduction) request; `grant()` is the stock path.
* `CrossbarSwitch` multi-copy drain (`maxCopiesPerInport()`), `NetworkLink`
  tap bandwidth (`setTapBandwidth`, `--trace-tap-bw`), `NetworkInterface`
  widened tap door / `noteNiAdmits`, `flit::set_tap_copy()`, the
  `GarnetNetwork` tap-bw/note* hooks, and the `perflit`/`packet` tap shapes.
* `NetworkInterface::calculateVC` no longer restricts trace injection to
  even VC offsets (there are no classes to keep apart), which is why the
  reference makespans improved by 2.4–6.5 % versus the copy-leg build.

Tap delivery is exactly two shapes: `copybuf` (driver default, depth 32) and
`branch` (opt-in, requires `--enable-multicast`). A plan containing a fan-out
needs EITHER `--enable-multicast` OR `--trace-fanout-reinject` (driver
default when the engine is off); only a run with both off must use a
fan-out-free plan. The old copy-leg multicast-off table is historical.
