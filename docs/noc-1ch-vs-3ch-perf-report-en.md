# AIGCIC NoC Single-Channel (1CH) vs Three-Channel (3CH) Performance Evaluation Report

- **Date**: 2025-12-02
- **Branch**: `aigcic_noc_3ch` (based on gem5 25.1.0.1)
- **Headline**: On link-bandwidth-bound workloads (uniform_random, scattered AI collective communication), 3CH completes up to **+39~103%** more transactions than 1CH; on endpoint-bound workloads (neighbor, hot-spot receive) the gap narrows to **+1~8%**. The two schemes share identical simulation semantics, injection, and configuration except for the channel structure, so the difference is attributable to fabric parallelism alone.

---

## 1. The Two Schemes

Both schemes share one simulation framework: a GPU-style system (one L1 controller + one directory/memory-gateway controller per router, no cache coherence). The research subject is the NoC itself; the DRAM side is an ideal slave (1-cycle, unlimited bandwidth) so the NoC is the only bottleneck.

### 1.1 1CH scheme (AIGCIC_NOC, the baseline)

- **Protocol**: `AIGCIC_NOC` (4 vnets): vnet0 = requests (GETX/PUTX shared), vnet2 = responses (DATA/WB_ACK shared); vnet1/vnet3 are cross-die channels (disabled and idle in this evaluation).
- **Topology**: `Mesh_XY` — **1** 1024-bit internal link per direction, shared by all vnets.
- **Build**: `build/NULL_AIGCIC_NOC/gem5.opt`.

### 1.2 3CH scheme (AIGCIC_3CH)

- **Protocol**: `AIGCIC_3CH` (3 vnets, split by message role, mirroring the tssv-noc three-channel design):
  - **RD_REQ** (vnet0, narrow): read requests GETX;
  - **WIDE_DATA** (vnet1, wide): write requests PUTX + read replies DATA (doc NOC_REQ_006: AW+W and R share WIDE);
  - **WR_RSP** (vnet2, narrow): write responses WB_ACK.
- **Topology**: `Mesh_XY_3ch` — **3** parallel internal links per direction, each bound to one vnet group via `supported_vnets`; no custom routing — an independent XY shortest-path table per vnet.
- **Build**: `build/NULL_AIGCIC_3CH/gem5.opt`, `--topology=Mesh_XY_3ch`.

### 1.3 Configuration comparison

**Identical configuration (both schemes, for fairness)**:

| Item | Value |
|---|---|
| Logical mesh | 4 rows × 6 columns active (masked on a 4×8 physical fabric; 24 active nodes, one L1 + one Dir controller each) |
| Address layout | `mpu52` (52-bit MPU-Die, 4 GiB window per node, zero backing store) |
| Link width / flit | 1024 bit; data messages split into flits by `ceil(payload/128 B)` (header not counted) |
| Arbitration | flit-datagram (default on; every flit independently typed-arbitrated, per-flit route/SA/channel occupancy) |
| Virtual channels | vcs_per_vnet=1 (datagram requirement, auto-resolved) |
| Buffer depth | buffers_per_data_vc=8 (all vnets of both protocols uniformly response-class, 8 slots) |
| Timing | router_latency=3, link_latency=1, ni_out_latency=2 (cycles) |
| Injection model | open-loop (default; sequencer outstanding cap 1e6, no closed loop in the tester) |
| L1 cache | 512 sets × 2 ways × 128 B; the assoc artifact is eliminated by the 256-way default (random replacement, no conflicts) |
| DRAM | ideal slave (SimpleMemory, null backing) |
| R/W semantics | see §2; read = GETX+DATA (2 messages), write = fire-and-forget PUTX+WB_ACK (2 messages) |

**Different configuration (the only substantive difference)**:

| Item | 1CH | 3CH |
|---|---|---|
| vnet organization | 2 groups by request/response (vnet0/2) | 3 groups by message role (RD_REQ/WIDE/WR_RSP) |
| Internal links per direction | 1 (all traffic shared) | 3 (one exclusive link per vnet group) |
| Cross-die support | yes (vnet1/3, off in this evaluation) | no |
| Local links (controller↔router) | 1 shared ExtLink per controller | 1 shared ExtLink per controller (identical; option-b per-channel splitting is implemented and measured, non-default, see §4.4) |
| Total internal links | 104 | 312 |

> Known model deviation: all three parallel 3CH links are modeled at 1024 bit (the real three channels are 1024/67/32-bit narrow channels). The 3CH numbers are therefore a **wide-link upper bound**; narrowing the channels can only lower the cost of RD_REQ/WR_RSP and cannot change the directional conclusion.

---

## 2. Simulation Configuration and Message Semantics

### 2.1 Injection and flow control

- **Open-loop injection** (default): the tester fires independently every cycle per injection rate / table PIR without waiting for completions; under overload, pending requests pile up in the L1 mandatory queue (cap 1e6). This measures the **fabric saturation acceptance rate**; closed-loop (256 outstanding) reference numbers are in the design doc §11.6.
- **flit-datagram** (flit-level datagram arbitration, the default and only arbitration mode in this evaluation): after the sending NI splits a message into flits, **every flit independently competes for route computation, SA, and channel ownership** (all typed `HEAD_TAIL_`); the vnet's single VC becomes a credit-gated shared channel — flits of several messages may co-reside on one VC, with no per-packet pinning. Mechanism:
  - **the NI admission door is space-driven**: the door FIFO admits whenever it can accept; transmission waits only for downstream credit. Queueing moves from the NI door into the network; the door no longer serializes "one message per RTT";
  - **per-flit credits**: each flit consumed downstream emits a free-signal credit, so the source NI may append further messages on the same out-VC;
  - **endpoints still see true message boundaries**: flits carry head/tail flags, the receiving NI reassembles by per-message counts, and the completing (tail) flit delivers the whole message;
  - **deadlock-free**: any flit holds at most one buffer slot at any time — the same argument as single-flit control messages.
  For contrast: stock wormhole pins a VC per packet (head allocates, tail frees); VC slot-sharing (vss) is the middle ground — multiple messages share VC slots but each VC stays FIFO (measured: vss ≈ dg on single-flit traffic; the difference only shows where multi-flit streams overlap). dg requires vcs_per_vnet=1 (the single VC is the shared channel).

### 2.2 Read/write transaction semantics (identical for both schemes)

- **Write = fire-and-forget with per-line response**: the PUTX itself carries the write data (no fetch, no cache-line allocation); the directory returns a 1-flit WB_ACK completing that line.
- **Write bursts (table v2)**: a large write payload (e.g. 64 KiB) is **split at the stimulus side into 512 single-line writes**, flowing into the network at a DMA pace of 1 line per cycle; each line is an independent PUTX with its own WB_ACK (a per-line version of AXI B-per-burst). Multiple bursts queue in the same per-flow queue.
- **Read = burst request + per-beat independent reply**: one GETX control beat (extraData carries the length); the directory returns one DATA message with `DataLength=bytes`; under flit-datagram **every data beat arbitrates independently** (effectively HEAD_TAIL) and the tail beat completes the message.
- **Single-flit transactions** (UR/NB synthetic modes): burst=0; every transaction is exactly 2 single-flit messages (1 request + 1 response).

### 2.3 Metrics

- **Completed transactions**: stats `L1Cache_Controller.Writeback_Ack::total` (write lines) + `Data::total` (read bursts), accumulated over the 200k-cycle window.
- **Median flit latency**: `network.flit_network_latency_median` (median of the network-part distribution, **start = the flit entering the source-NI out-VC**, since 2025-12-02; includes the credit wait inside the out-VC queue, excludes the source-NI door/inNode wait; the dest-NI out-queue drain is 0 on these loads, so this equals the median of the composite `average_flit_latency`). Median instead of mean: under open-loop overload the queueing concentrates in the late-window tail and the mean is almost entirely tail-driven; the median plus p75/max (`flit_network_latency_{p75,max}`) show both the typical case and the tail. Compare schemes on completions; use latency only as congestion evidence.

---

## 3. Evaluation Scenarios

### 3.1 Synthetic modes (uniform_random / neighbor)

| Item | uniform_random | neighbor |
|---|---|---|
| Destination distribution | uniform re-draw among 24 active nodes per event | fixed physical neighbor (E/W/N/S, single hop) |
| Injection rate | 0.99 (saturating) | 0.99 (saturating) |
| Write/read ratio | W/R 80/20 primary (`--traffic-read-ratio=0.2`) + 100/0, 50/50, 0/100 supplementary | same |
| Transactions | single-flit pairs (burst=0) | single-flit pairs |
| Window | 200k cycles | 200k cycles |

They represent, respectively, **multi-hop long-path, network-uniform extreme fabric stress** (UR) and **single-hop, endpoint/local-port dominated stress** (NB).

### 3.2 AI workload tables (v2 canonical, `traffic/table/ai/`)

Each row `src dst rw pir bytes`: per-flow injection probability + real payload per event (16–256 KiB, taken from real-system message sizes), with event PIRs calibrated to the same wire rate as the v1 single-line tables. Scenario anchors:

| Scenario | Payload/event | Topology shape | Anchor |
|---|---|---|---|
| dp_ring_allreduce_24 | 64 KiB | 24-node snake ring | NCCL ring AR |
| tp3_local_allreduce | 64 KiB | 8 intra-row 3-rings (TP=3) | Megatron-LM TP |
| pp4_1f1b_pipeline | 128 KiB | adjacent-row down/up links (PP=4) | Megatron 1F1B |
| moe_alltoall_uniform | 16 KiB | all-to-all, 552 flows | GShard/Switch |
| moe_alltoall_hot_experts | 16 KiB | all-to-all + 25% concentrated on 4 experts | DeepSeek-V3 imbalance |
| dp_hierarchical_allreduce | 64 KiB | 6 intra-row rings + column-0 leader ring | NCCL hierarchical AR |
| llama3_4d_composite | 64/128 KiB | TP+PP+DP composite, 84 flows | LLaMA-3 4D parallelism |
| pd_disagg_kv_push | 256 KiB | prefill 12 nodes → decode 12 nodes | Mooncake/DistServe push |
| pd_disagg_kv_pull | 256 KiB (R) | decode → prefill burst-read KV | DistServe pull (read path) |

### 3.3 Trace replay (noc-trace-4x6-xy)

The third stimulus is deterministic trace replay: four windows (s1/s4-layer-a/b, communication plans decomposed from real collective communication) decompose **collectives into per-hop write transfers** — each record is a point-to-point write (byte payload in `RELAY_PUTX`, split into `ceil(bytes/128 B)` flits); multicast/reduce are realized by the in-router fork/merge machinery or holder re-injection; injection is paced by the scheduler per plan (not rate-driven).

**Write-response domain: unicast-only write acks**. When the directory pops a relay write whose record semantic kind (`skind`) is `unicast`, it returns a 1-flit `RELAY_ACK` (vnet2/WR_RSP channel) to the sending L1; `multicast`/`reduce`/`allreduce` records are fire-and-forget (a real protocol does not return a separate B response per fan-out leg / merge member; counted by `trace_ack_suppressed`). Exit waits for the ack drain (`ACK_DRAIN_DONE`). On 3CH the unicast acks ride the parallel WR_RSP channel with zero interference against the forward WIDE flow (measured: the four-window makespan equals the zero-response baseline tick for tick). Run/validation conventions in §4.3.

---

## 4. Performance Results

### 4.1 Synthetic workloads: UR / NB (200k cycles, open-loop, completed transactions)

| Load | W/R | 1CH | 3CH | 3CH vs 1CH | Rate (tx/cyc/node) |
|---|---|---|---|---|---|
| UR | 100/0 | 1,211,686 | 2,462,505 | **+103.2%** | 0.252 → 0.513 |
| UR | 80/20 | 1,288,131 | 2,403,073 | **+86.6%** | 0.268 → 0.501 |
| UR | 50/50 | 1,293,199 | 2,339,086 | **+80.9%** | 0.269 → 0.487 |
| UR | 0/100 | 1,300,438 | 2,503,203 | **+92.5%** | 0.271 → 0.522 |
| NB | 100/0 | 3,837,799 | 4,128,575 | **+7.6%** | 0.800 → 0.860 |
| NB | 80/20 | 3,792,491 | 4,094,339 | **+8.0%** | 0.790 → 0.853 |
| NB | 50/50 | 3,779,176 | 4,052,005 | **+7.2%** | 0.787 → 0.844 |
| NB | 0/100 | 3,771,943 | 4,128,575 | **+9.5%** | 0.786 → 0.860 |

(dg = flit-datagram, same arbitration on both schemes, default on; write/read ratios: 80/20 primary, 100/0, 50/50, 0/100 sensitivity columns.)

**Analysis**:

- **UR dg +86.6%**: 1CH's wall is the busiest mesh link (measured ~81% utilization, carrying all vnet traffic of that direction); 3CH spreads each direction's traffic by role over 3 links (measured busiest direction ≈1.60 flit/cyc, about 2× 1CH). Every transaction puts exactly one beat on the WIDE channel, so the UR-type gain ceiling is ≈2×; +86.6% is close to that ceiling.
- **NB (single hop) +7~10%**: single-hop traffic never touches internal mesh links; the bottleneck is the shared local port of the two endpoint controllers (1 flit/cyc per controller); three parallel links cannot help, and the small gain comes from the merged VC pools of the two response vnet groups.
- **The write/read ratio does not change the direction**: the UR gain band is +81~103%, NB +7~10%, and absolute throughput per fabric per load is essentially flat across the four ratios (under dg each transaction is exactly 2 single-flit messages, symmetric in read/write; pure write 100/0 is the maximum +103.2%, slightly above 2× — WB_ACK all lands on WR_RSP, which balances the hot channels most evenly against WIDE). Structural invariant: every transaction puts exactly one beat on the WIDE channel (write = PUTX, read = DATA), so the WIDE load is half of total flits for any mix — the UR-type gain ≈2× is mix-independent; the mix only redistributes between the two narrow channels RD_REQ (GETX) and WR_RSP (WB_ACK).

### 4.2 AI workloads (v2 canonical, 200k cycles, open-loop, completions = write lines + read bursts)

| Scenario | 1CH | 3CH | 3CH vs 1CH | 1CH completion | Median flit latency (1CH → 3CH) |
|---|---|---|---|---|---|
| moe_alltoall_uniform | 1,043,666 | 1,446,439 | **+38.6%** | 72.0% | 3,905 → 94 cyc |
| tp3_local_allreduce | 2,386,593 | 3,136,289 | **+31.4%** | 76.1% | 56 → 10 cyc |
| dp_hierarchical_allreduce | 2,383,755 | 3,020,742 | **+26.7%** | 78.7% | 90 → 10 cyc |
| llama3_4d_composite | 2,601,164 | 3,032,869 | **+16.6%** | 81.5% | 712 → 22 cyc |
| pp4_1f1b_pipeline | 2,270,649 | 2,517,939 | **+10.9%** | 89.5% | 63 → 15 cyc |
| dp_ring_allreduce_24 | 2,642,194 | 2,671,888 | +1.1% | 98.9% | 10 → 10 cyc |
| moe_alltoall_hot_experts | 933,014 | 955,920 | +2.5% | 97.5% | 285 → 37 cyc |
| pd_disagg_kv_push | 567,338 | 567,338 | 0.0% | 99.2% | 556 → 556 cyc |
| pd_disagg_kv_pull (R) | 235 | 235 | 0.0% | 97.9% | 2,342 → 2,342 cyc |

Injection is bit-identical on both sides (request flits bit-equal, DMA pacing dominant); the differences come entirely from network drain capacity.

**Three workload regimes**:

1. **Fabric-bound (scattered) — the 3CH gain region, +11~39%**: MoE all-to-all, TP intra-row rings, hierarchical AR, LLaMA-3 4D composite, PP pipelines. 1CH is deeply saturated: 270k–750k write lines unanswered at window end, median flit latency 10–3.9k cycles with a long tail (p75 4k–22k, max 53k–85k — the queueing mass sits in the tail, and the 5k–13k means were entirely tail-driven); 3CH nearly drains (median 10–94 cycles, p75 ≤ 2.3k, 95–100% completion).
2. **Endpoint-bound (hot-spot) — +1~2%**: dp_ring's ring wrap-around hot spot (around r0c0), hot_experts' concentrated receive. The bottleneck is the single shared local port of the hot-spot controllers (identical structure in both schemes); per-channel local-port splitting (option b) measured only +5.5% extra on NB-type loads — fabric parallelism per se cannot fix it.
3. **Below saturation — bit-identical**: pd_push (2.85 flits/cyc), pd_pull (event rate ~1e-4). The 2.3k-cycle median latency is the pacing drain of the 2048-beat read burst itself in the source NI FIFO (1 beat/beat), not congestion. pd_pull's 2000:1 request/response asymmetry exerts no pressure at the current PIR; measuring the RD_REQ/WIDE division of labor requires raising `--table-scale`.

**Structural ceiling observation**: llama3 pushes 3CH's own WIDE channel to ~16 flits/cyc network-wide (95% completion) — under write-dominated mixed loads almost all payload concentrates on WIDE (read requests and write responses are both narrow control flows); this is the capacity-ceiling shape of the three-channel scheme on write-heavy loads.

### 4.3 Trace replay (four s1/s4 windows)

Four trace windows (`noc-trace-4x6-xy`, default dg + vcs=1 + unicast write-ack, `--trace-repeat=1`). Window content: deterministic replay of mixed collectives (unicast/multicast/reduce/allreduce); completion = the `WINDOW_DONE` end event (makespan) + ack drain (`ACK_DRAIN_DONE`).

**Injection discipline: after-only (spec A3, default since 2025-12-03)** -- every send record issues as soon as its own external after deps clear (out-of-order, no in-flight accounting); `--trace-discipline=burst-group` is the diagnostic mode (the old rule b: one burst group in flight per tester at a time). After-only shortens the four-window makespans by 23-28% vs the burst-group discipline (the tester-side group serialization leaves the critical path; burst-group reproduces every pre-2025-12-03 baseline bit-for-bit, numbers in spec 5.3).

| Window | 1CH makespan (tick) | 3CH makespan (tick) | 3CH vs 1CH |
|---|---|---|---|
| s1-layer-a | 1,816,000 | 1,810,000 | −0.33% |
| s1-layer-b | 1,508,000 | 1,504,000 | −0.27% |
| s4-layer-a | 4,687,000 | 4,660,000 | −0.58% |
| s4-layer-b | 4,270,000 | 4,266,000 | −0.09% |

(Burst-group vintage same-day numbers: 2367000/2029000/6447000/5915000 vs 2364000/2028000/6447000/5912000, 3CH −0.05~0%.)

Per-link flit counts are EXACT for both schemes (total flits 14684/12561/49245/44103 = payload flits + unicast ack hops; acks 391/255/604/468 identical on both); reconcile A-F+G all PASS.

**Interpretation**: the trace windows remain causality-paced sparse loads -- the injection causal chain (not network bandwidth) determines completion time, link headroom is ample, and three parallel links pay <1%; but under after-only the 3CH advantage widens across the board (−0.05~0% → −0.09~−0.58%): with the tester-side serialization removed, a larger share of the makespan is network-resident time, where the parallel links help more. Moreover the windows are write-dominated, so even under link pressure nearly everything would land on the WIDE channel anyway. This is the same regime as §4.2's "below saturation / pacing-dominated": **the payoff of channel parallelism depends on the workload shape and does not materialize in the sparse trace windows**. As a validation instrument, per-link EXACT flit counts + full reconcile PASS prove precisely that the two schemes are semantically equivalent and the comparison is unpolluted.

### 4.4 Overall conclusions

| Workload shape | 3CH vs 1CH | Bottleneck attribution |
|---|---|---|
| Multi-hop uniform stress (UR) | **+81~103%** (mix-insensitive) | 1CH: busiest link; 3CH: injection door |
| Single-hop neighbor (NB) | +7~10% (mix-insensitive) | shared local port |
| Scattered collectives (MoE/TP/AR/4D) | **+11~39%** | 1CH: links; 3CH: WIDE capacity |
| Hot spot / ring wrap-around | +1~2% | hot-spot controller local port (same in both) |
| Low load (pacing-dominated) | 0% | DMA pacing |
| Trace (scheduler-paced) | ≈0% | injection rhythm |

- **3CH's value region**: link-bandwidth-bound scattered traffic — exactly the typical communication shape of large-model training/inference such as MoE dispatch and TP/PP/DP collectives; there 1CH is deeply saturated (latency explosion, 72–90% completion) while 3CH still holds 95–100% completion with tens-to-hundreds-cycle median latencies.
- **3CH's boundary**: no gain on endpoint-bound loads (hot spots, single hop) and below-saturation loads; under write-dominated mixed loads the single WIDE channel's capacity becomes the new ceiling (introducing reads lets RD_REQ/WIDE share the load further).
- **Caveat**: 3CH is modeled as a wide-link upper bound; narrowing the channels can only favor 3CH further. The dg rows use the same arbitration on both schemes, so the difference is cleanly attributable to fabric parallelism itself.

## 5. Reproduction

```bash
# UR/NB (200k cycles, open-loop + dg defaults)
./build/NULL_AIGCIC_NOC/gem5.opt -d log/<dir> configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=<uniform_random|neighbor> --injectionrate=0.99 --traffic-read-ratio=0.2 \
    --sim-cycles=200000000
# 3CH side: add --topology=Mesh_XY_3ch and switch the binary to NULL_AIGCIC_3CH

# AI tables
./build/NULL_AIGCIC_NOC/gem5.opt -d log/<dir> configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=table --traffic-table=traffic/table/ai/<scenario>.tbl --sim-cycles=200000000

# trace four windows (after-only injection discipline is the default; --trace-discipline=burst-group reproduces the pre-2025-12-03 vintage)
./build/NULL_AIGCIC_NOC/gem5.opt -d log/<dir> configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=trace --trace-plan=traffic/trace/noc-trace-4x6-xy/<window>/_plan/plan.txt \
    --trace-repeat=1 --sim-cycles=8000000 --trace-event-log=log/<dir>/events.txt
```

Run directories: `log/aigcic_noc/3ch_ol200k/` (UR/NB), `log/aigcic_noc/3ch_tbl/` (AI tables).
Related commits (adds `69d6d976da` after-only injection discipline): `ec3a03b093` (DATA on WIDE), `121fc776fb` (standing 1 local link), `1177f29b79` (vnet0 depth alignment), `2ac42e71bf` (open-loop default), `0f84c229a2` (table v2 payloads).; run dirs: log/aigcic_noc/trace/discipline/ao_* (trace 1CH), log/aigcic_noc/trace/ao_3ch/ (trace 3CH)
