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
  `X86_MI_example`) get the same semantics if rebuilt.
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
  rw pir`; a legacy 3-column line `src dst pir` means W). The retired
  `--inj-vnet` no longer selects request types. The ready-made AI
  tables are all `W`; the `log/aigcic_noc/ai_workloads/` baselines were
  re-taken under these semantics (writes used to be fetch-on-write,
  4 msgs/access — older baselines are historical).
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
| `src/mem/ruby/network/garnet/` | instrumented stats (router residence, flit lifetime, network-part quantiles; src-NI door states `ni_src_{idle,xfer,busy}_cycles` + `ni_src_backlog_msgs` per (NI, vnet) — BUSY = no free out VC = credit backpressure, the saturation-at-the-door probe; idle+xfer+busy = run cycles ±1; analyzed FIRST in the report as per-router XFER/BUSY/IDLE matrices (one per vnet × controller kind, active-door aggregate + top-BUSY/backlog lists follow) |
| `src/mem/ruby/network/Network.cc` | flit-sizing rule (see above) |
| `perf_analysis/analyze_mesh_bw.py` | `stats.txt` → per-router bandwidth/latency report |
| `traffic/trace/noc-trace-4x6-xy/` | **default trace for trace replay** (`--synthetic=trace`): global row-then-col (XY) windows `s{1,4}-layer-{a,b}` + compiled `_plan/`; authoritative spec + baseline in `trace-replay-spec.md` (frozen premise: F17) |
| `traffic/trace/noc-trace-4x6/` | **legacy (col-first) trace — historical comparison only** (see the frozen rule in §2); its `trace-replay-spec.md` documents the legacy windows and stays the reference for reproducing them |
| `tools/trace_plan/compile_trace_plan.py` | plan compiler: EXACT reconciliation vs `links.csv`/`summary.json`, F16 edge classification, **F17 XY gate (default on)**, dateline/single-class CDG checks |
| `traffic_tables/ai/` | AI-workload traffic tables (ring/TP/PP all-reduce, MoE all-to-all, LLaMA-3 4D composite, prefill-decode KV transfer) for `--synthetic=table`; generator + scenario docs (`README.md`, 中文); reference runs in `log/aigcic_noc/ai_workloads/` |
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
# CDG / reconciliation / F17 all fatal on failure).  Optional in-router
# multicast replication: --trace-mcast-replication={off,serial,parallel}
# (default off; only same-axis fan-outs are replicated -- see the spec §11.6)
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s1-layer-a
./build/NULL_AIGCIC_NOC/gem5.opt -d log/aigcic_noc/trace/xy_s1-layer-a \
    configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=trace \
    --trace-plan=traffic/trace/noc-trace-4x6-xy/s1-layer-a/_plan/plan.txt \
    --trace-repeat=1 --sim-cycles=8000000 \
    --trace-event-log log/aigcic_noc/trace/xy_s1-layer-a/events.txt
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

Cross-die sweep baseline (README-NOC.md §6.4, VC=2, ideal D2D/DRAM):
throughput 0.430/0.452/0.475/0.410/0.262 pkts/cyc/node for cross-die
share 0/10/20/30/50%, peak at ~20%; bottleneck = the row E/W corridors
around columns 1-3 plus the funnel dir's single response-injection port
(vnet3 queueing explodes to ~1100 cycles at 50% while vnet1 stays at
~180). Pure-NoC latency stays at 10-13 cycle medians throughout.

**Trace-replay baseline (default trace `noc-trace-4x6-xy`, repeat=1,
XY turn mode — the current reference; legacy numbers are historical only):**

| window | rewrites | EJECT (all reduce merges) | drains | branch legs | makespan (ticks) |
|---|---|---|---|---|---|
| s1-layer-a | 2633 | 344 | 164 | 69 | 2 313 000 |
| s1-layer-b | 2080 | 344 | 164 | 49 | 1 971 000 |
| s4-layer-a | 6052 | 1421 | 701 | 73 | 6 621 000 |
| s4-layer-b | 5499 | 1421 | 701 | 49 | 6 069 000 |

These are the **current driver defaults** (`vcs_per_vnet=2`,
`router_latency=2`, `trace-mcast-replication=serial`,
`--trace-tap-copy-mode=copybuf`), i.e. tap copies never touch the Local
port; makespan is bit-identical to no-tap. The pre-copybuf reference
(`--trace-tap-copy-mode=perflit`, copies eject through the Local port)
was 2 471 000 / 2 102 000 / 7 100 000 / 6 406 000; the even older
vcs=1/latency=1/mcast-off table (2622/355/175/149 and 2 333 000 …) is
historical only.

multicast / unicast EJECT = 0 (all their turns are rewritten in-network).
In-router multicast replication defaults to **serial**
(`--trace-mcast-replication={off,serial,parallel}`); it requires
`--vcs-per-vnet >= 2` AND even (row legs own the even VC offsets of a vnet,
col legs the odd ones — the driver fatals otherwise). Class mapping is
**parallel-only**: `serial` grants one leg per cycle so a packet never waits
on both dimensions at once (no deadlock without classes, verified: serial +
cross-axis multi-flit + vcs=2 completes); `parallel` grants all legs in the
same cycle and therefore NEEDS the disjoint classes — cross-dimension
multi-flit replication without them deadlocks (measured on s4-layer-a/b).
Verified for all 4 windows × 3 modes at vcs=2 and 4: per-link flits
identical to `links.csv`, reconcile A–F PASS. **Driver defaults are now
`vcs_per_vnet=2`, `router_latency=2`, `trace-mcast-replication=serial`**
(2-stage router: a flit waits latency−1 cycles in the input VC before SA);
the old vcs=1/latency=1 numbers correspond to
`--vcs-per-vnet=1 --router-latency=1 --trace-mcast-replication=off`.
per-window compile gates: F17 `0 violation`, single-class CDG acyclic
(76 nodes / 111 edges), `links.csv` + `summary.json` EXACT.

**Tap delivery (`--trace-tap-real`, default true)** — see spec §11.4/§11.5:
the copy of a tapped stream is a real eject through the router's Local
output port into the dir NI. Three shapes exist, `--trace-tap-copy-mode`:

* `copybuf` (**default**, `--trace-tap-copybuf-depth=16`): the copy is
  cloned at hook time into the FIFO of the input port the stream arrived
  on, takes **no** copy leg / out-VC / SA grant / credit, and is read by
  the local out NI at one flit per buffer per cycle **in parallel** with
  the ordinary 1 flit/cycle Local port. A full FIFO drops (counted), never
  back-pressures the primary. Makespan is **bit-identical to no-tap**
  (`--no-trace-tap-real --trace-tap-copy-mode=packet`): measured
  2 313 000 / 1 971 000 / 6 621 000 / 6 069 000 ticks vs 6.4%/6.2%/6.8%/
  5.3% faster than the old perflit+tap reference (2 471 000 / 2 102 000 /
  7 100 000 / 6 406 000, now opt-in); event streams identical after
  dropping the `TAP*` accounting lines, `reconcile` A–F PASS on all four
  windows. Stats: `trace_tap_copy_buf_{delivered,delivered_bytes,dropped,
  max_occupancy,lat_total,lat_max,lat_mean}` (copies = 1067/830/2086/1849,
  lat_mean 1 cycle, peak FIFO occupancy 2, dropped 0). A copybuf run
  cannot be combined with `--no-trace-tap-real` or `--trace-tap-bw`.
* `perflit`: every copy flit is a standalone `HEAD_TAIL` packet riding a
  fresh Local out-VC (old reference; the Local port stays 1 flit/cycle).
  Measured 4/4 windows at vcs=1 (fidelity EXACT, A–F PASS), so the vcs>=2
  gate applies to `packet` only. Cost: dir `requestToDir` messages ×~1.6.
* `branch`: the copy rides the **in-router multicast engine** as an extra
  LOCAL branch of the tapped packet (`--enable-multicast` required; the
  copybuf/perflit/bw shapes are rejected). Shared fork buffer, then a real
  multi-flit packet through the Local output port with its own out-VC,
  credit and unified-arbitration turn — one VC per copy instead of one per
  flit, and no per-input-port FIFO. Same tap count/bytes as copybuf
  (1067/830/2086/1849 copies). Costs **2.4%–4.0% makespan** vs copybuf
  (2 379 000 / 2 032 000 / 6 847 000 / 6 196 000 vs 2 306 000 / 1 954 000 /
  6 627 000 / 6 050 000 with `--enable-multicast` in both columns): every
  tapped stream now enters the engine (packets admitted 427/349/793/711)
  and each copy serialises on the Local port instead of draining in
  parallel. `--multicast-tap-abandon-cycles=N` (default 0 = never, i.e.
  lossless; N>0 opts into the only lossy path): a LOCAL branch that has not sent a flit yet and
  is blocked N cycles waiting for a Local out-VC drops its remaining
  fork-buffer references (`multicast_tap_branch_abandoned` /
  `multicast_tap_flits_dropped`; in-network branches are never dropped,
  and a branch that already owns an out-VC keeps waiting for its TAIL
  credit — forcing it idle would desynchronise the downstream VC).
* `vcs_per_vnet=1` (no VC classes, i.e. `--trace-mcast-replication=serial`)
  is gated by `--enable-multicast` (class offsets would alias the next
  vnet's VC); `--allow-unsafe-vcs1` bypasses the gate for deadlock analysis.
  Measured at vcs=1, latency=2, 4/4 windows × copybuf+branch: **no
  deadlock observed**, reconcile A–F PASS + per-link flits EXACT; makespan
  off/copybuf/branch = 2 757 000/2 720 000/2 870 000 (s1-layer-a),
  2 349 000/2 318 000/2 421 000 (s1-layer-b), 8 098 000/8 202 000/8 516 000
  (s4-layer-a), 7 553 000/7 503 000/7 838 000 (s4-layer-b). Contention is
  real (branch out-VC waits 3057 / credit stalls 3365 on s4-layer-a) but no
  cycle closed: 0 admission failures, 0 abandoned branches. The gate stays
  (classes would alias; Local-branch-vs-EJECT hold-and-wait is not proven
  deadlock-free). See `docs/multicast-reduction-router-impl.md` §6.1.
* `packet`: the copy is one multi-flit packet, so its Local out-VC stays
  busy until the copy's TAIL. At `vcs_per_vnet=1` this closes a deadlock
  loop (Local channel ↦ network channel ↦ Local) — measured **3 of 4
  windows deadlock**, so the driver fatals at vcs=1 with `packet`
  (escape hatch `--allow-unsafe-vcs1`, analysis only). Also the shape to
  pass together with `--no-trace-tap-real` for the no-tap baseline.

`--trace-tap-bw=N` (default 0, perflit only) adds N **extra tap-copy
slots** to the Local port: a port cycle then carries 1 ordinary flit
(data/EJECT/in-network hops, never delayed by a copy) + up to N copies
(SA `arbitrate_outports` → crossbar → Local ext link → dir NI admission
all widened). Measured: mixed 1+N cycles really happen, peak grants
1+N is never reached above 2 because SA-I issues one request per inport
per output per cycle, and it buys no makespan (taps are ~1 per 100k
cycles per router) — `--trace-tap-bw` is a mechanism demo, not a win.

`tap-shadow-fifo-design.md` holds the (unapproved) deeper fix that would
remove the copy-vs-primary leg coupling itself (router-internal per-VC copy
queue, 5 120 B/router at vcs=2).

## 7. Planned next steps

* Cross-die vnet1/vnet3 activation is DONE (address-based die
  detection + source-row column-0 funnel). Remaining D2D work: an
  explicit die-to-die link latency/bandwidth model (currently ideal —
  one memory-controller latency at the proxy dir; flagged in
  AIGCIC_NOC-dir.sm).
* Possibly an exposure of `max_outstanding_requests` as a driver CLI
  option (currently hardcoded 256 in `configs/ruby/AIGCIC_NOC.py`).
* Trace replay (default trace `noc-trace-4x6-xy`): the only remaining
  message-internal `EJECT + tester re-inject` source is the reduce
  merge / after-hold point ([A1] approximation). Removing it needs a
  router-internal combine buffer — evaluated but **not approved** (see
  `traffic/trace/noc-trace-4x6-xy/trace-replay-spec.md` §11: temp buffer on
  the output side, credit ownership, pool sizing 18 432 B ≈ 144 flits
  worst-case per router, CDG graph extension). Do not implement it
  without explicit user approval.
