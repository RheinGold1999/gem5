# AGENTS.md — Working notes for AI agents on this repo

Read this before making changes. It records **why** this repo exists, the
**frozen design decisions**, and the **conventions/lessons** that are easy
to get wrong.

## 1. Purpose of this repo

The research subject is the **NoC (Garnet), not the CPU or coherence**.
Everything outside the network is intentionally ideal or minimal:

* The custom Ruby protocol `AIGCIC_NOC` exists **only to put realistic
  request/response traffic on the NoC**. It models a GPU-style system:
  L1 caches + DRAM controllers, **no cache coherence** — no
  invalidations, no dirty-data forwarding, no directory state, no DMA.
* The DRAM side is an **ideal slave** by default (`SimpleMemory`,
  1-cycle latency, unlimited bandwidth, set in
  `configs/ruby/Ruby.py:setup_memory_controllers` gated on
  `PROTOCOL == "AIGCIC_NOC"`) so that **the NoC is the only bottleneck**.
* Do not "fix" the protocol to be coherence-correct, and do not add
  features serving CPU simulation — that is out of scope.
* **`sub_module/` is READ-ONLY** (standing rule, 2025-12-03): it holds
  other people's repositories (e.g. `tssv-noc`). Unless the user
  explicitly declares it for the task at hand, **never modify anything
  under `sub_module/`** — treat it like `log/` run artifacts: reference
  material, not ours to edit.

## 2. Frozen design decisions (do not change casually)

* **4 vnets, all active**: vnet0/1 = request internal/cross-die,
  vnet2/3 = response internal/cross-die. Cross-die traffic is decided by
  the address: the mesh has its own die identity (`--mpu-id`/`--gpu-id`,
  default 0), and an address whose `mpu_id` [39:37] or `gpu_id` [50:41]
  differs is cross-die. The L1 puts those requests on vnet1
  (`isCrossDie()` in the .sm), they go to the **column-0 node of the
  source's row** (die-to-die link side), and the dir proxies the remote
  memory and answers on vnet3. Enable traffic with
  `--cross-die-ratio=<0..1>` (mpu52 only; legacy fatal-errors).
* **Deadlock rule**: a vnet may only depend on vnets with index >= its own
  (requests vnet0/1 → responses vnet2/3). Any new message flow must keep
  this ordering.
* **Flit sizing**: links are 1024 bits (128 B). `Network::Network` in
  `src/mem/ruby/network/Network.cc` was modified (`m_data_msg_size =
  payload`, header **not** counted) so burst flits =
  `ceil(data_length / 128 B)`. This is global — other protocols (e.g.
  `X86_MI_example`) get the same semantics if rebuilt. Opt-in
  `--data-header-flit` (`RubyNetwork.data_header_flit`, default off) adds
  one header flit per data-class message (`ceil(payload/flit)+1`,
  stock-gem5 style; control messages are never enlarged). Mode-aware on
  the gem5 side (`NetworkInterface::flitisizeMessage`, trace replay via
  `TraceReplay::flitsForBytes` — engine eligibility, the single-flit
  `e.replicate` rule, reduce hints, `expectedFlits` admission) and in the
  analysis tools (`perf_analysis/analyze_mesh_bw.py` auto flits/pkt,
  `tools/trace_plan/check_link_flits.py` per-link EXACT). Plans stay
  byte-based; incompatible with ser/des bridges (fatal at init).
* **Flit-datagram arbitration** (`--flit-datagram`,
  `RubyNetwork.flit_datagram`, **default ON for every mode since
  2025-12-01**; requires `--vcs-per-vnet=1` — auto-resolved to 1 when
  `--vcs-per-vnet` is not given explicitly, fatal on an explicit
  conflicting value; `--no-flit-datagram` restores stock wormhole + the
  vcs=2 default bit-for-bit; the default auto-disables with a printed
  warning under the in-router engines — an explicit `--flit-datagram`
  there stays fatal; composes with `--trace-write-ack`, see spec §12.7):
  every flit is typed
  `HEAD_TAIL_` and arbitrates for itself — per-flit route compute,
  SA and channel ownership; the vnet's single VC per link becomes a
  shared credit-gated channel whose buffer accepts any flit whenever a
  slot is free (multiple messages' flits coexist; no one-packet-per-VC
  allocation). Wormhole per-packet VC pinning is bypassed:
  `SwitchAllocator` reads the per-flit `outport` (stamped at consume
  for the top flit), uses `outvc = vnet`, gates sends on credit only,
  and emits the free-signal credit per flit (so the source NI may
  append further messages behind the current one on the same out-VC);
  `OutputUnit::has_credit` drops its ACTIVE-state assert. Endpoints
  still see the true message boundaries: `flit` carries
  `m_msg_head/m_msg_tail` flags (mode-independent, mirrored from the
  type in wormhole mode), the NI reassembles by a per-message count
  (`m_dgram_pending`, keyed by `MsgPtr`) and counts each message once
  in packet stats; the completing flit delivers the whole message.
  Deadlock-free like stock single-flit control traffic (each flit holds
  one buffer slot). Explicit `--flit-datagram` is fatal together with
  the in-router engines under `--synthetic=trace` (`--enable-multicast` /
  `--enable-reduction`: their fork/merge machinery assumes in-order
  wormhole streams) and with ser/des
  bridges. **Engine-off trace replay IS supported** (fanout-reinject +
  copybuf tap): `TraceReplay::hook` caches its per-(router, record)
  decision in `m_dgram_hook_cache` so every flit of a record replays the
  head's decision without re-firing tap/RELAY/HoldGroup side effects
  (the decision is ROUTER-dependent — PASS in transit, REWRITE/EJECT at
  the fork — so the key must include the router id; a record-only key
  wedges the window: the fork hook replays the source's cached PASS, the
  straight continuation is never realized); the tail delivery count uses
  the flit's own `get_id()+1` (VC counters reset per flit); SA skips the
  VC-level tvc route stamping (flit route is authoritative). Validated
  s1/s4 × {dg, dg+data-header-flit}: A-F PASS, per-link EXACT, tap counts
  canonical — see `log/aigcic_noc/trace/dg_ab_vcs1/AB-SUMMARY.md`
  (+1-header penalty +6.6..9.9%; dg matches wormhole vcs=2 at half the
  VCs, beats wormhole vcs=1 by 18-23%). The NI **admission door is credit-gated**
  (space-driven, 2025-11-30 fix): in datagram mode `flitisizeMessage`
  no longer sets the out-VC ACTIVE, so `calculateVC` admits whenever
  the (unbounded) door FIFO can accept and transmission alone waits
  for credits — the same space-gated semantics as the router VCs;
  `ni_src_{xfer,busy,idle}` are accounted at the FLIT level in this
  mode (set bit = flit on the wire; `m_dgram_sent_mask`), and the
  NI-side deadlock watchdog is disarmed (mode is deadlock-free by
  construction). Measured (uniform_random inj=0.99, 2048 B bursts):
  sustained +34% messages vs wormhole at the same vcs=1 and +9% vs
  wormhole vcs=2 — per-flit statistical multiplexing removes wormhole
  HOL blocking; queueing moves from the NI door into the network
  (netAvg ~1209 cyc vs NIq ~1838 cyc for wormhole vcs=1). Neighbor
  200k-cycle A/B post-fix (`log/aigcic_noc/datagram_ab/neighbor_200k/`,
  supersedes the 1M pre-fix table in `neighbor_1m/`): dg 37.5 msgs/cyc
  (1.56/node, NIq 20, busiest link 92%) vs wh2 10.6 (0.44/node, NIq
  208, 25%) vs wh1 5.3 — the door fix lifts single-flit datagram 7×
  and finally puts the fabric, not the door, on the critical path;
  with the honest door dg beats dg+`--data-header-flit` 1.57× (both
  carry ~36 flits/cyc; the +1 header flit is pure wire overhead once
  the door pipelines). The pre-fix numbers ("dgh 4.45× dg", "+48% at
  128 B") were door artifacts of the one-unacked-message-per-RTT
  admission and are historical.
* **VC slot-sharing / packet-interleave**
  (`--vc-slot-sharing-packet-interleave`,
  `RubyNetwork.vc_slot_sharing_packet_interleave`,
  default off, mutually exclusive with `--flit-datagram` and with the
  in-router engines; composes with trace replay and the AI tables;
  **renamed 2025-12-03 from `--vc-slot-sharing`** — the new name
  stresses the semantics: only per-message out-VC continuity +
  per-VC FIFO order are guaranteed; other messages' flits DO
  interleave between one message's body flits on the wire):
  wormhole-typed arbitration with SHARED VC buffer slots and per-message
  VC continuity — the discriminating control between "slot sharing"
  and datagram's per-flit statistical multiplexing. NI door
  (`calculateVC`): admits whenever the round-robin VC of the vnet can
  accept (no IDLE gate; the door watchdog is disarmed); every flit of a
  message rides the ONE out-VC the NI picked (contiguous block in
  `niOutVcs[vc]`). Router: a head allocates an out-VC on credit
  availability (`OutputUnit::select_vc_with_credit`, any VC of the
  vnet with a free slot, most credits first) and its body/tail keep it
  (`InputUnit` per-VC per-message context `m_vss_ctx[vc][packet_id]`:
  head arrival records outport/trace identity, the head's SA grant
  stamps the outvc, body/tail arrivals re-stamp route + outport from
  the context, the tail's grant erases it — a later message's head can
  be interleaved between this message's body flits by the shared
  output VC upstream, so the VC-level caches are NEVER read under
  vss); the input VC stays ACTIVE forever (the tail-grant
  `set_vc_idle` is skipped — another message's flits may still be on
  the wire; IDLE is unused: allocation is credit-driven) and the
  free-signal credit stays advisory upstream. Deadlock-free by the
  same argument as datagram (a flit holds one slot; within a VC the
  per-message streams are FIFO). Both continuity requirements verified
  on a 470-packet 16-flit-burst RubyNetwork trace (every message leaves
  each router on ONE out-VC; the NI emits each message on ONE out-VC;
  per-VC grant order = flit order). Validated: dg/wh paths bit-identical
  with the flag off (trace s1-a `cmp`-identical, exit 2401000); 4 trace
  windows under vss reconcile A–F+G PASS + per-link EXACT (makespans
  2394k/2058k/6591k/6064k vs dg 2401k/2063k/6481k/5949k — s1 ≈ dg,
  s4 +1.7–1.9% slower: dense multi-flit overlaps are where per-flit
  multiplexing pays); synthetic 10k open-loop matrix (vss at vcs=2):
  UR noc 62813 ≈ dg 61455 (wh2 39362), UR 3ch 126260 ≈ dg 123357
  (wh2 41308), NB noc 181731 vs dg 191443 (wh2 55574), NB 3ch 207025
  vs dg 204456 (wh2 101803) — **slot sharing alone captures ~all of
  the datagram gain on single-flit traffic (UR +60–206% over wh2,
  within ±5% of dg on all four cells)**; per-flit statistical
  multiplexing only matters for overlapped multi-flit streams.
* **VC slot-sharing / packet-continuous**
  (`--vc-slot-sharing-packet-continuous`,
  `RubyNetwork.vc_slot_sharing_packet_continuous`, default off,
  added 2025-12-03; mutually exclusive with `--flit-datagram`, with
  `--vc-slot-sharing-packet-interleave` and with the in-router
  engines): the third point of the slot-sharing family — same shared
  machinery as packet-interleave (space-driven NI door,
  per-message out-VC continuity via `m_vss_ctx`, ACTIVE-forever input
  VCs, `getVcSlotSharing()` gates in the pipeline), but a message
  OWNS its out-VC from its head grant to its tail grant
  (`OutputUnit::m_vc_owner_pkt`, set at the head's `vc_allocate`
  grant, released at the tail's grant; `select_vc_with_credit` /
  `has_credit_vc` skip owned VCs): no other message's flit is sent on
  that VC in between, so **every packet's flits stay a contiguous
  block in each VC buffer they occupy** — per-VC wire streams are
  back-to-back packet blocks, and a new packet's head may still enter
  the shared VC buffer whenever a slot is free (right behind the
  previous tail, no free-signal round trip). Sits between stock
  wormhole (contiguous but one-message-per-VC occupancy) and
  packet-interleave (shared and interleaved): only the turnaround
  bubble is removed, arbitration stays packet-granular. The source NI
  out-VC FIFOs were already message-contiguous (whole message
  enqueued at once); the ownership rule extends that through every
  router. **vcs_per_vnet=1 is a hard requirement** (auto-resolved
  when `--vcs-per-vnet` is not given, fatal on an explicit larger
  value): with ≥2 VCs per vnet the ownership lets two messages of a
  vnet be in flight per port on different paths, their tails can end
  up queued behind each other's blockers in the shared input FIFOs,
  and the message-granularity wait graph closes a cycle — reproduced
  as a hard freeze at ~cycle 1800 under saturated 16-flit
  uniform-random (every top flit SA-ready, 89 of 118 owned out-VCs
  idle with full credits waiting for tails stuck upstream); routers
  keep spinning (SA never grants) so the deadlock watchdog does NOT
  fire — judge by throughput collapse, not exit code. Making the VC
  buffer ≥ the longest packet does NOT save it: burst 512/1024 B
  (4/8 flits, packet ≤ the 8-slot data VC) at vcs=2 still freezes
  (delivered messages stop growing before cycle 10k — 6902/4288 vs
  ~53k for wh2/vpc1 at the same load, 2025-12-04) — the cycle only
  needs a multi-flit message whose head is granted ahead while its
  tail queues behind another message's block, not a packet spanning
  multiple buffer depths. At vcs=1 the
  same ownership serialization that guarantees per-input-VC packet
  blocks keeps a single in-flight message per (port, vnet) and the
  owner's block is always the head of its input FIFO, so the cycle
  cannot form (validated: UR/NB inj=0.99 burst 20k and UR 200k
  cycles, plus all four trace windows). Validated (vcs=1, 2025-12-03):
  grant-stream contiguity probe P1 200/200 streams PASS (packet id
  single maximal run per (router, outport, outvc)) while interleave
  fails it by construction; adjacent-packet head-gap after a tail is
  1–2 cycles (wormhole 4–13 = free-signal RTT) — the bubble removal;
  trace windows (after-only, write-ack on, vcs=1) makepans
  1824000/1516000/4750000/4325000 vs datagram
  1816000/1508000/4687000/4270000 (+0.4–1.3%), all reconcile A–F+G
  PASS + per-link flits EXACT; synthetic 20k-cycle matrix (inj=0.99,
  burst 2048, packets_received): UR 27143 / NB 61875 vs dg 28096 /
  67945 (−3.4/−9.0%: contiguous blocks give up part of the per-flit
  multiplexing) vs wh1 21419 / 45389 (+26.7/+36.3%).
* **Burst transactions** (`--burst-size=<bytes>`, default 0 = off): a
  NoC-level burst stamped on every synthetic request. Verified flit
  counts at B=2048/128 B flits: write PUTX 16, WB_ACK 1, read GETX 1,
  read DATA 16 (same for the cross-die vnets 1/3). Mechanism:
  tester `extraData` → `Sequencer::issueRequest` stamps
  `RubyRequest.BurstSize` → the L1 .sm copies it to `RequestMsg.DataLength`
  (GETX: size only rides along; PUTX: sizes the message) → dir carries it
  through `MemoryMsg.BurstLength` → `ResponseMsg.DataLength` on the DATA
  reply. The NI (`flitisizeMessage`) sizes **only data-class**
  MessageSizeTypes by `DataLength` — control categories are never
  enlarged (a burst GETX must stay 1 flit). Gotchas:
  `AbstractController::recvTimingResp` REBUILDS the response MemoryMsg,
  so the burst survives the memory round trip only via
  `SenderState::burstLength` (added); and the traffic-distribution
  stats split by message class (not vnet type) so the analyzer's
  two-size model stays exact for burst runs (auto-detected via
  `burst_size=` in config.ini).
* **data size default 128 B** with `cacheline_size=128` (they must move
  together: `data_msg_size <= cacheline_size` is fatal-checked).
* **Logical 4x6 mesh on a 4x8 fabric**: `num_dirs` must stay a power of
  two (address-encoding check), so a 4x6 mesh is emulated by masking
  traffic (`--num-active-columns=6 --num-active-rows=4`) on 32 routers.
* **Address layout**: default `--addr-layout=mpu52` (MPU-Die 52-bit
  node addressing, per-node 4GiB windows, range-based dir routing,
  zero-backing memory). The legacy XOR-interleaved layout stays
  available via `--addr-layout=legacy`.
* **Sequencer**: `max_outstanding_requests=256` (gem5 default 16), L1
  `number_of_TBEs=512`, dir `number_of_TBEs=16384`. NOTE: the
  outstanding cap is *not* the throughput bottleneck — raising it only
  deepens NI queues (same throughput, worse latency). With ideal DRAM
  and ≥2 VCs the NoC itself is the wall; with real DRAM it is the DRAM
  bus (~81% R+W).
* **Read/write split** (AIGCIC_NOC L1): reads fetch (GETX + Data) into a
  clean state `S`, dropped silently on replacement; writes are
  **fire-and-forget write-no-allocate** — the PUTX itself carries the
  write (no GETX fetch, no cache line) and the dir's WB_ACK completes
  the store. Both types cost exactly 2 msgs/access. Non-table modes
  draw R/W with `--traffic-read-ratio` (default 0.5); table mode takes
  the per-flow type from the table's 3rd `rw` column (format `src dst
  rw pir [bytes]`; a legacy 3-column line `src dst pir` means W). The
  optional 5th `bytes` column (table v2, 2025-12-02) is the flow's
  payload per event: a W burst is split at the tester into bytes/128
  single-line PUTX writes streamed at one line per cycle (each line
  gets its own WB_ACK); an R burst is one GETX (length in extraData,
  like `--burst-size`) answered by one DataLength=bytes DATA message
  whose beats arbitrate independently under flit-datagram. `--burst-size`
  is ignored in table mode (bytes column is authoritative). The
  canonical `traffic/table/ai/*.tbl` are v2 (realistic 16-256 KiB
  payloads, calibrated ~1e-3 event pirs); the single-line v1 versions
  live on as `*_b128.tbl` (+ `pd_disagg_kv_transfer.tbl`), which is
  what the `log/aigcic_noc/ai_workloads/` baselines were taken with
  (all `W`; re-taken under fire-and-forget semantics — the older
  fetch-on-write 4-msgs/access baselines are historical).
* The legacy `garnet_synth_traffic.py` stays untouched; AIGCIC_NOC has
  its own driver (see below).
* **Trace replay: the DEFAULT trace is `traffic/trace/noc-trace-4x6-xy/`**
  (global row-then-col / XY ordering). Use it for every new trace-replay
  run, reference number and spec/engine change. **`traffic/trace/noc-trace-4x6/`
  (the col-first legacy trace) must NOT be used any more, except when a
  historical number has to be reproduced/compaired** — and then say so
  explicitly in the log/commit (e.g. `--require-xy=off` + a `legacy` tag in
  the scenario name). Never copy legacy-trace shapes (col-first turns,
  duplicated parallel streams) into a new trace or into a default config.
  Frozen consequence: the compiler enforces the XY premise by default
  (`compile_trace_plan.py --require-xy=on`): any COL->ROW turn or same-axis
  U-turn **fails the plan compilation** (F17); a single-class channel
  dependency graph must be acyclic (`vcs_per_vnet=1`, no dateline VC
  classes — see `traffic/trace/noc-trace-4x6-xy/trace-replay-spec.md`).

## 3. Key files

| File | Role |
|---|---|
| `src/mem/ruby/protocol/AIGCIC_NOC*.sm`, `.slicc` | protocol state machines (L1Cache + Directory-as-DRAM-gateway; no DMA machine) |
| `configs/ruby/AIGCIC_NOC.py` | controller creation, sequencer/TBE params, 4-vnet wiring |
| `configs/example/aigcic_noc_synth_traffic.py` | the only valid driver for AIGCIC_NOC; sets all defaults; **aborts on any non-`NULL_AIGCIC_NOC` build** |
| `configs/ruby/Ruby.py` | `setup_memory_controllers` (ideal-DRAM hook), `create_directories` (dir TBE size) — shared with legacy protocols, gate AIGCIC changes by protocol |
| `src/mem/ruby/network/garnet/` | instrumented stats (router residence, flit lifetime, network-part quantiles; `average_flit_latency` STARTS at the source-NI out-VC entry (2025-12-02: door/inNode wait excluded — it stays in `average_flit_queueing_latency`, the new `flit_dest_queueing_latency` accumulates the dest-only part); src-NI door states `ni_src_{idle,xfer,busy}_cycles` + `ni_src_backlog_msgs` per (NI, vnet) — BUSY = no free out VC = credit backpressure, the saturation-at-the-door probe; idle+xfer+busy = run cycles ±1; analyzed FIRST in the report as per-router XFER/BUSY/IDLE matrices (one per vnet × controller kind, active-door aggregate + top-BUSY/backlog lists follow) |
| `src/mem/ruby/network/Network.cc` | flit-sizing rule (see above) |
| `perf_analysis/analyze_mesh_bw.py` | `stats.txt` → per-router bandwidth/latency report; also prints the real-occupancy OUTSTANDING grids (per-sequencer time-weighted outstanding + max, per-dir TBE in-flight) after the door matrices, and auto-skips them on old binaries |
| `Sequencer` / `AbstractController` outstanding stats | per-sequencer `outstanding_hist_cycle` (time-weighted, per-cycle sampler — the TRUE occupancy; insert-sampled `outstanding_hist_insert` is biased low by removal dwell) + `outstanding_max`; per-dir `inflightHistEvent/Cycle` + `inflightMax` (TBE residency = accepted-not-yet-responded; stateless proxy/relay paths stay 0; nozero suppresses never-calling L1s). Names: `system.ruby.l1_cntrlN.sequencer.outstanding_*`, `system.ruby.dir_cntrlN.inflight*` |
| `docs/multicast-engine-spec.md` | **RTL/technology-neutral spec of the in-router multicast (fork) engine**: signals, tables, FSMs, cycle rules, owed-bitmask refcount, unified output arbitration, `CAP ≥ 3–4 × L_MAX` sizing rule, invariants/assertions, test plan (gem5 mapping only in an informative appendix) — English principle/flow overview in `docs/multicast-engine-overview-en.md` |
| `traffic/trace/noc-trace-4x6-xy/` | **default trace for trace replay** (`--synthetic=trace`): global row-then-col (XY) windows `s{1,4}-layer-{a,b}` + compiled `_plan/`; authoritative spec + baseline in `trace-replay-spec.md` (frozen premise: F17) |
| `traffic/trace/noc-trace-4x6/` | **legacy (col-first) trace — historical comparison only** (see the frozen rule in §2); its `trace-replay-spec.md` documents the legacy windows and stays the reference for reproducing them |
| `tools/trace_plan/compile_trace_plan.py` | plan compiler: EXACT reconciliation vs `links.csv`/`summary.json`, F16 edge classification, **F17 XY gate (default on)**, dateline/single-class CDG checks |
| `tools/trace_plan/scale_trace_window.py` | dense-window generator (`s4` → `s8/s16/s32`, replicate/byte-scale rules, fan-out chunking at `--mcast-max-bytes`, default 2048 B) |
| `tools/run_dense_trace.sh` | canonical dense-window runner (`TAP=branch` default / `copybuf`; copybuf writes to `dense_<win>-copybuf`) |
| `traffic/table/ai/` | AI-workload traffic tables (ring/TP/PP all-reduce, MoE all-to-all, LLaMA-3 4D composite, prefill-decode KV transfer) for `--synthetic=table`; generator + scenario docs (`README.md`, 中文); reference runs in `log/aigcic_noc/ai_workloads/` |
| `extras/aigcic_sc/` | SystemC/TLM demo master IP (`sc_master.hh/cc`, `AigcicScMaster.py`); build with `EXTRAS=extras/aigcic_sc` |
| `configs/example/aigcic_sc_demo.py` | Pattern-A SystemC demo: SC master → `TlmToGem5Bridge` → RubySequencer → NoC |
| `configs/example/aigcic_noc_synth_traffic.py --addr-layout` | **`mpu52` (default)**: MPU-Die 52-bit layout, per-node 4GiB windows, `SimpleMemory(null=True)` = zero backing, `--lines-per-dest=2^25`. `legacy` = old XOR-interleaved 512MiB space (needed to reproduce `log/aigcic_noc/mesh_4x6/vc*_ideal`); mpu52 reference sweep in `log/aigcic_noc/mpu52_mesh_4x6/` |
| `README-NOC.md` | user-facing guide + §6 reference results (VC sweep baseline) |
| `log/aigcic_noc/mesh_4x6/` | legacy-layout result tree (`vc{1..4}_ideal/` = §6 baseline) |
| `log/aigcic_noc/mpu52_mesh_4x6/`, `mpu52_crossdie/` | current-default (mpu52) sweeps: VC sweep and cross-die-share sweep |

## 4. Commands

```bash
# build (required after any .sm / C++ change; Python config changes need NO rebuild)
scons build/NULL_AIGCIC_NOC/gem5.opt -j <N>

# run (defaults: ideal DRAM, 4x6 active mesh, 128 B data, SimpleMemory)
./build/NULL_AIGCIC_NOC/gem5.opt -d log/aigcic_noc/mesh_4x6/<scenario> \
    configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=uniform_random --injectionrate=0.99 --sim-cycles=200000000

# analyze (single or batch; writes perf.txt next to stats.txt)
python3 perf_analysis/analyze_mesh_bw.py log/aigcic_noc/mesh_4x6/<scenario>/stats.txt

# trace replay (DEFAULT trace = noc-trace-4x6-xy; plan must be compiled first,
# CDG / reconciliation / F17 all fatal on failure).  Fan-out realization:
# default engine off -> eject + owning-tester reinject (--trace-fanout-reinject);
# opt-in in-router fork engine via --enable-multicast (requires vcs_per_vnet>=2).
# Tap default copybuf (depth 32); branch requires the engine.  See spec §11.9.
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s1-layer-a
./build/NULL_AIGCIC_NOC/gem5.opt -d log/aigcic_noc/trace/xy_s1-layer-a \
    configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=trace \
    --trace-plan=traffic/trace/noc-trace-4x6-xy/s1-layer-a/_plan/plan.txt \
    --trace-repeat=1 --sim-cycles=8000000 \
    --trace-event-log log/aigcic_noc/trace/xy_s1-layer-a/events.txt
# dense windows s8/s16/s32 (see §6; fan-out packets capped at 2048 B)
python3 tools/trace_plan/scale_trace_window.py \
    --base traffic/trace/noc-trace-4x6-xy/s4-layer-a --target-s 16 \
    --out traffic/trace/noc-trace-4x6-xy/s16-layer-a
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s16-layer-a
bash tools/run_dense_trace.sh s16-layer-a        # TAP=copybuf OUT=...s16-layer-a-copybuf for the sensitivity column

python3 tools/trace_plan/reconcile_event_log.py \
    log/aigcic_noc/trace/xy_s1-layer-a/events.txt \
    traffic/trace/noc-trace-4x6-xy/s1-layer-a

# legacy comparison ONLY (explicitly tagged; never a default)
# python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6/s1-layer-a --require-xy=off
```

**`--sim-cycles` is compared against the raw tick counter** (1 GHz →
1 tick = 1 ps): `--sim-cycles=200000000` = 200 000 clock cycles, not 200
million.

## 5. Verification rules (learned the hard way)

* Smoke-test with `aigcic_noc_synth_traffic.py` (synthetic traffic).
  **Never** use `configs/example/ruby_random_test.py` — it verifies data
  correctness and is fundamentally incompatible with the no-coherence
  protocol (panic on stale reads is expected, not a bug).
* Synthetic injection-rate testing runs OPEN-LOOP BY DEFAULT since
  2025-12-02 (`--open-loop --l1d_assoc=256` are the defaults;
  `--no-open-loop` restores the closed-loop system; an explicit
  `--l1d_assoc<256` also auto-disables open-loop with a printed note,
  while explicit `--open-loop` + low assoc is fatal -- explicit beats
  the other option's default, same idiom as --flit-datagram /
  --trace-write-ack). Open-loop raises sequencer outstanding +
  controller/dir TBE caps to 1e6 so the tester's offered rate is never
  throttled, and any hit on the cap fatals in
  `Sequencer::makeRequest` instead of silently backpressuring the
  tester -- otherwise a saturation sweep measures the closed loop, not
  the NoC (the assoc gate exists because at assoc=2 in-flight reads
  set-conflict and the Replacement z_stall head-of-line blocks the
  mandatory queue: ~386 cyc/msg at saturation vs ~11 at assoc=256).
  Trace replay auto-disables it (scheduler-paced, closed-loop by
  construction; explicit --open-loop + trace is fatal). Below the knee
  open- and closed-loop agree (tx 64,937 vs 64,975 at rate 0.3); above
  it NOC queues excess in mandQ and 3CH in-network, both bounded only
  by the window, so bound `--sim-cycles` when sweeping past the knee.
  The `--l1d_assoc` default flip (2 -> 256, configs/common/Options.py)
  also applies to closed-loop runs: throughput is unchanged (192,649
  vs 192,495 UR dg) but upstream queue-position stats move (mandQ
  116.7 -> 3.2) -- reproduce historical assoc=2 numbers with an
  explicit `--l1d_assoc=2`.
* SLICC gotcha: a transition can be triggered from several `in_port`s,
  and a pop action is bound to one specific buffer. Sharing one event
  across buffers pops the wrong queue — duplicate events/actions per
  buffer (see the `*_XD` events in `AIGCIC_NOC-cache.sm` / `-dir.sm`).
* TBE tables assert on overflow (`m_map.size() < m_number_of_TBEs`).
  Whenever sequencer outstanding or request concurrency grows, raise the
  matching `number_of_TBEs`.
* After changing latency/bandwidth/queue assumptions, re-check the
  bottleneck location before drawing conclusions — it has moved three
  times already (VC credit loop → sequencer flow control → DRAM bus →
  the NoC itself with ideal DRAM). Use the network-part stats (not the
  NI-queueing-inclusive lifetime) to attribute latency to the NoC.
* The analyzer prints `MEAN` (not "total" — it is an average), splits
  lifetime into network part vs NI-queueing part, and handles idle-vnet
  `nan` entries as `-`.
* Trace replay rules (frozen; full spec: `traffic/trace/noc-trace-4x6-xy/trace-replay-spec.md`):
  * **Only the default trace `noc-trace-4x6-xy` may be used** (§2). A run
    that touches the legacy `noc-trace-4x6` must be labelled as a historical
    comparison in the log dir name and the commit message.
  * Never compile a plan with `--require-xy=off` for an `-xy` window, and
    never hand-edit `plan.txt` — the compiler's gates (EXACT reconciliation,
    F16 edge classification, F17 XY ordering, CDG acyclicity) are the
    correctness proof, not decoration.
  * **Injection discipline (since 2025-12-03): default `after-only`**
    (spec A3 / §5.3) — every send record issues as soon as its own external
    after deps clear (out-of-order, no in-flight accounting).
    `--trace-discipline=burst-group` is the diagnostic pre-A3 mode (rule b:
    one burst group per tester in flight; bit-identical to every frozen
    baseline). After-only makespans are −23~−28 % vs burst-group on the
    four windows (1816000/1508000/4687000/4270000); **every pre-2025-12-03
    makespan in this file and in the specs is burst-group vintage** —
    reproduce with `--trace-discipline=burst-group`. Reconciler default
    `--injection-order=ready` already matches.
  * After any `.sm` / C++ / plan change, a trace run must be validated by
    `tools/trace_plan/reconcile_event_log.py` (A–F all PASS) **and** by
    per-link flit counts vs `links.csv` (EXACT; aggregate stats are not
    enough). `WINDOW_DONE` + zero assertion panics are the smoke gate.
  * `--sim-cycles` for trace runs must be ≥10× the compiled window estimate
    (`plan_report.txt`), otherwise the run ends mid-window and the
    reconciliation will report missing ARRIVEs.
* SystemC/TLM co-simulation gotchas (see `configs/example/aigcic_sc_demo.py`):
  * The in-tree `TlmToGem5Bridge` only reaches the *timing* NoC through
    the 4-phase AT path (`nb_transport_fw`); the blocking `b_transport`
    goes `sendAtomic` and **bypasses the NoC entirely**.
  * Transactions handed to the bridge must carry a memory manager
    (`tlm_generic_payload(&mm)`) — the bridge `acquire()`/`release()`s
    them and the vendored GP asserts `m_mm != 0`.
  * Never pass a SimObject as a param value while it is still an orphan
    (e.g. `TlmToGem5Bridge(system=system)`): the config machinery
    adopts it as a *child* of the holder, creating a parent cycle and a
    `RecursionError` in `SimObject.path`. Let `Parent.any` resolve it.
  * A custom (non-`ClockedObject`) node must still expose `clk_domain`:
    `AIGCIC_NOC.py` copies `cpus[i].clk_domain` into the L1 sequencer.
    Point it at `system.clk_domain` (a separate orphan domain trips the
    stats-group uniqueness check when sequencers share it).
  * Don't forget `network="garnet"` in `set_defaults` — the generic
    Options default is a simple network, which has no Garnet stats.
* Address-layout gotchas (mpu52):
  * The tester's `active()`/traffic patterns operate in **router id**
    space; the tester converts router→node-field internally
    (`dest_shift`). Never compare a field value against router-space
    masks — a field-space `active()` check silently skews the
    destination geometry (avg hops 3.18 → 3.62, -35% throughput).
  * `RubyDirectoryMemory` allocates an entry table sized by its
    addr_ranges; for AIGCIC_NOC (which never touches it) it is pinned
    to a one-block range in `create_directories`, else a 4GiB window
    costs 32M pointers per dir.
  * `SimpleMemory(null=True)` gets NO backing store from the
    PhysMemoryPool — the zero-RAM way to serve huge simulated windows.
  * The analyzer's flit sizing is `ceil(data_msg_size / flit_size)`
    (header NOT counted — matches the modified Network.cc).
  * The analyzer's per-link Local view must accept the `XD` buffer
    suffix (`requestFromCacheXD` etc.): the old regex silently dropped
    all cross-die buffers (per-link IN total came out as exactly half
    of `ext_in_link_utilization` at 50% cross-die share).
  * The per-router Local OUT/IN grids aggregate ALL controllers of a
    router (SUM of both Local links), expressed as % of ONE link's
    1 flit/cycle so the PER LINK tables add up to them cell by cell.
    A grid value >100% = the router's combined local port (2 flit/cycle)
    is oversubscribed. For AIGCIC_NOC both the L1 and the Dir inject
    and both receive; the old "(Garnet_standalone) IN = the Dir's"
    note only holds for the synthetic-only protocol.
* Cross-die gotchas:
  * `AddrRange::isSubset` **panics on interleaved ranges**, so a dir
    window cannot be an interleaved range covering all die ids — keep
    contiguous 4GiB windows and adjust the *address* instead.
  * `RubyPort` rejects any request address outside `System::isMemAddr`
    as a PIO address. Cross-die addresses (foreign die fields) live
    outside this die's physmem, so the driver declares
    `system.external_memory_ranges` (`System::isMemAddr` also accepts
    those) whenever `--cross-die-ratio > 0`.
  * The dir must NOT forward a cross-die address to its memory port
    (the port's window only covers this die). It answers from the
    request queue instead, which also means no TBE is allocated for
    cross-die accesses (they are stateless on the dir side).
  * Route cross-die requests with `localDieAddr(addr)` (die fields
    replaced by this die's identity), not `addr % 2^37`: the windows
    sit at the local die identity, so masking everything breaks
    `--mpu-id != 0`.
  * The tester must stamp the *local* die identity into ordinary
    addresses, otherwise every request looks cross-die when
    `--mpu-id != 0`.
  * The tester's XD funnel target must be the column-0 node of the
    **source's** row (`node_x = id / num_columns`), not of the
    `destination` — the first implementation used the destination's
    row, which silently added a vertical detour along column 0 for 3/4
    of XD requests, made the column-0 N links the fake hotspot and
    sank throughput (0.456 vs 0.475 at 20% share). Diagnose via the
    traffic matrix (per-(src,col0-dir) counts uniform => wrong; diagonal
    own-row-dominant => right) and avg hops. Pre-fix data kept in
    `log/aigcic_noc/mpu52_crossdie/xd*_dstrow/` for comparison.

## 6. Reference baseline (do not lose)

`README-NOC.md` §6 holds the current-default VC sweep (ideal DRAM,
inj=0.99, 200 k cycles): throughput 0.193/0.413/0.504/0.521 pkts/cyc/node
for VC=1/2/3/4, pure-NoC latency median 14–18 cycles across the whole
range, NI queueing explaining all system-latency differences. Any change
to defaults (link width, payload, outstanding, DRAM model, mesh) must be
compared against it, and §6 updated if the baseline moves.

NOTE (2025-11-30): the VC and cross-die sweeps below were measured under the
pre-change driver defaults (`router_latency=2`, `ni_out_latency=1`,
`buffers_per_data_vc=4`). The working-tree defaults are now 3/2/8; the
numbers remain the historical reference until a current-default re-take.

Cross-die sweep baseline (README-NOC.md §6.4, VC=2, ideal D2D/DRAM):
throughput 0.430/0.452/0.475/0.410/0.262 pkts/cyc/node for cross-die
share 0/10/20/30/50%, peak at ~20%; bottleneck = the row E/W corridors
around columns 1-3 plus the funnel dir's single response-injection port
(vnet3 queueing explodes to ~1100 cycles at 50% while vnet1 stays at
~180). Pure-NoC latency stays at 10-13 cycle medians throughout.

**Trace-replay baseline (default trace `noc-trace-4x6-xy`, repeat=1,
XY turn mode — the current reference).**

Fan-out replay has TWO mutually exclusive realizations; the legacy copy-leg
replication (`--trace-mcast-replication=serial|parallel`), the
`perflit`/`packet` tap shapes and `--trace-tap-bw` are GONE:

* **engine off (driver default)**: eject + owning-tester re-inject
  (`--trace-fanout-reinject`, auto-on whenever `--enable-multicast` is off).
  The hook rewrites only the straight/primary continuation and
  `TraceReplay::onArrival()` emits every other continuation through
  `m_scheduler->relayLeg(...)`, i.e. the fork router ejects and its tester
  re-injects each leg as its own stream (legacy multicast-off semantics).
* **engine on (opt-in)**: `MulticastUnit` fork buffer + independent
  branches; no tester leg injection for that fan-out.

The two are mutually exclusive (fatal if both are set). A plan containing a
fan-out now fatals at load only when NEITHER is set; the old copy-leg
multicast-off reference numbers remain historical.

Engine-on branch reference (measured with `vcs_per_vnet=2`,
`router_latency=2`, `buffers_per_data_vc=4`, `ni_out_latency=1`,
`--enable-multicast`, tap shape **`branch`** — the pre-change driver
defaults), all four windows:
reconcile A–F PASS, per-link flits EXACT (13 633 / 11 920 / 47 636 / 42 904),
0 abandoned branches. Re-taken 2025-11-20 at the new engine defaults
(`multicast_buffer_capacity=128` / `multicast_max_branches=32`, §11.8):
s1 and s4-a replay bit-identically (they had 0 admission failures under the
old 64/8 defaults); s4-layer-b branch had 2 refusals under the old defaults
and now replays clean at 5 928 000 (was 5 927 000):

| window | branch (engine on) | copybuf |
|---|---|---|
| s1-layer-a | 2 131 000 | 2 156 000 |
| s1-layer-b | 1 821 000 | 1 819 000 |
| s4-layer-a | 6 502 000 | 6 439 000 |
| s4-layer-b | 5 928 000 | 5 891 000 |

The CURRENT working-tree driver defaults are different: `router_latency=3`,
`ni_out_latency=2`, `buffers_per_data_vc=8`, **flit-datagram arbitration ON
for every mode (2025-12-01)** — `vcs_per_vnet` auto-resolves to 1 (datagram's
hard requirement) vs 2 under wormhole when not given explicitly;
`--no-flit-datagram` restores stock wormhole + vcs 2 bit-for-bit. The datagram
default steps aside (auto-off + warning) under `--enable-multicast` /
`--enable-reduction` (so `tools/run_dense_trace.sh` and every engine-on
baseline is unchanged). Write acks (`--trace-write-ack`, spec §12) are
**default ON for every engine-off trace replay and compose with the datagram
default** (the combination was validated on all four windows, 2025-12-01,
spec §12.7): the plain default trace run is **datagram + vcs=1 +
write-ack** — since 2025-12-01 evening the ack domain is **unicast-only**
(spec §12.4): a popped relay write is answered with a RELAY_ACK only when
its plan record's semantic kind (`skind`, trailing plan.txt column from
records.csv `kind`) is `unicast`; multicast/reduce/allreduce records are
fire-and-forget (counted by `trace_replay.trace_ack_suppressed`). The
pre-revision numbers (every pop acked; s1-a/b/s4-a/b drain exits
2406000/2070000/6638000/6065000 under datagram) are historical; the
unicast-only validation is in spec §12.8: acks drop to the unicast-message
count (391/255/604/468; suppressed = the rest of the pops), reconcile
13/13 + per-link EXACT on both fabrics, and — the C1 design point — on the
3ch fabric the window completes at exactly the zero-response ticks
(2364000/2028000/6447000/5912000): unicast acks ride the WR_RSP parallel
link group with zero interference, while the shared fabric pays only
+300..0 ticks (≤0.013%). **Since 2025-12-04 the ack domain is a
switch**: `--trace-ack-domain=unicast` (default, the §12.4 semantics
above) / `--trace-ack-domain=all` (restores the v1 every-pop behavior —
multicast/reduce/allreduce pops acked too; `trace_ack_suppressed` stays
0). Validated on all four windows: `all` reproduces the pre-revision
dgack_* baselines bit-for-bit (2406000/2070000/6638000/6065000, acks
1629/1403/4144/3916), the default reproduces uack_noc_* bit-for-bit
(the switch off is a pure no-op); reconcile A–F+G (domain-adaptive G1)
and per-link flits EXACT on both domains (spec §12.4, run dirs
`log/aigcic_noc/trace/ackdom/`). Plan format note: plan.txt gained a trailing
`skind` column (semantic kind from records.csv `kind`); old plans must be
recompiled (fatal at load otherwise). `--no-trace-write-ack` = datagram +
zero-response (s1-a 2364000, bit-identical); `--no-flit-datagram` =
wormhole + vcs 2 + acks (s1-a 2549000, bit-identical);
`--no-flit-datagram --no-trace-write-ack` reproduces the frozen
zero-response wormhole baseline bit-for-bit (s1-a/b 2498000/2086000,
s4-a/b 6910000/6376000, per-link flits 13633/11920/47636/42904 EXACT).
Acks cost more under datagram than wormhole (makespan +1.8–3.0 % vs
+0.3–0.7 %; wormhole numbers in spec §12.7). The table above (and the dense
tables below, whose runner passes `--enable-multicast`, under which datagram
and acks auto-disable) is the engine-on reference, not the driver-default
column.

**3ch study (branch `aigcic_noc_3ch`, docs/gem5-garnet3-3ch-sim-design.md
§11).** Three parallel links per direction (one per channel) via
`--topology=Mesh_XY_3ch` (supported_vnets split; zero custom routing —
Topology.cc per-vnet tables), plus the `AIGCIC_3CH` protocol twin (3 vnets
RD_REQ/WIDE/WR_RSP, no cross-die; build `NULL_AIGCIC_3CH`) — see §3 key
files. `Router::traceOutportForNext` gained a vnet argument (channel-aware
port pick for the engine-off REWRITE path; stock fabrics unaffected).
Gates: Mesh_XY_3ch fatals on cross-die and on `--enable-multicast` /
`--enable-reduction` (branch port pick not channel-aware); AIGCIC_3CH
fatals on cross-die at the protocol level. Validated four-window matrix
(defaults): on the 3ch fabric the ack interference disappears (makespan
vs shared fabric −0.33/−0.39/−2.4/−2.0 %, exits 2398000/2062000/6481000/
5946000) while total flits stay conserved; the 3-vnet protocol relabel is
bit-identical on BOTH fabrics (V1 + C1s cross-checks), i.e. the gain is
pure fabric. W-only replay leaves RD_REQ idle (E1 semantics occupy
WIDE+WR_RSP only); reads mode (P3) is where the third channel earns its
keep. check_link_flits.py is 3ch-aware (per-pair aggregation + per-channel
breakdown, protocol auto-detect). Run dirs `log/aigcic_noc/trace/3ch_*`
(C1), `3chp_*` (protocol+3ch), `3chps_*` (protocol+shared).
**Option b (2025-12-01, design doc §11.5)**: the local hop is split per
channel too — one ExtLink per channel per controller (192 total; 64
netifs, deduped by ext_node in Network.py; Network.cc m_nodes derivation
deduped by controller, no-op for 1:1 topologies). Each NI gets one out
port per channel (independent 1 flit/cycle), each router one Local port
per channel. Trace events stay bit-identical (injection is
scheduler-driven; local ports were never the trace bottleneck). Fair
synthetic matrix (10k-cycle window, inj=0.99, R/W 20/80, completed tx):
3ch-vs-NOC dg UR **+96.6%** (126113 vs 64144), dg NB **+13.9%**
(215330 vs 189071), wh2 NB +30.1%, wh1 NB +29.9%, UR wh +5-7%.
Decomposition: the dg gain is mostly vnet0 DEPTH equalization — the
AIGCIC_3CH vnet0 (RD_REQ/GETX) was originally annotated "request" (CTRL
class, 1-slot VCs) while AIGCIC_NOC annotates ALL vnets "response"
(8-slot); under flit-datagram the 1-slot credit loop capped GETX at
0.123/cyc and the sequencer 256-outstanding closed loop dragged writes
down too (the earlier "NB dg −21%" was this annotation artifact, not a
fabric property). Fixed at the protocol level (vnet0="response",
rebuild required): dg reproduces the --buffers-per-ctrl-vc=8 numbers
exactly, wh reproduces the old numbers exactly (depth-insensitive),
trace bit-identical. The local-link split itself adds only +1.0% (UR)
/+5.5% (NB) on top. **Reverted as the default after measurement** (design
doc 11.5): the standing 3ch config is ONE shared ExtLink per controller
(structure 64/64/312, same local-port shape as AIGCIC_NOC, so the two
schemes differ only in the fabric parallel links + channel split); the
option-b ext_links loop is preserved in commit 67d3fdad8c (the two
shared-code dedups stay — no-ops at 1:1, latent-segfault defense), and
re-enabling needs no C++ change. 1-vs-3 ext_link delta (both sides at
protocol depth parity, first-party): only NB dg is material (+5.5%,
215330 vs 204183 -- the shared request port runs ~90% utilized at
0.897 tx/cyc/node); UR dg +1.0%, wh within ±1%, trace bit-identical.
Standing (1 ext_link) 3ch-vs-NOC numbers: dg UR +94.8% (124870 vs
64144), dg NB +8.0% (204183 vs 189071), wh2 UR +6.2% (41876 vs 39424),
wh2 NB +28.8% (70100 vs 54423), wh1 UR +5.8% (18277 vs 17270), wh1 NB
+29.1% (35344 vs 27383), trace −0.13~0% (bit-identical events). Run
dirs `log/aigcic_noc/3ch_optb/`, `3ch_vnet0resp/`, `3ch_sharedlocal/`.
Open-loop refresh (200k cycles, the synthetic default since 2025-12-02,
run dirs `log/aigcic_noc/3ch_ol200k/`, design doc 11.6): dg UR +86.6% /
dg NB +8.0% (fabric-limited, ~= closed-loop), but wh NB jumps to +87.2%
(wh2) / +82.4% (wh1) — the closed-loop 256-outstanding cap was masking
3CH's wormhole neighbor advantage (Little: closed throughput <= 256/RTT;
3CH's dir-door WB_ACK VC-pin backlog inflates RTT, while NOC sits below
the cap in both models); dg UR open is 4% below closed (the 256 window
acts as pacing that improves dg goodput). Report both injection models
when comparing fabrics.

AI-table comparison (2025-12-02, table v2 payloads, open-loop dg
defaults, 200k cycles, run dirs `log/aigcic_noc/3ch_tbl/`, design doc
11.7): 9 canonical `traffic/table/ai/*.tbl` scenarios, NOC vs 3CH.
Injection is identical on both sides (req flits equal bit-for-bit,
pacing-dominated); deltas are pure network acceptance. Fabric-bound
spread loads: moe_alltoall_uniform +38.6%, tp3 +31.4%, dp_hierarchical
+26.7%, llama3_4d +16.6%, pp4 +10.9% (NOC completion 72-90% with
5k-13k-cycle avg flit latency and 270k-750k un-acked lines at window
end; 3CH 95-100% at 13-2.7k cycles). Endpoint-bound loads: dp_ring
+1.1%, moe_hot +2.5% (the single hot controller's shared Local port is
the common wall — fabric parallelism cannot help). Below-saturation
loads (pd_push/pd_pull) are bit-identical (DMA pacing dominates).
llama3 drives 3CH's own WIDE channel to ~16 flits/cyc network-wide (95%
completion) — the structural ceiling when nearly all payload rides WIDE.

The fork-buffer read honours the router pipeline: a stored flit becomes
branch-readable only at `arrival + pipe_stages-1`
(`McPacketState::flit_ready_cycle`), so the engine does not bypass
`router_latency`. With that alignment the two shapes sit within ±1.2% — what
remains is the real tap transport (branch holds a Local out-VC and serialises
on the Local port; copybuf drains a parallel FIFO and never touches the
port). An earlier table (2 167k/1 822k/6 431k/5 888k vs 2 072k/1 779k/
6 318k/5 780k, branch "3.8–4.4% faster") was taken BEFORE the alignment and
reflected a 1-cycle-per-hop engine shortcut, not tap transport. Tap copies
are identical in both shapes (1067 / 830 / 2086 / 1849).

Historical (pre-removal, copy legs still present — NOT reproducible):
multicast off 2 313 000 / 1 971 000 / 6 621 000 / 6 069 000; engine+copybuf
2 306 000 / 1 954 000 / 6 627 000 / 6 050 000; branch tap 2 379 000 /
2 032 000 / 6 847 000 / 6 196 000; perflit 2 471 000 / 2 102 000 /
7 100 000 / 6 406 000.

No VC classes exist any more: trace injection is unconstrained
(`NetworkInterface::calculateVC` no longer restricts to even offsets), and a
branch takes a plain free out-VC of its vnet. `--enable-multicast` therefore
requires `vcs_per_vnet >= 2` (a branch must not share the primary's only
out-VC; `--allow-unsafe-vcs1` bypasses for analysis). The old
`--trace-mcast-replication` class machinery and the "even vcs" rationale are
historical; the vcs=1 experiment (4/4 windows, no deadlock, 2 757 000 /
2 349 000 / 8 098 000 / 7 553 000 with `--allow-unsafe-vcs1`) was run while
classes still existed and is kept in
`docs/multicast-reduction-router-impl.md` §6.1 as evidence, not a proof.

Tap delivery (`--trace-tap-real`, default true) — two shapes,
`--trace-tap-copy-mode` (driver default **`copybuf`**,
`--trace-tap-copybuf-depth=32`; `branch` is opt-in and requires
`--enable-multicast`):

* `branch` (opt-in): the copy rides the in-router multicast engine as
  an extra LOCAL branch of the tapped packet. It shares the fork buffer (no
  per-input-port FIFO), is admitted together with the packet, owns a real
  Local out-VC while sending and takes a normal unified-arbitration turn, so
  the copy is a first-class packet — visible to the NI and to every network
  stat. `--multicast-tap-abandon-cycles=N` (default 0 = never, lossless;
  N>0 is the only lossy path) drops a LOCAL branch that has put no flit on
  the wire yet and waited N cycles for a Local out-VC
  (`multicast_tap_branch_abandoned` / `multicast_tap_flits_dropped`). A
  branch that owns an out-VC is never abandoned (Garnet frees the VC only
  via the downstream TAIL free-signal). Requires `--enable-multicast`.
* `copybuf` (driver default, `--trace-tap-copybuf-depth=32`): the copy is cloned at
  hook time into the FIFO of the input port the stream arrived on, takes no
  out-VC / SA grant / credit, and is drained by the local out NI at one flit
  per buffer per cycle in parallel with the ordinary Local port. A full FIFO
  drops (counted), never back-pressures the primary. It is causally free
  accounting: with `--trace-tap-copybuf-depth=1` (34 copies dropped) the
  event stream and makespan are identical to the default depth, i.e. this shape
  reproduces no-tap timing bit for bit but does not model the copy as
  network traffic.

With the fork-buffer read pipeline aligned, the two shapes are within
±1.2% of each other (see the table above): what remains is the real
transport cost — a branch copy serialises on the Local port, a copybuf copy
drains a parallel FIFO.

`tap-shadow-fifo-design.md` holds the (unapproved) deeper fix that would
remove the copy-vs-primary leg coupling itself (router-internal per-VC copy
queue, 5 120 B/router at vcs=2).

**Dense windows `s8/s16/s32-layer-{a,b}` (2025-11-18).** Generated from
`s4` by `tools/trace_plan/scale_trace_window.py --base <s4 window>
--target-s {8,16,32} --out <window>` (rules: replicate `A16`/`M07`/`M08` and
the `M05` unicast legs, scale every other op's per-hop bytes, split fan-out
payloads to `--mcast-max-bytes`, default **2048 B = 16 flits**). Link bytes
scale exactly ×k (s8 ×2, s16 ×4, s32 ×8); `lclock_max` is unchanged
(392/339); rule-b injection occupancy `r0c5` = 121/238/473% (a) and
136/268/534% (b).

Canonical runner: `tools/run_dense_trace.sh <window>` passes
`--enable-multicast` explicitly and defaults to `TAP=branch` (the engine-on
reference column, NOT the driver default); `TAP=copybuf` is the sensitivity
column — write it to
`OUT=log/aigcic_noc/trace/dense_<win>-copybuf`, never the same dir as the
branch column; `SIM_CYCLES=200000000`. Reference makespans (engine on,
vcs_per_vnet=2, repeat=1, engine defaults `multicast_buffer_capacity=128`
/ `multicast_max_branches=32` since 2025-11-20 — see the root-cause note
below; measured under the pre-change driver latency/buffer defaults), all
validated (reconcile A–F PASS, per-link flits EXACT, lossless):

| window | branch (engine on) | copybuf | per-link flits |
|---|---|---|---|
| s4-layer-a | 6 502 000 | 6 439 000 | 47 636 |
| s4-layer-b | 5 928 000 | 5 891 000 | 42 904 |
| s8-layer-a | 11 709 000 | 11 590 000 | 94 562 |
| s8-layer-b | 10 857 000 | 10 777 000 | 85 504 |
| s16-layer-a | 22 997 000 | 22 990 000 | 188 485 |
| s16-layer-b | 20 693 000 | 21 271 000 | 170 775 |
| s32-layer-a | 43 881 000 | 43 063 000 | 376 589 |
| s32-layer-b | 40 975 000 | 41 848 000 | 341 325 |

(copybuf reproduces the old-default table bit-for-bit — zero admission
failures in that shape, so the raised limits change nothing; s4-a branch is
bit-identical too. Old-default (branches=8/capacity=64) branch numbers are
kept in spec §11.7 and `log/aigcic_noc/trace/dbg_s32b/old_br8cap64/`.)

Dense-window finding (spec §11.7): `multicast_max_packet_flits=32` is only
the hard admission cap — the usable cap is set by
`multicast_buffer_capacity` + `full_packet` atomic reservation, so packets
near the hard cap leave room for only ~2 residents and the third waits HOL;
at ≥s16 density the reservations stop draining and the port wedges (missing
`WINDOW_DONE`, `multicast_admission_failures` in the 10^5 while
`admitted==completed`, `active_packets/branches` stuck at 2/4). Hence the
2048 B fan-out cap.

s32-layer-b branch deadlock ROOT CAUSE (spec §11.8, 2025-11-20): NOT the
Local-out-VC tap coupling — the binders were `multicast_max_branches=8`
(a TABLE-WIDE cap on resident fork-buffer branches; plan-side demand at the
freeze reached 18 branches at r1c2) plus `multicast_buffer_capacity=64`
(residency turnover). full_packet refusal keeps the head flit in the input
VC without returning credit, closing an "input VC → fork-table reservation
→ out-VC → next input VC" cycle across the column SCC that the XY/dateline
flit-level channel order does not cover. Fix = default raise to 128/32 in
`configs/network/Network.py` (measured minimum: branches≥12 ∧ capacity≥128;
no code change). Probe discipline: a deadlocked run with a raised
`--garnet-deadlock-threshold` does NOT panic and exits 0 — judge by last
event tick + ARRIVE count, never by exit code. Nonzero
`multicast_admission_failures` alone is normal backpressure (retries):
`admitted == completed` and `tap_flits_dropped == 0` mean lossless.
* Garnet routers are event driven: an idle router runs NO pipeline cycles
  (no output arbitration, no in-network unit scans). Any code that makes
  work emittable from a REMOTE call chain must `schedule_wakeup` on the
  owning router. Found the hard way: `ReductionUnit::releaseResult` (the
  reduce-engine gate opened by the continuation's last after-dep ARRIVING
  at a different router) never woke the merge router — the result never
  emitted and the window wedged at zero flits. Baseline windows only
  survived by timing luck (ambient traffic kept waking the router for ~6k
  ticks after each release); a flit-sizing change (+1 header flit) shifted
  timings ~400k ticks and exposed it. The `stallCheck` watchdog fires at
  100k CYCLES (100M ticks) — useless for small windows; rerun with
  `--debug-flags=RubyNetwork` and grep `maybeFire rec <n>` instead.

Fork storage modes (2025-11-20, branch `private-fifo-fork`):
`--multicast-fork-mode=private` (spec §12.4) replaces the shared buffer's
join — one flit entry freed only when EVERY branch sent it — with a
per-branch private FIFO: each arriving flit is copied per live branch and a
branch's send frees only its own slot, so no fork entry has a conjunction
release and the only new wait edge (branch FIFO full -> input VC holds the
flit, no credit) vanishes when `S >= max_packet_flits`. vcs_per_vnet=1 scan
(`--allow-unsafe-vcs1`, CAP=128/B_MAX=32, 8 dense windows): `S=8` (which is
< L for the 15/16-flit dense packets) deadlocks 7/8 windows — the streaming
hold is a bounded conjunction again, and raising CAP to 512/4096 does not
help while copybuf taps (no LOCAL branch) pass; `S=16` and `S=0`
(auto) pass 8/8, A–F + per-link EXACT, lossless. Makespans at vcs=1 are
identical to `shared` on s4/s8 and ~3% faster on s32-a. Private mode does
NOT fix the br=8/cap=64 s32-b deadlock (freeze 4 153 000) — admission
refusal still pins the head, so §12.2 sizing and the 128/32 defaults stay
mandatory; default fork mode remains `shared`.

## 7. Planned next steps

* Cross-die vnet1/vnet3 activation is DONE (address-based die
  detection + source-row column-0 funnel). Remaining D2D work: an
  explicit die-to-die link latency/bandwidth model (currently ideal —
  one memory-controller latency at the proxy dir; flagged in
  AIGCIC_NOC-dir.sm).
* Possibly an exposure of `max_outstanding_requests` as a driver CLI
  option (currently hardcoded 256 in `configs/ruby/AIGCIC_NOC.py`).
* Trace replay (default trace `noc-trace-4x6-xy`): the reduce-merge point
  is now realized by the in-network reduction engine (branch
  `trace-reduce-producer`): the input unit at the merge owner stamps each
  member burst as a contributor (`ReductionPacketMeta`, per-operation
  `num_contributors`/`source_slot`, `red_result_route`), and the root
  emits the combined stream as the continuation on the same single hop
  (`--reduction-tree-from-plan` derives one root per merge owner with
  `children=*`; `RELAY act=REDUCE` is the realization event). Ops with
  external `afters` are gated (`result_gated`/`releaseResult`). Only the
  single-member after-hold point still uses `EJECT + tester re-inject`.
  Payload bytes are structural (zero-filled: Ruby flits carry no data
  payload), so this models the timing/topology, not the arithmetic. A
  router-internal combine buffer is still NOT approved (see
  `traffic/trace/noc-trace-4x6-xy/trace-replay-spec.md` §11).
