# In-Router Multicast (Fork) Engine

> Scope: a *principle & flow* overview, deliberately free of implementation detail
> (signals, tables, FSMs, cycle-level rules). The normative, RTL-oriented
> specification is `docs/multicast-engine-spec.md`; this file is the readable
> introduction to it.

## 1. What the engine is for

A packet entering a router may have to leave towards several output ports at
once (a fan-out: one packet in, N copies out, all carrying the same payload).
The engine provides that replication *inside the router*, at the point where
the packet actually leaves, instead of replicating it at the source or at the
input port.

## 2. Implementation principle

Five properties define the design:

1. **One payload, many readers.** The packet's flits are stored **once** in a
   shared fork buffer. Each fan-out leg (a *branch*) is only bookkeeping: a
   read pointer into that single payload, a route, and its own output VC.
   Buffer occupancy is therefore proportional to the packet length, **not** to
   the fan-out width.

2. **Per-flit ownership, not per-packet copying.** Every stored flit records
   which branches still owe it (a pending bit per branch). A branch clears its
   bit when it actually transmits that flit; the flit's storage is reclaimed
   when the last owning branch has sent it. Nothing is duplicated, and nothing
   is freed while a branch may still need it.

3. **Atomic whole-packet admission.** When the head flit of a fan-out packet
   arrives, the engine checks *all* resources at once (buffer space for the
   whole packet, packet/branch slots, per-flow quota, packet-length limit) and
   either reserves everything or nothing. A refused packet is not partially
   absorbed: its head stays on the link and the upstream credit is withheld, so
   the network back-pressures instead of dropping or corrupting flits.

4. **Upstream is released as soon as data is buffered.** Each flit entering the
   fork buffer immediately returns its credit upstream. The sender therefore
   finishes long before the slowest branch has drained, which is what keeps the
   fan-out from turning into an end-to-end head-of-line problem.

5. **Branches are fully decoupled, but share one port arbiter.** Each branch
   allocates its own output VC on its first flit and proceeds at its own pace —
   a fast branch is never held by a slow one. What they cannot share is
   bandwidth: every branch transmission competes for the output port through
   the router's normal unified arbitration (the same one that serves ordinary
   crossbar traffic and reduction results), so the port keeps its
   one-flit-per-cycle rule and no class can starve another.

Two consequences are worth stating explicitly, because they are what make the
design usable in a real fabric:

* **Replication is paid in port bandwidth and cycles, not in buffer.** A fan-out
  of B branches costs B × packet-length transmissions, but one packet-length of
  storage.
* **The engine must not be a shortcut through the pipeline.** A stored flit
  becomes readable only after the same input-pipeline staging that an ordinary
  flit would go through; otherwise the fork path would bypass a pipeline stage
  and silently inflate measured performance.

## 3. Basic design flow

```
 head arrives ──► fan-out descriptor ──► ATOMIC ADMISSION
                                            │  fail: hold flit, withhold credit, retry
                                            │  ok  : reserve L slots, install B branches
                                            ▼
              flits stream into shared fork buffer (1 flit/cycle/port)
              each flit: set owed bits = branches still to send it
                         mark earliest readable cycle (pipeline staging)
                         return upstream credit  ← sender may move on
                                            ▼
              each branch independently:
                wait until its next flit is both stored and readable
                request the output port; on its first flit take a free output VC
                wait for downstream credit of that VC
                on a real grant: emit a copy, clear its owed bit,
                                 consume one credit, advance its read pointer
                                            ▼
              flit slot freed when no branch owes it
              packet context + flow quota freed when every branch has sent its tail
```

In words:

1. **Describe.** The head flit carries (or resolves to) the fan-out set: which
   ports, which destinations, which vnet — all legs of one packet have the same
   length, since they share one payload.
2. **Admit.** One all-or-nothing resource check; success installs the packet
   context and its branch descriptors, failure leaves the state untouched.
3. **Absorb.** Body and tail flits are appended to the shared buffer in arrival
   order; each one instantaneously credits the sender.
4. **Drain per branch.** Branches run independently; their only shared
   resources are the output ports (arbitrated) and the buffer entries (freed by
   the owed-bit accounting).
5. **Release.** Storage is freed flit by flit, and the packet's descriptors and
   quota when the last tail leaves.

## 4. Interaction with the rest of the router

| Where | Role of the engine |
|---|---|
| Input stage | Peeks the head, decides admission, streams the packet into the buffer; never pops a flit it cannot absorb |
| Output stage | Is one of the requesters at the unified output arbitration; a granted branch flit enters the same switch path as ordinary traffic |
| Credit / VC management | Uses the ordinary output-VC and credit machinery — it never allocates or frees a VC behind the output unit's back |
| Monitoring taps | A local (same-router) branch is just one more branch of the packet, so a copy can be delivered locally without a second buffer |

## 5. Design rules that follow from the principle

* **Capacity vs. packet length.** Because a packet occupies its full length
  while it is being drained, the fork buffer must hold several such packets: a
  small buffer combined with long fan-out packets can wedge an input port
  (admission refusals never resolve, because the residents are waiting on other
  ports). Size the buffer to at least 3–4× the maximum fan-out packet length,
  or cap that length accordingly.
* **VCs per vnet.** Two branches of one packet must never share an output VC,
  and a fork must not share the only VC of a vnet with its own straight-through
  traffic: such a vnet needs at least two VCs.
* **Lossless by default.** The only lossy path is an explicitly configured
  timeout for *local* branches that have not transmitted anything yet; a branch
  that already owns an output VC is never abandoned, because its VC can only be
  released by the downstream end-of-packet signal.
* **Observability is part of the interface.** Admission failures by cause,
  buffer watermark, per-branch blocking reasons and abandoned local copies are
  counted read-only, so the engine can be tuned without changing its timing.

## 6. Where to go next

* `docs/multicast-engine-spec.md` — normative spec: parameters, tables,
  signals, state machines, cycle rules, invariants/assertions, test plan,
  sizing rules.
* `docs/multicast-impl-zh.md` — how the reference software model realizes the
  same mechanism (Chinese).
* `docs/multicast-reduction-router-spec.md` — the sibling in-network reduction
  engine, which shares the same output arbitration.
