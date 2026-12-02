# Trace Replay Implementation Spec — `noc-trace-4x6-xy` → gem5 NULL_AIGCIC_NOC

> **Document status**: this file is the **single authoritative implementation
> spec for the four windows of `noc-trace-4x6-xy/`** (the row-then-col trace).
> The historical window set `noc-trace-4x6/` (col-first) continues to be
> described by `../noc-trace-4x6/trace-replay-spec.md`; both share the same
> engine implementation. In case of conflict: **this file takes precedence for
> the `-xy` windows**.
>
> **Master premise (hard condition, must not be relaxed)**: all traffic in
> these windows satisfies a **global row-then-col (XY dimension) ordering** —
> every in-network run turns at most once, and the turn can only be
> **row→col**; there are no col→row turns and no same-axis U-turns. This
> premise is enforced by the compiler's F17 gate (`--require-xy` defaults to
> `on`; any violation is a **plan compilation failure**).
>
> This document was finalized from the 2025-11-07 discussion; implementers
> must follow it strictly — any deviation requires prior user approval and a
> write-back into this file. Where this document and the code disagree, this
> document wins.

---

## 0. Change control

**Frozen decisions (F):** F1, F2, F4b, F5, F6, F7, F8, F9, F15, F16, F17
(see §4), plus the section-local **X1–X3** below.
**Retired / not enabled in these windows:** F3, F4 (rules a/b, superseded by
[A3] after-only), F10 (dateline two VC classes — not needed here, see X2).
**Under evaluation, not approved:** in-router temp buffer (multicast
replication / reduce staging), see §11 of this file; do not implement based
on it.

Where the spec is silent: take the minimal additional change consistent with
the frozen design in `AGENTS.md`; if still uncertain, **stop and ask the
user**.

---

## 1. Scope and goals

1. Replay the four windows of this directory — `s1-layer-a` / `s1-layer-b` /
   `s4-layer-a` / `s4-layer-b` — on the 4×6 active mesh (4×8 fabric,
   `--num-active-columns=6 --num-active-rows=4`).
2. **Hop-by-hop relaying**: one trace record = one hop between adjacent
   routers; multicast/reduction trees are already baked into the hop-by-hop
   records — gem5 performs **no** in-network replication and no reduction
   arithmetic (`joins`/`@next` are annotations only).
3. **Fidelity criterion**: per-link byte/record counts on inter-router links
   must match `links.csv` **exactly, entry by entry** (compiler-enforced
   EXACT reconciliation).
4. **Closed loop**: record execution is driven by real network events
   (arrival completion) — no pre-scheduling, no calibrated delays.
5. **Zero responses**: every transfer is a write request `RELAY_PUTX`; the
   dir silently pops.
6. No behavior change to the existing modes (`uniform_random`/`table`);
   all trace-mode parameters are gated.

---

## 2. Trace facts (measured on these windows, all four at repeat=1)

| Fact | s1-a | s1-b | s4-a | s4-b | Purpose |
|---|---|---|---|---|---|
| records / messages | 4261 / 842 | 3482 / 654 | 10196 / 1652 | 9417 / 1464 | — |
| record types allreduce / multicast / reduce / unicast | 12/1842/1356/1051 | — | 24/3463/5100/1609 | — | — |
| hops per message min/median/max | 1/3/23 | 1/3/23 | 1/3/23 | 1/3/23 | tree depth is bounded |
| **duplicate same-msg same-link streams (dual-stream redundancy)** | **0** | **0** | **0** | **0** | multicast is a single stream expanded hop by hop; no in-network 1→k replication needed |
| **turn histogram** | E→S/E→N/W→S/W→N = 505; col→row = 0; U-turn = 0 | 470; 0; 0 | 1636; 0; 0 | 1601; 0; 0 | basis of X1/F17 |
| two-phase allreduce join edges (hop reverses direction) | 2 | 2 | 4 | 4 | F16 downgrades them to full-delivery edges |
| fork legs hitting the same output port | **0 groups** (119 forks) | **0 groups** (95) | **0 groups** (251) | **0 groups** (227) | multicast needs no multi-VC |
| **single-class channel dependency graph (single-class CDG)** | **0 cycles** (76 nodes / 111 edges) | 0 cycles | 0 cycles (76/111) | 0 cycles | **X2: one VC ⇒ deadlock-free** |
| dateline class (cross-check only, max) | 1 (112 nodes / 134 edges, 0 cycles) | 1 | 1 | 1 | not used at runtime (see X2) |
| merge group sizes {2: n, 3: m} | {68, 56} | {68, 56} | {272, 224} | {272, 224} | release group sizes bounded |
| run length (records) histogram, top | 1:1315, 2:1175, 3:980, 4:581 … 8:11 | — | 1:3090, 2:2902, 3:2503 … | — | in-network runs are short |

**Router numbering**: `r<row>c<col>` → fabric id = `row×8 + col`
(FABRIC_COLS=8); tester i ↔ L1 i ↔ router i; testers 24–31 (idle routers)
carry no records.
**Addresses** (mpu52): the relay destination = the base of the target
router's 4GiB dir window, `(col<<2 | row) << 32`, with the block offset
carrying the rec index; the dir silently discards.

---

## 3. Semantic model (provider clarification + four-window audit, [A3] after-only)

1. **`after` carries all dependencies (data + synchronization) and the
   dependency graph is acyclic; records are issued by `after` alone — `seq`
   is not a constraint.** `seq` is only a per-router record of issue order;
   among records that become ready simultaneously, NoC arbitration decides.
2. **Edge classification (per edge, F16)**: let `rec` be the dependent
   (child) record and `ref` a record referenced in its `after`:
   - **Pipeline edge**: `ref.msg == rec.msg && ref.next == rec.router`
     **and the two hops do not reverse direction** — data is forwarded as
     soon as it arrives at this router (head-level, cut-through);
   - **Full-delivery edge**: everything else (including sync edges and the
     two-phase allreduce join edges) — the referenced record's burst must
     **completely arrive at its next router** (`ARRIVAL_DONE`) before the
     dependency is released.
3. **fwd**: forwarding is done only by routers (unicast turns, multicast
   forks, allreduce return legs); it never passes through the PE.
4. **reduce / reduce-root**: the router adds the upstream partial sum to the
   local partial sum and sends the result directly; the upstream sum never
   passes through the PE. `joins` lists the cores contributing a partial sum
   at this hop (`@next` = contributed at the next hop). The first hop of a
   tree carries only the local contribution (no pipeline edge).
5. **send**: the local PE injects a new message (therefore `send` **must
   not** reference an upstream stream of the same msg).
6. **No PE-relay hop inside a message**; a message may have **multiple
   heads** (source-level forks) — in the trace these are already two records
   with no upstream; replay treats them as ordinary T/R records and **does
   not insert an eject in mid-message**.

**Audit refinements (two corrections to the literal wording, both
data-backed):**

- **Delivery point ≠ this PE**: the landing point of a cross-message `after`
  edge can be this PE, a **join router** (`@next`), or **anywhere at all**
  (pure sync edges — the referenced message never even reaches this router).
  A literal "deliver into this PE" implementation would **deadlock**; this
  implementation uniformly uses "the referenced record's ARRIVAL_DONE" as
  the gate.
- **Source-level forks = the PE emits multiple streams** (s1-a 157 /
  s4-a 256 messages have two heads, all ≤2 streams).

---

## 4. Execution model (frozen rules)

- **F1 hop-by-hop in-network relaying**: kind-F records are handled by the
  arrival hook in the arriving router's InputUnit **before route computation
  (RC)**; pure-chain relays rewrite the dst at **head-flit arrival**
  (cut-through), and body/tail flits follow the input VC. A source router
  passes its own freshly injected stream straight through (the NI already
  stamped `rec.next`).
- **F2 completion definition (the only one)**: `ARRIVAL_DONE` = the rec's
  burst has fully arrived (counted flit by flit, tail flit arrival) in the
  InputUnit of its `next` router. Sequencer-local completion, the last flit
  leaving the local NI, or end-to-end message delivery are **not**
  completion events.
- **F4b egress rule**: READY (T/R rec) egress condition = every external
  `after` edge of the rec has been released (full-delivery / sync edges →
  the referenced record's ARRIVAL_DONE). The injection order among ready
  records is decided by NoC arbitration; no extra serialization is
  introduced.
- **F5 rule c**: merge points **do not get** the same-msg pipeline
  exemption — a multi-member group must wait until **all member bursts have
  fully arrived** and its carried-over external afters have cleared; the
  continuation fires **exactly once**.
  **In `-xy`, merge points occur only on reduce/allreduce (trace fact).**
- **F6 head-rewrite permission**: only "single-member group + external
  afters cleared + **the hop is in-network rewritable**" (X1). Member
  streams of single-member groups that still have external dependencies, and
  of multi-member groups, must never be head-rewritten.
- **F7 tap**: arriving router ∈ msg dst → virtual delivery (scheduler
  `tapDelivered` + counting); no local-port flit is sent.
- **F8 branch**: one arrival triggering k>1 continuations → **one**
  continuation is a head rewrite (prefer straight; if none, take the
  row→col leg); the remaining continuations become `relayLeg`s injected by
  the owner tester.
- **F9 all transfers are write requests**:
  `CoherenceRequestType:RELAY_PUTX` (data class, `DataLength=rec.bytes`).
  The L1 forwards on vnet0 and **completes locally** (no outstanding, no
  TBE); the dir **silently pops**.
- **F15 after-only semantics (frozen)**: egress is decided solely by
  external `after` edges; `seq` is not a semantic constraint; messages may
  have multiple heads; waiting gates apply per edge per record — per-message
  or in-flight-group level extra gates are forbidden.
- **F16 edge classification rule (frozen)**: see §3.2. The compiler checks
  statically: all `ups` of F recs are pipeline edges, and `send` has no
  pipeline edges; violation = fatal.
- **F17 global XY-dimension-order check (frozen, `--require-xy` defaults to
  `on`)**: the compiler validates every in-network run edge by edge,
  allowing only **straight** segments and a **single row→col turn**;
  **col→row and same-axis reversals (U-turns) are always fatal (plan
  compilation fails)**. The only exemption: the root join edges of two-phase
  allreduce (`child.pkind=="R" && child.role=="fwd" &&
  child.mkind=="allreduce"`).
  Report line: `XY ordering: ENFORCED -- <row->col turns>, <join edges>,
  <violations>`.

### Window-local frozen items

- **X1 in-network rewritable directions**: `straight ∨ single row→col
  turn`; col→row and U-turns are **never rewritten in-network**.
  The predicate `TraceReplay::turn_allowed(dr, dc, cr, cc2)` uses the delta
  convention **`dc != 0` = row segment (E/W)**, **`dr != 0` = col segment
  (N/S)**; the decision table:

  | arriving hop → continuing hop | in-network rewrite |
  |---|---|
  | straight (same delta) | ✅ |
  | row→col (E/W → N/S, all four direction combinations) | ✅ |
  | col→row (N/S → E/W) | ❌ EJECT fallback (F17 guarantees valid plans never hit this) |
  | same-axis reversal (N→S / E→W) | ❌ EJECT fallback |
  | diagonal hop (non-adjacent) | ❌ panic (illegal plan) |

- **X2 deadlock argument (the core property of these windows)**: because of
  the global row-then-col order, channel dependencies flow only one way,
  from row channels to col channels; garnet's E/W and N/S are **physically
  disjoint directed links**, so the **single-class CDG is acyclic (measured
  76 nodes / 111 edges, 0 cycles, consistent across all four windows)**.
  ⇒ **`vcs_per_vnet = 1` is deadlock-free, and the VC-class (dateline)
  mechanism is unnecessary in these windows**: the runtime hook always sets
  `cls = -1` (unconstrained), and NI injection no longer forces a class-0
  starting point. The compiler still computes dateline classes (0/1) as a
  **cross-check**, but the runtime does not use them; a new trace must
  re-run the **single-class CDG check** (must be 0 cycles) and F17.

- **X3 waiting location for merge/after-hold**: during the wait, **no
  channel is held** (EJECT into the local dir, which silently pops), so the
  credit-deadlock surface is zero; continuations are re-injected by the
  owner tester as fresh packets. Cost per merge/after-hold point = +2 local
  port crossings + 1 dir pop (not counted in the links.csv criterion).

---

## 5. Mechanism details

### 5.1 Hold groups (HoldGroup)

Every F rec forms a hold group: `group_size = |ups| + |abs|`,
state = `{arrivals_remaining, afters_ok, fired}`.

**Single-member group (group_size == 1; pure-chain relay or after-hold):**
```
head arrives → external afters cleared AND the hop is in-network rewritable (X1)?
  yes → REWRITE: rewrite dst/identity to the continuation rec (pure chains take this path)
  no  → EJECT: the stream ejects into the local dir (dir silently pops), holding no channel;
        that burst's full arrival (ARRIVAL_DONE) counts into the group, external afters clear
        (aftersCleared) → maybeFire → exactly one relayLeg → owner tester re-injects
        the continuation stream
```

**Multi-member group (merge, group_size > 1; all of them are
reduce/allreduce in these windows):**
```
each member stream's head arrives → always EJECT (never head-rewrite);
that member burst fully arrives → arrivals_remaining--
arrivals_remaining == 0 AND afters_ok AND !fired
  → fired = true (once) → relayLeg → owner tester re-injects exactly one continuation stream
absorber legs (abs) also EJECT and count, but their streams are drained (no continuation)
```
In these windows `abs` is always 0 (no merge members hidden inside passed-through reductions).

### 5.2 Hook behavior table (InputUnit head flit, before RC)

| Condition (hook's view) | Action |
|---|---|
| rec.owner == this router | source pass-through (identity/destination already correct) |
| rec.next != this router | panic (identity/routing bug) |
| no continuation (conts empty) | terminal: route normally and eject into the local dir, dir silently pops |
| single-member group & afters_ok & straight or row→col | **REWRITE** (X1) |
| single-member group & afters_ok & col→row / U-turn | bend fallback EJECT (F17 guarantees this never happens) |
| single-member group & afters not cleared | EJECT → leg path |
| multi-member group member | always EJECT → leg path (F5) |
| branch (k>1 continuations) | one leg (straight first, else row→col) REWRITE; the rest are sent as relayLeg by the scheduler |

Hot path = lookup by `trace_id` + counters; no cross-object synchronous calls.

### 5.3 Tester state machine (one per router, handling only its own T/R recs)

```
WAIT ──(AFTER_SATISFIED: all external afters released, F4b)──► READY
READY ──(port can send; no extra serialization of any kind)──► FLIGHT (send RELAY_PUTX, L1 completes locally)
FLIGHT ──(own ARRIVAL_DONE → SELF_DONE)──► DONE
```
- The canonical mode has **no seq discipline and no in-flight group
  bookkeeping**; when multiple records of the same router are ready in the
  same cycle, ordering them by plan `seq` is for **determinism only** — it
  is not a wait condition.
- The diagnostic mode `--trace-discipline=burst-group` (default off) keeps
  the old rules a/b; it exists only for comparison experiments (attributing
  their cost) and **must not be the default**.
- Dynamic leg queue (`m_trace_legs`): continuation/branch legs from the
  scheduler's `relayLeg` are injected directly, blocked by no discipline;
  on port rejection the head is kept and legs stay in order.
- On window repeat, reset (reload pending0, state back to WAIT).

### 5.4 Scheduler event protocol (TraceScheduler, the single state authority)

```
in:  ARRIVAL_DONE(tid)            // from the receiving router's hook (burst fully arrived)
     [internal] aftersCleared(cont) // external after set fully cleared (driven by the scheduler's own counters)
out: traceAfterSatisfied(rec)     // → owner tester: all external afters cleared (WAIT→READY)
     traceSelfDone(rec)           // → owner tester: send completed (FLIGHT→DONE)
     traceInjectLeg(tid)          // → owner tester: re-inject a continuation/branch leg
     tapDelivered(tid, bytes)     // virtual tap delivery (statistics)
     WINDOW_DONE(rep)             // every rec ARRIVAL_DONE → next repetition (with gap) / exit
```
Scheduler state = per rec `{external after count, dependent back-edges}`;
zero direct communication between testers; router hooks never call testers
directly.

### 5.5 Component / file-level change list

| Component | Content |
|---|---|
| `tools/trace_plan/compile_trace_plan.py` | plan compiler + single-class/class CDG checks + reconciliation + **F16 edge classification** + **F17 XY ordering (`--require-xy`, default on)** |
| `src/mem/ruby/network/garnet/TraceReplay.{hh,cc}` | plan loading, hold groups, hook behavior table (§5.1/5.2), **`turn_allowed()` (X1)** |
| `src/mem/ruby/network/garnet/InputUnit.cc` etc. | head-flit hook wiring (REWRITE/EJECT/terminal), `RouteInfo::trace_id` carried with the stream |
| `src/mem/ruby/network/garnet/Router.{hh,cc}` | `traceHook` / `traceOutportForNext` (four directions) |
| `src/mem/ruby/protocol/AIGCIC_NOC-*.sm` | `RELAY_PUTX`: L1 forwards on vnet0 + completes locally; dir silently pops |
| `src/mem/ruby/structures/TraceScheduler.*` | the §5.4 protocol |
| `src/cpu/testers/garnet_synthetic_traffic/*` | `TRACE_` mode + §5.3 FSM (`extraData` upper 32 bits = global rec id + 1, lower 32 bits = burst bytes) |
| `configs/example/aigcic_noc_synth_traffic.py` | `--synthetic=trace --trace-plan=<dir>/_plan/plan.txt --trace-repeat --inter-layer-cycles --trace-event-log` |

---

## 6. Statistics and analysis criteria

**Current driver defaults (working tree, 2025-11-30)**: `vcs_per_vnet=2`,
`router_latency=3`, `ni_out_latency=2`, `buffers_per_data_vc=8`,
`--enable-multicast` OFF + `--trace-fanout-reinject` ON (eject + owning-
tester re-inject), tap `--trace-tap-copy-mode=copybuf`
(`--trace-tap-copybuf-depth=32`). `--enable-multicast` switches the fan-out
to the in-router fork engine and forces reinject off; `branch` taps require
the engine. The baseline tables in §6/§11 were measured under their own
config.ini (the engine-on tables use `router_latency=2`,
`buffers_per_data_vc=4`, `ni_out_latency=1`, tap branch/copybuf) and are
NOT the current driver-default column.

**ni_src door states (trace-mode semantics)**: held recs never exit the
tester door, therefore —

| State | Meaning |
|---|---|
| IDLE | model-mandated silence: WAIT_AFTER (external afters not fully released), or the burst was injected but has not completed arrival |
| XFER | a burst is being injected |
| BUSY | out-VC credit exhausted at the door = **true network backpressure** (saturation probe) |

**TraceReplay counters**: `trace_relay_rewrites / relay_holds /
relay_drains (+flits) / tap_delivered (+bytes) / branch_legs`.

**Baseline for these windows (repeat=1, measured after the XY turn mode
went live)**:

| Statistic | s1-a | s1-b | s4-a |
|---|---|---|---|
| `trace_relay_rewrites` | 2622 | 2069 | 6055 |
| `trace_relay_holds` (EJECT; all are reduce merges) | 355 | 355 | 1418 |
| `trace_relay_drains` | 175 | 175 | 698 |
| `trace_branch_legs` | 149 | 125 | 353 |
| `trace_tap_delivered` | 1067 | 830※ | 2086※ |
| makespan (ticks) | 2 333 000 | 1 983 000 | 6 926 000 |

Event-log cross-validation (`--trace-event-log`): `RELAY act=REWRITE`
2503/1974/5804, `act=EJECT` 355/355/1418, `act=BRANCH` 119/95/251 (**all
with a valid cont**, i.e. there is no fallback EJECT of the "branch with no
rewritable leg" kind); **EJECT for multicast / unicast = 0**.

> ※ Runtime virtual-delivery count; it differs in criterion from the `taps`
> column of the §2 table (number of F records with `tap=1` in the plan,
> 1162/921/2385/2144): the former counts by arrival events, the latter by
> plan annotations. Reconciliation uses §2 as the static criterion and §6
> as the runtime criterion.

**Per-link flit counts**: `system.ruby.network.int_links<N>.network_link.flits`
(link src/dst taken from config.ini's `src_node/dst_node`), for **per-link**
reconciliation against `links.csv` (aggregate criteria are insufficient).

**Runtime assertions (zero tolerance)**: arrived flit count ==
`ceil(bytes/flit_bytes)` (panic at the tail flit); `rec.next != arriving
router` → panic; merge counts clear to exactly zero and the continuation
fires exactly once; pending counts never go negative; a continuation whose
`turn_allowed` is false **must not** enter the REWRITE path.

**Msg-granularity reconciliation**:
`tools/trace_plan/reconcile_event_log.py <events.txt> <window>`:
(A) every rec arrives exactly once; (B) every F rec fires exactly once and
every T/R issues exactly once; (C) causality: start(rec) ≥ gate(dep), with
the gate chosen by edge classification as ARRIVE (pipeline edges are
realized by the hook and are not checked here); (D) after-causality
completeness (seq order not required); (E) per-msg record-set completeness;
(F) per-msg bytes vs the makespan table. PASS only if all ✓.

---

## 7. Implementation order and acceptance gates

1. **Compile the plan**: all four windows with `--require-xy` defaulting
   **on** → must yield `0 violation`, a single-class CDG with 0 cycles, and
   `links.csv + summary.json` **EXACT**.
2. **Negative cases (all must be FATAL, no plan produced)**: inject into
   `records.csv` (a) a `col→row` turn, (b) a column-axis U-turn, (c) a
   row-axis U-turn. Reference implementations:
   `t000230 r0c1→r1c1 then r1c1→r1c2` (col→row),
   `t000230 r1c1→r0c1` (column-axis U-turn),
   `t000011 r0c2→r0c1` (row-axis U-turn).
3. **Build**: `scons build/NULL_AIGCIC_NOC/gem5.opt -j <N>` (zero new warnings).
4. **Smoke test**: `s1-layer-a --trace-repeat=1`; set `--sim-cycles` to ≥10×
   the window estimate as headroom. Acceptance: every rec ARRIVAL_DONE,
   WINDOW_DONE self-terminates, zero assertion trips, no panics.
5. **Reconciliation**: `reconcile_event_log.py` A–F all PASS; per-link flits
   vs `links.csv` with zero per-link differences; ni_src tri-state
   self-consistent with run cycles (idle+xfer+busy = cycles ±1).
6. **Full sweep**: four windows × `--trace-repeat` scan + report (against
   the §6 baseline table).

**Achieved (2025-11-07)**: all four windows compile with 0 violation /
EXACT; s1-a, s1-b, s4-a repeat=1 smoke tests all reach WINDOW_DONE with
zero assertion trips; `reconcile_event_log.py` reports **A–F, all eight
items PASS** for s1-a; multicast EJECT dropped from 200/165/455 in the old
segmented mode to **0**.

---

## 8. Prohibitions

- **Do not relax the XY premise**: never compile windows of this directory
  with `--require-xy=off`; never bypass F17 by switching to a new trace
  (switching traces requires re-running F17 + the single-class CDG check).
- **Never allow col→row or U-turns into in-network rewrite**; the delta
  convention of `turn_allowed` (`dc!=0` = row segment / `dr!=0` = col
  segment) must not be swapped (doing so once caused residual multicast
  EJECTs).
- **Do not enable dateline VC classes in these windows** (X2: single class
  is already deadlock-free; `cls` is always -1).
- Never let held/READY recs leave the tester door early (it would break the
  ni_src IDLE semantics).
- Never introduce write responses, DRAM round trips, or GETX/DATA for trace
  mode.
- Never hand-edit `plan.txt`; never make cross-SimObject synchronous calls
  in the hot path (router wakeup / hooks).
- Never validate with `configs/example/ruby_random_test.py` (incompatible
  with the no-coherence protocol).
- Never change any behavior or existing statistics criterion of the
  `uniform_random`/`table` modes.

---

## 9. Differences from the historical windows (`noc-trace-4x6/`)

| Dimension | `noc-trace-4x6/` (historical) | `noc-trace-4x6-xy/` (this file) |
|---|---|---|
| tree shape | arbitrary (col-first exists) | **global row-then-col** |
| col→row turns | present (306 violations) | **0**, forbidden at compile time |
| duplicate dual-stream links | 15 | **0** |
| turn relaying | EJECT + re-injection (segmented mode) | **in-network REWRITE** (X1) |
| VC classes | required (dateline, 2 classes) | **not needed** (X2: single-class CDG is acyclic) |
| multicast EJECT | 200/165/455 | **0** |
| reduce merges / after-hold | EJECT + re-injection | same ([A1], pending §11 evaluation) |
| compile gate | `--require-xy=off` | `--require-xy=on` (default) |

---

## 10. Command reference

```bash
# Compile the plan (any CDG / reconciliation / F17 failure is fatal)
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s1-layer-a

# Build
scons build/NULL_AIGCIC_NOC/gem5.opt -j <N>

# Smoke / run (canonical mode: after-only + XY turns, no seq / in-flight-group discipline)
./build/NULL_AIGCIC_NOC/gem5.opt -d log/aigcic_noc/trace/xy_s1-layer-a \
    configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=trace \
    --trace-plan=traffic/trace/noc-trace-4x6-xy/s1-layer-a/_plan/plan.txt \
    --trace-repeat=1 --sim-cycles=8000000 \
    --trace-event-log log/aigcic_noc/trace/xy_s1-layer-a/events.txt

# Attribution / reconcile
python3 tools/trace_plan/reconcile_event_log.py \
    log/aigcic_noc/trace/xy_s1-layer-a/events.txt \
    traffic/trace/noc-trace-4x6-xy/s1-layer-a

# Comparison experiment (only for attributing the cost of old rules a/b; must not be the default)
#   append --trace-discipline=burst-group
```

---

## 11. [P] Candidate mechanism evaluation: in-router temp buffer (multicast replication / reduce staging)

> Status (2025-11-30): fan-out replay has **TWO mutually exclusive current
> paths**: (a) the **default** eject + owning-tester re-inject
> (`--trace-fanout-reinject`, auto-on when `--enable-multicast` is off): the
> hook rewrites only the straight/primary continuation and `relayLeg(...)`
> injects every other leg; (b) the **opt-in** in-router fork engine
> (`--enable-multicast`, `MulticastUnit`). Setting both is fatal; a plan
> with a fan-out fatals at load only when neither is set. The legacy copy-leg
> `--trace-mcast-replication={off,serial,parallel}` and the
> `perflit`/`packet`/`--trace-tap-bw` shapes are REMOVED. §11.0–§11.6 are
> historical records. **Reduce staging** remains a discussion draft, not
> implemented; do not write code based on it. Taps: `copybuf` (driver
> default, depth 32) / `branch` (requires engine), see §11.9.

### 11.0 Current eject inventory (after [A3] + XY turn mode, measured on `-xy` windows at repeat=1)

| Scenario | Handling | s1-a | s1-b | s4-a |
|---|---|---|---|---|
| all multicast relays (turns and forks included) | **REWRITE (in-network)** | EJECT = **0** | 0 | 0 |
| unicast turns | **REWRITE (in-network)** | EJECT = 0 | 0 | 0 |
| **merge member streams** (multi-member merge) | **EJECT + tester re-injection** | **304** | 304 | **1216** |
| **after-hold single member** (external afters not cleared when the head arrives) | **EJECT + tester re-injection** | **51** | 51 | **202** |
| branch sibling legs | the arriving stream is not ejected; sibling streams are injected by the tester | legs 149 | 125 | 353 |
| two-phase allreduce root restart (F16 join edges) | no eject; the tester injects the downstream stream | 2 | 2 | 4 |

Conclusion: **the only source of in-message ejects is reduce merges (the
[A1] approximation)**. Multicast/unicast already have zero ejects; the only
remaining non-eject overhead is "sibling legs injected through the local
port".

### 11.1 User proposal (2025-11-07, five points)

1. Each router gets a temp flit buffer on the output-unit side, holding
   multicast sibling-leg copies or reduce staged member streams;
2. A mux connects the crossbar output and the temp buffer into the output
   unit;
3. For multicast multi-leg cases, sibling legs replicate the source flits
   and send them out **synchronously**; the temp buffer only needs to be as
   large as an input VC buffer; if one leg is pending, the source input VC
   is pending too;
4. For reduce, multiple streams arrive asynchronously → once the buffer has
   collected all of them and the outgoing path can send, it issues the
   post-reduce flits (**simulating link behavior only, no actual
   arithmetic**);
5. When the temp buffer cannot send, the mux switches to the crossbar
   output.

### 11.2 Evaluation conclusions (item by item)

| Proposal | Verdict | Points that must be added / corrected |
|---|---|---|
| ① temp buffer on the output side | **feasible, right direction** | must resolve **credit ownership**: gem5 allocates the outvc and deducts credit at SA; if the temp queue does no accounting, that adds an extra credit-unmanaged buffer level and breaks the credit-based deadlock proof. **Recommended approach: do not create a new ownerless queue; instead reserve a few output VCs (a few per port) exclusively for the temp path** — deducting the downstream credit as soon as a flit enters the temp buffer, with the mux only selecting the data path |
| ② mux (crossbar / temp → OutputUnit) | **feasible** | must keep **LT stage and link scheduling unchanged** (otherwise the `per-link flits` reconciliation criterion drifts); temp-side flits must also go through the OutputUnit's link scheduling, never straight onto the link |
| ③ multicast lockstep (synchronous replication, source VC pending with the slowest leg) | **safe for deadlock, costly for performance** | ①**deadlock**: F17 guarantees "row-axis arrival → legs are only row or col; col-axis arrival → legs are only col", so the hold-set can only be `{row}` / `{col}` / `{row,col}` and a col→row edge never appears; and garnet's E/W and N/S are physically disjoint directed links, so opposite directions on the same row share no resources → the dependency graph remains acyclic. Needs a **compile-time assertion** (every fork's legs are same-axis or row→col) + a **runtime assertion** (panic if a col→row leg ever appears). ②**performance**: lockstep head-of-line coupling binds congestion of different dimensions together (mixed-axis legs: `row+col` forks, s1-a **69** / s4-a **81** occurrences) — one slow leg leaves the other's credits/links idle; same-axis double legs (e.g. North+South on the same column) drag each other down the same way |
| ④ reduce staging (collect all → issue, no arithmetic) | **feasible, biggest benefit** | ①**link bytes unchanged** (each member's hop and the continuation hop are already in links.csv; issuing the continuation stream is just `cont.bytes`); ②when member flits enter the merge buffer, their credit should be **returned upstream immediately** (the buffer extends the input VC); ③**pool capacity**: estimate by the peak of concurrent lclock overlap — the busiest router needs **18 432 B = 144 flits = 12 concurrent groups** (r2c1; same for s4-a), next 12 288 B (r2c4/r1c4) — far larger than `buffers_per_data_vc=4`, so it must be parameterized (`--merge-buffer-flits`); ④**CDG graph extension**: the merge buffer is an extra buffering level, so `(member links) → merge buffer → continuation links` must be added to the compiler's class-CDG check; ⑤**new capability**: routers currently do not build packets (only testers/NI do), so issuing a continuation from inside a router requires synthesizing flits (packet id/vnet/route.trace_id/msg_ptr); **alternative**: use the merge buffer purely as a "waiting place" and still let the tester inject after firing (smaller change, equivalent semantics, no packet synthesis needed) |
| ⑤ mux falls back to the crossbar when temp cannot send | **rule must be rewritten** | never "permanently yield when it has data but cannot send" (that starves temp); use **per-cycle work-conserving fair arbitration** (round-robin or per-port independent), where "cannot send for now" only means resource conditions (credit/link) and **must not** include protocol conditions like "waiting for a sibling leg" — otherwise lockstep degenerates into cancellation |

### 11.3 Key correction record (to avoid designing on a wrong premise)

The first evaluation claimed "same-direction double legs (e.g. `col+col`)
land on the same output port, so lockstep needs `vcs_per_vnet ≥ 2`" —
**that judgment was wrong and has been overturned by data**:

- "same-direction" means **the same axis**, not **the same port**. Example
  **m00180** (A14, multicast, 354 B, source r2c2): `t000862` travels west
  along row 2 to r2c0, then the legs are `t000901 r2c0→r1c0` (North port) +
  `t000902 r2c0→r3c0` (South port) — both legs are on the col axis but at
  **different ports**, each with its own outvc/credit, so lockstep can grant
  both simultaneously;
- at one router, one direction leads to exactly one neighbor, so
  "double legs on the same port" is equivalent to "duplicate same-msg
  same-link streams"; the `-xy` trace has **0** duplicate streams, and the
  measured number of same-port conflict groups among forks = **0**
  (all 119 forks of s1-a are on different ports, all 251 of s4-a likewise).
- Therefore **P2 does not need a higher `vcs_per_vnet`**; only the old
  trace's duplicate dual streams (the t001658/t001659 type) would hit the
  same port.

### 11.4 Suggested implementation order (pending approval)

| Phase | Content | Benefit | Risk |
|---|---|---|---|
| **P1** | reduce merge buffer (the only remaining eject source), first with "buffer as a waiting place only; the tester still injects after firing" | eliminates all in-message ejects; saves 2 local-port crossings + 1 dir pop + a tester wakeup | medium: capacity parameter, upstream credit, CDG graph extension |
| **P2** | multicast lockstep temp buffer | only saves the local-port round trip of sibling legs (multicast already has zero ejects) | medium: head-of-line coupling, mux fair arbitration, optional router packet synthesis |
| P3 | real arithmetic (format/precision) or in-network 1→k replication | structural fidelity | very high: requires changing the trace model and the reconciliation criteria |

### 11.5 Questions requiring a decision (must be confirmed before implementation)

1. **credit ownership**: reserved output VCs for the temp buffer
   (recommended) or a separate pool with its own credits?
2. **who issues the reduce continuation**: tester injection (recommended,
   smaller change) or router packet synthesis (more faithful)?
3. **merge pool capacity**: reserve the 144 flits/port peak bound, or take a
   smaller value and accept a throughput ceiling?
4. **mux arbitration**: round-robin / priority / per-port independent?
5. **should P2 be chartered at all**: multicast already has zero ejects;
   only the injection-path latency benefit remains.

### 11.6 Landing record (2025-11-07, HISTORICAL — removed): multicast in-network replication implemented, restricted to same-axis

**Landed form (not temp buffer + mux, but upstream in-place replication)**:

| Component | Change |
|---|---|
| `GarnetNetwork` | `trace_mcast_replication` Param (`off`/`serial`/`parallel`, default `off`) → `traceMcastMode()` 0/1/2 and `maxCopiesPerInport()` (off/serial=1, parallel=4) |
| `TraceReplay` | `HookResult::copies`; `ArrivalEntry::replicate` precomputed in `loadPlan`; **only same-axis fan-outs are replicated**, mixed-axis fan-outs keep the `relayLeg` fallback; stat `trace_mcast_copies`; event log gains `act=COPY cont=<tid>` |
| `InputUnit` | `TraceVc::copies[]` (per-leg outport/dest/net_dest/outvc) + `copy_pos` + `primary_sent`; each leg's outvc is allocated when the head is granted and lives for the whole packet |
| `SwitchAllocator` | request structure changed from the single `m_port_requests` to per-inport `(outport,invc,leg)` lists; SA-I issues 1 or k leg requests per mode (parallel = all-or-nothing pre-check across ports); SA-II arbitrates multiple legs of the same inport independently per outport; new `grantLeg()`; **the input VC is popped only after all legs are sent** |
| `CrossbarSwitch` | per-inport per-cycle pop limit = `maxCopiesPerInport()` |
| `flit` | `clone()` / `clone(MsgPtr)` — every copy must have its own flit object **and its own Message object** (the Message's last-enqueue time is a per-message field; sharing it triggers the `MessageBuffer ... dequeued early` assertion) |

**Key measured conclusion (overturning §11.2's "safe for deadlock"
judgment)**: allowing **cross-dimension** (row+col) fan-outs to replicate
in-router, `s4-layer-a` / `s4-layer-b` **deadlock in both serial and
parallel modes** (`netifs03: possible network deadlock in vnet 0`,
50000-cycle threshold). Cause: one message simultaneously holding row and
column resources → after two-phase reservation this forms a "col waits for
row / row waits for col" cycle, and X2's "row→col one-way" argument covers
only **a single** stream, not one stream spanning both dimensions at once.
**Fix**: in-network replication applies only to **same-axis fan-outs**
(all legs on one axis); mixed-axis fan-outs continue with eject + tester
leg. After the fix, 12/12 runs complete normally.

**Data (four windows, repeat=1)**:

| Window | same-axis forks (in-network replication) | mixed-axis forks (still tester leg) | `trace_mcast_copies` | `branch_legs` off→serial/parallel |
|---|---|---|---|---|
| s1-layer-a | 20 | 99 | 20 | 149 → 129 |
| s1-layer-b | 20 | 75 | 20 | 125 → 105 |
| s4-layer-a | 68 | 183 | 68 | 353 → 285 |
| s4-layer-b | 68 | 159 | 68 | 329 → 261 |

**Acceptance (s4/s1, four windows × 3 modes)**:

- 12/12 runs report `trace replay complete`, no panics/assertions;
- **per-link flits vs `links.csv`: zero differences on all 76 links**
  (totals 13633/11920/47636/42904, identical across all three modes);
- `reconcile_event_log.py` **A–F all PASS (12/12)**;
- the `off` mode is **bit-identical** to the pre-change build
  (`branch_legs`/`relay_*` statistics exactly equal);
- makespan (s1-a 2333k → 2329k/2330k, s4-a 6926k → 6933k/6907k).

**If coverage is to be increased later** (same-axis fan-outs currently
account for only 17%–27%), three candidate routes — all **not chartered**:

1. let **mixed-axis fan-outs replicate too** but give the two dimensions
   independent VCs (dateline classes return) → breaks the current
   `vcs_per_vnet=1` baseline; requires redoing the deadlock argument and
   the baseline;
2. a **whole-stream copy buffer per leg** (the replication point no longer
   couples with the other dimension) → a new buffering level that must be
   included in the CDG graph-extension check, with capacity =
   packet length × leg count (worst case 1536 B/fan-out);
3. keep the status quo (mixed-axis falls back to tester leg).

### 11.7 Denser windows: `s8/s16/s32-layer-{a,b}` (2025-11-18)

Purpose: scale the `s4` window density by an integer factor to get windows
close to saturation for stress-testing and bottleneck attribution. The
windows belong to the default `noc-trace-4x6-xy` family (global row-then-
col); format, semantics and replay rules are exactly §2–§4. The Chinese
spec (`trace-replay-spec.md` §11.7) is the authoritative version.

**Generator** `tools/trace_plan/scale_trace_window.py`:

```
python3 tools/trace_plan/scale_trace_window.py \
    --base traffic/trace/noc-trace-4x6-xy/s4-layer-a \
    --target-s 16 --out traffic/trace/noc-trace-4x6-xy/s16-layer-a
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s16-layer-a
```

`S` comes from the base directory name (`s(\d+)-layer-`) or `--base-s`;
`--target-s` must be an integer multiple (k = target/base). Rules, derived
from the measured s1→s4 per-op scaling:

1. **Replicated ops** (`A16`, `M07`, `M08`, plus the `M05` unicast legs):
   message count ×k, per-hop bytes unchanged; each clone carries the
   **identical** `after` list (same-message deps point at the clone's own
   copy, cross-message deps at copy 0) and the same `lclock`. That matches
   what s1→s4 actually does (A16's 4 copies share one dependency list).
2. **Everything else**: message count unchanged, per-hop bytes ×k.
3. **Fan-out packetization**: a scaled multicast payload above
   `--mcast-max-bytes` (default **2048 B = 16 flits**) is split into
   ⌈bytes/cap⌉ messages with the same destination set, route, deps and
   `joins` (last chunk may be smaller). Unicast/reduce bursts are never
   split — they never enter a fork buffer and §4 sizes them by `DataLength`.
4. Rebuild: per-router `seq` is renumbered 1..N preserving the base order
   (clones immediately after their original); `records.csv` is sorted by
   `(lclock, router, seq)` and `rec` ids are reassigned `t%06d`; deps are
   resolved after sorting; `messages.csv`, `links.csv`, `routers/*.csv`
   and `summary.json` are regenerated and must pass the compiler's EXACT
   reconciliation (§7).

**Windows** (cap = 2048 B):

| window | records | messages | unicast/multicast/reduce/allreduce | link bytes | link flits | tap recs | `lclock_max` | vs s4 |
|---|---|---|---|---|---|---|---|---|
| `s8-layer-a` | 19,168 | 2,912 | 888/1,216/804/4 | 11,419,504 | 94,562 | 4,579 | 392 | ×2 |
| `s16-layer-a` | 36,582 | 5,358 | 1,456/2,326/1,572/4 | 22,839,008 | 188,485 | 8,701 | 392 | ×4 |
| `s32-layer-a` | 71,462 | 10,250 | 2,592/4,546/3,108/4 | 45,678,016 | 376,589 | 16,931 | 392 | ×8 |
| `s8-layer-b` | 18,221 | 2,712 | 752/1,158/798/4 | 10,310,768 | 85,504 | 4,246 | 339 | ×2 |
| `s16-layer-b` | 35,355 | 5,138 | 1,320/2,248/1,566/4 | 20,621,536 | 170,775 | 8,215 | 339 | ×4 |
| `s32-layer-b` | 69,787 | 9,998 | 2,456/4,436/3,102/4 | 41,243,072 | 341,325 | 16,200 | 339 | ×8 |

Link bytes scale exactly ×k; `lclock_max` is unchanged (the dependency
graph is the same, only clones are added). Rule-b injection occupancy
above 100% is the expected effect of density (`r0c5` = 121.0% / 238.3% /
473.0% for s8/s16/s32-a and 135.7% / 268.4% / 534.3% for b).

**Finding (old 64/8 defaults): the usable fork-buffer packet length is far below 32 flits**

`multicast_max_packet_flits = 32` is only the *hard* admission limit (a
longer packet is refused with `BadPacketLength`, never truncated). The
usable limit follows from `multicast_buffer_capacity = 64` plus
`multicast_admission_policy = full_packet`: a packet is reserved
atomically, so only two 23-flit packets fit (46/64) and the third waits
head-of-line in the link without returning credit. At ≥s16 density the
resident packets' remaining flits never arrive, `MulticastUnit::branchReady`
(`br.read_index >= pkt.arrived`) never fires, `releasePacket` never frees
the reservation, and admission fails forever. Signature: the event stream
stops after a few thousand cycles, `WINDOW_DONE` is missing,
`multicast_admission_failures` grows into the hundreds of thousands while
`admitted == completed`, `active_packets/branches` freeze at 2/4, and
`multicast_admission_stall_cycles` stays 0.

Probe matrix (s16/s32 layer-a, 200k-cycle cap, `--enable-multicast`):
s16 branch deadlocks at vcs=2/3 and with `--multicast-tap-abandon-cycles=200`
(only never-sent LOCAL branches are abandonable), completes at vcs=4
(21 899 000) and with cap 2048 (22 294 000) / cap 1024 (22 577 000);
s32 branch deadlocks at vcs=2/4/6/8 with cap 4096 and completes with cap
2048 (45 228 000); copybuf completes at s16-a 22 992 000 and s32-a
45 210 000. Hence the dense windows cap fan-out packets at 16 flits (four
residents per input port) while the `s4` base window keeps its 25-flit
packets (low enough load, no split needed) — the different caps are each
window's usable limit, not an inconsistency.

**`s32-layer-b` is outside the branch envelope**: even at cap 2048 it
trips the real deadlock detector,
`NetworkInterface.cc:664: panic: panic condition vc_busy_counter[vnet] >
m_deadlock_threshold occurred: system.ruby.network.netifs10: Possible
network deadlock in vnet: 0` (reproduced for vcs=2/3/4/6 and cap
2048/1024; the event stream stops at ~5k cycles with
`multicast_admission_failures = 0`). Unrelated to the fork buffer: a
branch tap copy holds a Local out-VC, and at 534% injection occupancy the
wait-for cycle closes. `copybuf` takes no out-VC and replays it fine. The
branch envelope for this window family therefore ends between
s32-layer-a (473%, OK) and s32-layer-b (534%, deadlock).

> **Revision 2025-11-20**: the attribution above ("unrelated to the fork
> buffer, Local out-VC wait cycle") is incomplete. The real binders are
> the `multicast_max_branches=8` table-wide cap and the
> `multicast_buffer_capacity=64` residency turnover; VC contention is
> ruled out (vcs=2..8 all deadlock). With the defaults raised, branch
> replays s32-layer-b to completion and is faster than copybuf — see
> §11.8. This section's tables and conclusions are kept as the historical
> record under the old defaults.

**Runner and acceptance**: `tools/run_dense_trace.sh <window>`
(the runner explicitly passes `--enable-multicast`; `TAP=branch` is its
default (**engine-on reference column**, NOT the driver default),
`TAP=copybuf` for the sensitivity column; `SIM_CYCLES` defaults to
200 000 000 = 200k cycles, ~34× the window estimate). All eight windows:
`reconcile_event_log.py` A–F PASS and `check_link_flits.py` per-link EXACT;
every branch run has `multicast_tap_flits_dropped = 0`,
`multicast_tap_branch_abandoned = 0`, `admitted == completed`.
Non-zero `multicast_admission_failures` is ordinary backpressure (retries
counted per cycle), e.g. s32-layer-a branch: 2 448 retries, all 14 617
packets completed.

**Reference results** (engine on, vcs_per_vnet=2, router_latency=2,
repeat=1, 200k cycle cap; **measured under the OLD engine defaults
branches=8 / capacity=64**, historical — the current engine baseline is
§11.8; NOT the current driver default):

| window | branch (engine on) | copybuf | delta | per-link flits |
|---|---|---|---|---|
| s4-layer-a | 6 502 000 | 6 439 000 | +1.0% | EXACT 47,636 |
| s4-layer-b | 5 927 000 | 5 891 000 | +0.6% | EXACT 42,904 |
| s8-layer-a | 11 688 000 | 11 590 000 | +0.8% | EXACT 94,562 |
| s8-layer-b | 10 903 000 | 10 777 000 | +1.2% | EXACT 85,504 |
| s16-layer-a | 22 294 000 | 22 990 000 | −3.0% | EXACT 188,485 |
| s16-layer-b | 20 655 000 | 21 271 000 | −2.9% | EXACT 170,775 |
| s32-layer-a | 45 228 000 | 43 063 000 | +5.0% | EXACT 376,589 |
| s32-layer-b | **deadlock** (vnet 0) | 41 848 000 | — | EXACT 341,325 |

The two shapes drift to −3%…+5% at s16/s32 (they were within ±1% at s4):
at high density a branch copy serializes on the Local port and competes
with injection, so the ordering can go either way — the two columns are
two transport models of the same window, not a strict fast/slow ranking.

### 11.8 s32-layer-b branch deadlock root cause and engine default fix (2025-11-20)

**Task**: locate the s32-layer-b branch deadlock recorded in §11.7
(m00950). Verdict: §11.7's original attribution ("branch tap holds a
Local out-VC, wait cycle closes") was **incomplete** — the real binders
are two fork-buffer config knobs (the experiments below rule out VC,
flow and standalone capacity factors). The fix changes two defaults, no
code change.

**Discrimination method**: raise the detector threshold via the existing
`--garnet-deadlock-threshold` (the default 50000 panics before the first
watchdog dump, and a panicking gem5 writes an EMPTY stats.txt). Probe
verdict = last event tick passes the freeze point (4 997 000) AND ARRIVE
count > 2770; **a deadlocked run with a large threshold does NOT panic
and exits 0** — never use event-line counts or the exit code as the
verdict.

**Elimination and confirmation** (s32-layer-b, branch tap, vcs=2, cap-2048
window):

| experiment | result |
|---|---|
| `--multicast-buffer-capacity=128/256` (branches=8) | freezes at the SAME tick 4 997 000 as the default 64, identical 40-rec stuck set |
| `--multicast-max-flows=16…128` | all freeze identically (`route->flow_id = src_ni`, InputUnit.cc:283 — flow slots are not the binder) |
| vcs = 2/3/4/6/8 | all deadlock (VC count irrelevant) |
| `--multicast-max-branches=64` | **passes the freeze point** (ARRIVE 2770→3263); 12/16/24/64 identical → minimum in (8,12] |
| branches≥12 but capacity=64 | still freezes at 5 355 000 (second binder) |
| branches=64 + capacity=128/256 | full 20M-tick probe window without freezing |
| branches=32 + capacity=128, full window | **completes 40 975 000**, A–F PASS (0 violations), per-link EXACT, lossless |

**Root-cause mechanism**:

- `ForkBufferTable::admit` (ForkBufferTable.hh:161) refuses when
  `m_active_branches + branches > m_max_branches` — `m_active_branches`
  is **TABLE-WIDE** (the sum over all resident packets), not a per-packet
  limit; the original `--multicast-max-branches` help text ("per
  packet") was wrong and has been corrected. Default was 8. Plan-side
  branch demand at the freeze: r1c2=18 (6 packets × 3 legs), r1c3=15,
  r1c4=12 → with the cap at 8 only 2 packets can be resident.
- Under the `full_packet` atomic-reservation policy, an admit failure
  keeps the head flit in the input VC **without returning credit**
  (InputUnit.cc:326); the upstream parks mid-packet holding its out-VC.
  A resident packet's branches must send downstream, but the downstream
  input VCs are likewise held by ITS refused packets → the resource cycle
  "input VC → fork-table reservation → out-VC → next input VC". The A14
  wave of s32-b pressures both directions of the column links
  simultaneously (5-6 concurrent 3-4-branch packets per router), the
  cycle closes inside the column SCC, the NI-side vnet-0 out-VCs stay
  busy forever → `NetworkInterface.cc:664` fires. **The XY/dateline
  flit-level channel order of §3 does not cover this resource cycle** —
  it is a new dependency dimension introduced by the fork buffer.
- Why copybuf survives: the tap copy never enters the fork buffer, so a
  packet has only 2 network branches (8 slots exactly hold 4 packets × 2
  branches) and turnover suffices.

**Fix (default change)**: `configs/network/Network.py` raises
`multicast_max_branches` 8→32 and `multicast_buffer_capacity` 64→128.
Rationale: (a) the old default 8 violates the engine's own sizing
consistency — at cap-2048 windows, capacity=64 holds 4 resident packets ×
up to 4 branches each (3 network legs + 1 tap) = 16 branch demand, so
branches inevitably bind before capacity; (b) the measured minimum
combination is branches≥12 ∧ capacity≥128, the new defaults carry
margin; (c) s4/s8 have zero admission failures and their s4 numbers match
the old baseline (table below), proving the raised limits only lift
refusals and do not change no-refusal timing.

**Re-baselined reference** (engine on, 2025-11-20, new defaults
branches=32 / capacity=128, all other config as §11.7; branch column in
`log/aigcic_noc/trace/dense_<win>`, copybuf sensitivity column in
`dense_<win>-copybuf`; the old-default numbers are kept in the §11.7
table and in `log/aigcic_noc/trace/dbg_s32b/old_br8cap64/`; NOT the
current driver default):

| window | branch (engine on) | copybuf | delta | per-link flits |
|---|---|---|---|---|
| s4-layer-a | 6 502 000 | 6 439 000 | +1.0% | EXACT 47,636 |
| s4-layer-b | 5 928 000 | 5 891 000 | +0.6% | EXACT 42,904 |
| s8-layer-a | 11 709 000 | 11 590 000 | +1.0% | EXACT 94,562 |
| s8-layer-b | 10 857 000 | 10 777 000 | +0.7% | EXACT 85,504 |
| s16-layer-a | 22 997 000 | 22 990 000 | +0.03% | EXACT 188,485 |
| s16-layer-b | 20 693 000 | 21 271 000 | −2.7% | EXACT 170,775 |
| s32-layer-a | 43 881 000 | 43 063 000 | +1.9% | EXACT 376,589 |
| s32-layer-b | **40 975 000** | 41 848 000 | −2.1% | EXACT 341,325 |

All 16 runs: reconcile A–F PASS (ARRIVE count == record count, nothing
missing), `check_link_flits.py` per-link EXACT, lossless
(`admitted == completed`, `tap_flits_dropped = 0`,
`tap_branch_abandoned = 0`; admission_failures: s16-a 6, s32-a 12,
s32-b 1 263, all others 0 — ordinary backpressure retries).

- The **copybuf column reproduces the old-default table bit-for-bit**
  (copybuf mode has zero admission failures at every density, so the
  raised limits do not touch its timing) — a natural regression check.
- s4-a branch is bit-identical too (0 failures); s8 ±0.4% (a few refusals
  lifted).
- s16-a branch 22 997 000 is 3.1% SLOWER than the old default 22 294 000:
  the old branches=8 refusals throttled injection (artificial
  backpressure) — faster was an artifact; the lifted limits expose the
  true transport timing.
- s32-b branch is 2.1% faster than copybuf — §11.7's "branch envelope"
  verdict is hereby retired; all eight windows replay in the engine-on
  branch shape.

**Sizing suggestion for the engine spec**:
`multicast_max_branches ≥ (CAP/L_MAX) × (max_fanout + 1)` (branches per
resident packet = network legs + tap) and `CAP ≥ concurrent resident
packets × L_MAX`; dense-window concurrency grows with S (s32-b already
wants 6 packets × 3 legs at r1c2), so higher densities (s64+) must be
re-checked against these bounds first.

### 11.9 Current driver defaults (2025-11-30, working tree)

All numbers in this document are explained by their run's `config.ini`;
these are the current working-tree defaults:

| option | current default | note |
|---|---|---|
| `--vcs-per-vnet` | 2 | unchanged |
| `--router-latency` | 3 | reference tables used 2 |
| `--ni-out-latency` | 2 | reference tables used 1 |
| `--buffers-per-data-vc` | 8 | reference tables used 4 |
| `--enable-multicast` | off | fan-outs default to reinject |
| `--trace-fanout-reinject` | on (auto) | driver default when engine off; engine on forces it off |
| `--trace-tap-copy-mode` | copybuf | `branch` only with engine on |
| `--trace-tap-copybuf-depth` | 32 | reference tables used 16 |
| `multicast_buffer_capacity` | 128 | engine default |
| `multicast_max_branches` | 32 | table-wide resident cap |
| `--enable-reduction` | off | |

- engine off = eject + owning-tester reinject; engine on = in-router
  `MulticastUnit` fork engine. They are mutually exclusive; a plan with a
  fan-out fatals at load only when BOTH are off. A tap with engine off can
  only be `copybuf`; `branch` requires engine on.
- The `branch`/`copybuf` columns in §11.5.2/§11.7/§11.8 were measured
  **engine on, under the old latency/buffer config**, not under the current
  driver defaults.
- **TODO**: the current-default (engine off + reinject + copybuf depth 32,
  `router_latency=3`/`buffers=8`/`ni_out_latency=2`) four-window and dense
  baselines have NOT been re-taken; after re-taking, replace or pair them
  here and keep the "engine on" labels on the old tables.
