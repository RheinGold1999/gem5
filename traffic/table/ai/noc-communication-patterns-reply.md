# NoC Communication Patterns Questionnaire

- **For:** system, modeling and software teams who will build systems on NoCs from this generator
- **From:** Adam Von Ancken, NoC team
- **Send your answers to:** Juntan Zhang
- **Version:** Draft 0.4, 28 October 2026
- **Please reply by:** ______________

| Your name     | Team     | Date   | Applications your answers cover         |
|---------------|----------|--------|-----------------------------------------|
|  | Chip architecture, with the modeling team |  | Two applications, decode only (prefill not counted). Qwen3.5-35B-A3B with 8-bit weights on one NoC. DeepSeek-V4.1-Flash with 4-bit weights on up to 8 NoCs in one machine, one NoC per card, expert-parallel: each request's attention on its own NoC with its projections split over the 8, and 48 of the 384 experts on each NoC. For latency-critical requests the same model can also run tensor-parallel over the 8 NoCs; we give its figures only where it differs (Q3). Both run in a latency-critical mode and in a throughput mode with many requests at once. They are from our roofline-based analytical model, both at our reference operating point (see the reading guide). |

| Reading guide |
|---|
| **Terms.** A participant is one processing element. One NoC is a 4 × 7 array of nodes, one participant at each. A NoC with defective nodes runs as a 4 × 6 logical array, one node of each row disabled; a NoC with none runs all 4 × 7 (Q10, item 4). We give our figures for the 4 × 6 case, the typical one: 24 participants on the logical array. Hops and latencies are on the physical array, where a row's operations may pass through the row's disabled node. Several row operations have their root at the same end of every row; we call the participant there the row-end participant. Several NoCs are joined through bridges; the participants that bridge to other NoCs are, in our placement, row-end participants. **Deployments.** One NoC: Qwen3.5-35B-A3B, the whole model on one NoC; nothing crosses a bridge. Up to 8 NoCs in one machine, one per card. Tensor-parallel: each layer's weights split over the 8 NoCs; every layer ends with all-reduces across them. Expert-parallel: each request's attention runs on its own NoC with its projections split over the 8; each expert lives on one NoC, and the tokens travel to their experts and back (dispatch and combine). Our tables answer for one NoC; where the tensor- and expert-parallel deployments differ, we add their figures. **Confidence.** Each answer ends with your H, M or L: H for figures from our roofline-based analytical model, which describe the heavier workload; M for counts from our hand account, for the expert-parallel deployment's figures from the same model, and for the requirements we derive; L for estimates and guesses. **Operating point.** Unless a note says otherwise, figures are for decode at our reference operating point for latency-critical requests. Message sizes grow in proportion to the tokens a step processes, up to twice as large in other latency-critical settings and up to 8 times in the throughput mode; counts per step stay about the same. **Units.** Times in µs, sizes in bytes, throughput in GB/s. The NoC runs at 1 GHz, so one NoC cycle is 1 ns, that is 0.001 µs. Prefill is not counted. |

## 1. Why we are asking

We are building a generator for networks-on-chip (NoCs) laid out as a 2-D array of nodes. Its
NoCs carry data between the components of a system, and must run MPI-style communication well:
point-to-point messages, one-sided reads and writes, and collective operations.

We size each NoC (its links, and the ports where components attach to it) from what your
applications need from these operations. So we ask what you need at the interface: which
operations your applications use, how much, with what message sizes, and how fast each must be.
We do not ask how the operations are implemented, and we do not ask about the components
attached to the NoC.

**Only Part 1 is essential.** It asks for the mix of operations, their latency and throughput
targets, and what communication across several NoCs needs. These matter most. Part 2 is
optional: tell us what you can, and skip the rest.

Many of our decisions turn on whether a share is above or below a few percent. So a coarse
answer, such as "under 1%" or "5–10%", is enough for most questions.

Thank you for your help.

## 2. How to answer

- **Answer Part 1 (Q1 to Q3) first, even roughly.** It is what we need most.
- **Part 2 (Q4 to Q11) is optional.** Answer what you can answer easily, and skip what you
  don't know. Don't hold up your reply for it: send Part 1 first, and Part 2 later if you like.
- **Fill in your answers in this file** and send it back to Juntan Zhang. It is a Markdown file:
  plain text that any text editor can open, and many editors can also show it formatted.
- Write your answers in the empty table cells, after each "Answer:", and in the blanks (____).
  Mark a box by changing `[ ]` to `[x]`.
- In a table, write between the `|` characters, keep each row on one line, and don't type `|`
  inside an answer. If an answer is too long for a cell, write it under the table and start it
  with the question number.
- Keep the questions, headings and tables as they are, in the same order, so that we can compare
  your copy with ours. A partly filled-in file is welcome: send what you have, and the rest later.
- Give message sizes in bytes, times in microseconds (µs) and throughput in GB/s.
- Ranges and estimates are welcome, for example "10–30%". A rough answer soon is worth more
  than a precise answer later.
- Give each answer a confidence: **H** (measured, or from a performance model), **M** (an
  informed estimate) or **L** (a guess).
- "Unknown" is a useful answer. If you know who would know, tell us.
- Answer for the applications you expect to run over the NoC. If two applications differ a lot,
  copy the tables that differ and answer them for each.
- Each team can answer separately. Where teams disagree, we want to see both answers.

## 3. Terms

- **NoC**: the network this questionnaire is about. It carries data between the components
  attached to it.
- **Participant**: a component that calls a communication operation, like an MPI rank.
  Participants sit at the nodes of the NoC's 2-D array.
- **Group**: the participants that take part in one operation (in MPI, a communicator). It can be
  every participant, or a subset.
- **Message size**: for point-to-point and one-sided operations, the bytes transferred. For a
  collective, the size of the buffer each participant passes to the call: for example, the
  vector each participant contributes to an all-reduce.
- **Latency**: the time from the first participant's call until every participant has completed
  the operation.
- **Throughput**: the message size divided by the operation's latency, per participant. For
  example, an all-reduce of a 1 MB vector that completes in 10 µs has a throughput of 100 GB/s.
- **Units**: 1 KB = 1,024 bytes, 1 MB = 1,024 KB, 1 GB/s = 10⁹ bytes per second.

**Operations** used in the questions, with their MPI names:

| Operation | MPI name | What happens |
|---|---|---|
| Send / receive | MPI_Send, MPI_Recv | One participant sends a message to another. |
| Neighbour exchange | MPI_Neighbor_alltoall | Each participant exchanges messages with its neighbours in a grid. |
| Put | MPI_Put | One participant writes into another's memory. |
| Get | MPI_Get | One participant reads from another's memory. |
| Accumulate | MPI_Accumulate | One participant combines data into another's memory (for example, adds to it). |
| Atomic fetch-and-op, compare-and-swap | MPI_Fetch_and_op, MPI_Compare_and_swap | One participant updates a value in another's memory and gets the old value back. |
| Broadcast | MPI_Bcast | One participant sends the same data to every participant in the group. |
| Scatter | MPI_Scatter | One participant sends different data to each participant. |
| Gather | MPI_Gather | Every participant sends different data to one participant. |
| Reduce | MPI_Reduce | Every participant's data is combined (sum, max, min), and one participant gets the result. |
| All-reduce | MPI_Allreduce | Every participant gets the combination of every participant's data. |
| Reduce-scatter | MPI_Reduce_scatter | Every participant gets its own part of the combined data. |
| All-gather | MPI_Allgather | Every participant gets every participant's data. |
| All-to-all | MPI_Alltoall | Every participant sends different data, of the same size, to every other participant. |
| All-to-all, uneven | MPI_Alltoallv | Every participant sends different amounts to different participants, decided at run time. |
| Scan | MPI_Scan | Every participant gets the combination of its own data and that of the participants before it. |
| Barrier | MPI_Barrier | No participant continues until every participant has called it. |

## 4. Part 1: essential

### Q1 Which operations do your applications use, and how much?

- **Share of communication time**: of all the time your applications spend communicating, the
  share spent in this operation.
- **Share of bytes**: of all the bytes your applications communicate, the share moved by this
  operation.
- **Calls per second**: how often one participant calls it, roughly.

Leave unused operations blank.

| Operation | Share of communication time (%) | Share of bytes (%) | Calls per second, per participant |
|---|---|---|---|
| Send / receive |  |  |  |
| Neighbour exchange |  |  |  |
| Put | 1 (L) | 0.1 (M) | 27 per step (M) |
| Get |  |  |  |
| Accumulate |  |  |  |
| Atomic fetch-and-op, compare-and-swap | not decided yet (Q10, item 9) |  |  |
| Broadcast | 22 (L) | 10.7 (M) | 240 per step (M) |
| Scatter |  |  |  |
| Gather | 22 (L) | 4.6 (M) | 187 per step (M) |
| Reduce | 18 (L) | 23.4 (M) | 2,941 per step (M) |
| All-reduce | 12, at the layer entries (L) | under 0.1 (M) | 13 per step (M) |
| Reduce-scatter | 10 (L) | 14.5 (M) | 160 per step (M) |
| All-gather | 15 (L) | 46.7 (M) | 3,493 per step (M) |
| All-to-all |  |  |  |
| All-to-all, uneven |  |  |  |
| Scan |  |  |  |
| Barrier | not decided yet (Q10, item 9) |  |  |
| Other: |  |  |  |

| Q1: how we answer |
|---|
| We answer Q1 once for each application and deployment, since they differ a lot (Section 2): first Qwen3.5-35B-A3B on one NoC; then DeepSeek-V4.1-Flash over up to 8 NoCs, expert-parallel. Each table's shares add up to 100 percent within that table; we do not add the tables together. Operations that span several NoCs appear in Q1 as what they do on the NoC, and in Q3 as operations across NoCs. |

| Q1, one NoC (Qwen3.5-35B-A3B): how we counted |
|---|
| One application: Qwen3.5-35B-A3B decode with 8-bit weights, latency-critical, at our reference operating point, with all of the model's 30 linear-attention layers, 10 full-attention layers and 40 mixture-of-experts blocks on one NoC. The figures are our hand account of the transfers this mapping needs: each projection split by rows and columns with its partial sums reduced along the columns; the residual stream on the row-end participants; the KV cache split by token over all 24 participants; each expert's weights split over all 24. **Share of bytes**: bytes delivered on the NoC in a step, a broadcast counted once per destination. **Share of communication time**: our estimate of the communication on a step's critical path, segment by segment (hops, endpoints and serialization), without link contention. **Calls**: per participant and per decode step, not per second: the operations one participant takes part in, as source, contributor or destination, averaged over the 24 participants. The rate per second is these counts times the step rate, which this reply does not state. (M: bytes and calls, counted from the shapes; L: time, estimated) |

| Q1 notes |
|---|
| **What each operation carries.** Put: our point-to-point messages are one-sided: the sender writes into the receiver's receive area, and the landing tells the receiver (Q10, item 2); here, the new KV-cache entries go to the participant that keeps them. Broadcast: each layer's normalized input along each row from its row-end participant; in the linear-attention layers, each key head's q and k to the participant of its value head; in the full-attention layers, the softmax statistics to all and each head's gated output along its row; the expert ids and weights to all. Gather: projection results from the top-row roots to the row-end participants; expert outputs from each row to its row-end participant; softmax statistics; top-k candidates. Reduce: partial sums of projections, of the router and of each expert's up and gate, along the columns; in the full-attention layers, attention partial results merged in small trees (hundreds of trees of 512 B per layer). Reduce-scatter: the input projections of the attention layers, each participant receiving its own heads' share. All-gather: each expert's intermediate activation to all 24 participants (73 percent of these bytes), the query heads to all 24, and in the linear-attention layers the attention outputs along each row. All-reduce: the sums of squares at each layer's entry. (M) |
| **A heavier workload on the same NoC.** In our roofline-based analytical model, a heavier decode workload at the same operating point, with merge trees in every layer, moves about four times this application's bytes per step on the NoC, mostly by reduce (32 percent of bytes), all-gather (29) and broadcast (26). There latency and bandwidth both matter. We ask that the NoC be sized for this workload too. (H) |
| **The throughput mode** uses the same kinds of operations on the NoC, with messages about 8 times larger. (M: not modeled) |

| Q1, expert-parallel deployment (DeepSeek-V4.1-Flash over 8 NoCs): how we counted |
|---|
| One NoC's part, at the reference operating point. Operations that span several NoCs appear here as what they do on this NoC: broadcasts and scatters from the row-end participants of data that arrived through their bridges, and gathers into them of data that leaves. The shares in the table are of the communication on this NoC; the crossing to other NoCs is given apart, under Other, and Q3 describes the operations across NoCs. (M: from our roofline-based analytical model of this deployment; calls per participant per step, counted as in the one-NoC table) |

| Operation | Share of communication time (%) | Share of bytes (%) | Calls per second, per participant |
|---|---|---|---|
| Send / receive |  |  |  |
| Neighbour exchange |  |  |  |
| Put | 10: KV-cache records to the participants that read them, and coefficients of the residual mixing | 6 | 2,143 per step (M) |
| Get |  |  |  |
| Accumulate |  |  |  |
| Atomic fetch-and-op, compare-and-swap | not decided yet (Q10, item 9) |  |  |
| Broadcast | 48: mostly data that arrived through a bridge, spread from its row-end participant along the row and down the columns | 59 | 9,986 per step (M) |
| Scatter | under 1: results that arrived through a bridge, from the row-end participant to their participants | 2 | 1,647 per step (M) |
| Gather | 9: mostly data gathered into the row-end participants to leave through their bridges | 5 | 4,252 per step (M) |
| Reduce | 23 | 17 | 4,000 per step (M) |
| All-reduce | 5: sums of squares | under 0.1 | 267 per step (M) |
| Reduce-scatter |  |  |  |
| All-gather | 4 | 11 | 18,572 per step (M) |
| All-to-all |  |  |  |
| All-to-all, uneven |  |  |  |
| Scan |  |  |  |
| Barrier | not decided yet (Q10, item 9) |  |  |
| Other: | crossing to other NoCs through the bridges, not in the shares above: a third to a half of all communication time (Q3) | 10–15 of all bytes | 448 per step (M) |

| Q1 notes, expert-parallel deployment |
|---|
| **Where the time goes.** The crossing to other NoCs takes a third to a half of all communication time (Other in the table; Q3). Most of the communication on this NoC is traffic between the row-end nodes, where the bridges are, and the other participants: data that arrived through a bridge spread along rows and down columns, and data gathered into a row-end node to leave (Q9 d). The bridges themselves are lightly used, even the busiest; the waiting is on the links towards the row ends and on the crossing's latency. **Volume.** Each NoC runs a whole request's attention and part of the other requests' projections and experts, so more than half of the bytes on its NoC have come in through a bridge or are about to leave through one. (M) |

### Q2 What message sizes and targets does each operation need?

Fill in one row for each operation you use. For small messages, the latency target usually
matters most; for large messages, the throughput target. Give whichever applies, or both.

- **Typical participants**: how many participants usually take part in one operation.
- **Running at once**: how many operations of this kind run at the same time in separate
  groups, for example "one on each row of the array: 8".
- **Message sizes**: the typical size, and the smallest and largest that matter.
- **Latency target**: for the smallest message size that matters.
- **Throughput target**: for the largest message size that matters, per participant.

| Operation | Typical participants | Running at once | Message size: typical (smallest–largest) | Latency target (µs) | Throughput target (GB/s per participant) |
|---|---|---|---|---|---|
| Reduce | 4 (a column); 6 (a row) |  | 512 B (512 B–5.5 KB) | 0.04 for a column of 4; 0.05 for a row (up to 7 nodes) | about 65 for 5.5 KB |
| Broadcast | 6 (a row); 24 for statistics and expert ids |  | 2 KB (128 B–2.1 KB) | 0.036 along a row of 7 nodes | about 45 for 2.1 KB |
| All-gather | 24 (expert activations, query heads); 6 (a row, attention outputs) |  | 553 B (92 B–2.1 KB) | 0.06 | about 30 for 2.1 KB |
| Gather | 6 (a row into its row-end participant); 2 or 3 for projection results |  | 1.4 KB by bytes, though most calls are 128 to 256 B (128 B–5.5 KB) | 0.04 for a row (up to 7 nodes) | about 65 for 5.5 KB |
| Put | 2 |  | 132 B | 0.05 between the farthest pair (9 hops on the 4 × 7 array) | latency only |
| Reduce-scatter | 4 (a column) |  | 8 KB (6–8 KB) | 0.04 | about 80 |
| All-reduce | 4 (a column) |  | 16 B | 0.06 | latency only |
| Broadcast from a row-end participant, of data that arrived through its bridge (expert-parallel) | 6 (a row); 24 (the row, then the columns) |  | 2 KB (0.8–3 KB) | 0.036 along a row of 7 nodes; 0.05 to the whole array | about 55 for 3 KB |
| Gather into a row-end participant, of data that leaves through its bridge (expert-parallel) | 6 (a row) |  | 0.7 KB (0.3–5.4 KB) | 0.04 for a row (up to 7 nodes) | about 65 for 5.4 KB |
| Scatter from a row-end participant, of combined expert outputs and exchanged results (expert-parallel) | 24 |  | 0.4 KB (0.4–2 KB) | 0.05 to the farthest participant | latency only |

| Q2: how to read this table |
|---|
| One row per operation on one NoC, at the reference operating point. The first seven rows are Qwen3.5-35B-A3B on one NoC, from our account of Q1; the last three are the traffic between the row-end nodes and the other participants in DeepSeek-V4.1-Flash's expert-parallel deployment. Most message sizes grow in proportion to the tokens a step processes: up to twice as large in other latency-critical settings and about 8 times in the throughput mode, up to 64 KB (the merge trees, one per token, keep their size). The latency target is for the smallest message, counted from the last participant's call rather than the first, since the gap between the first and the last call is the participants' compute, not the NoC. The targets count the hops at most 5 cycles (5 ns) each, which is the NoC's part; the rest is the endpoints, on our side, and the time a message streams at 128 GB/s per participant; so a message of n bytes should complete within its latency target plus n / 128 ns, and the throughput column gives that for the row's largest size. (M) |

### Q3 What does communication across several NoCs need?

We assume that some communication spans several NoCs joined through bridges, for example NoCs on
separate chips.

- **a.** How large is the system that this communication spans? Number of NoCs: up to 8; number of
  participants in all: 192 (224 when every NoC runs all 28).
- **b.** How much of the communication crosses from one NoC to another, rather than staying within
  one NoC? Share of communication time: 33–50 % expert-parallel, 25–50 % tensor-parallel; share of bytes: 10–15 %.
- **c.** For each operation that crosses NoCs, what message sizes, latency target and throughput
  target does it need? Use the same terms as Q2.

| Operation | Message size: typical (smallest–largest) | Latency target (µs) | Throughput target (GB/s per participant) |
|---|---|---|---|
| All-reduce across the NoCs, tensor-parallel: each layer's attention and expert outputs | 80 KB from each NoC, 21 KB through each bridge; the result 40 KB back, 10 KB through each bridge (up to 8 times in the throughput mode) | 0.2 | 128 at each participant that bridges, its own port into and out of the NoC (Q10, item 5) |
| All-reduce across the NoCs, expert-parallel: the attention output and the shared expert | 6–32 KB through each bridge | 0.2 | 128 at each participant that bridges, its own port into and out of the NoC (Q10, item 5) |
| All-gather across the NoCs, expert-parallel: the attention output's low-rank activations, to every NoC | 14–28 KB through each bridge | 0.2 | 128 at each participant that bridges, its own port into and out of the NoC (Q10, item 5) |
| All-to-all, expert-parallel: query and output heads exchanged among the NoCs | 9–18 KB through each bridge | 0.2 | 128 at each participant that bridges, its own port into and out of the NoC (Q10, item 5) |
| All-to-all, uneven: expert-parallel dispatch of each token to its experts and combine of the results | per token and selected expert about 3 KB out (4-bit) and 10 KB back (16-bit), in 1.4–5 KB pieces through each bridge | 0.2 | 128 at each participant that bridges, its own port into and out of the NoC (Q10, item 5) |

| Q3 | Answer |
|---|---|
| a | Up to 8 NoCs in one machine, one per card: 192 participants in the typical case, 224 when every NoC runs all 28 (Q10, item 4). (M) |
| b | The crossing itself, not counting the traffic it causes on each NoC: a third to a half of communication time and 10 to 15 percent of bytes in the expert-parallel deployment; with that traffic, operations across NoCs take more than two thirds of the communication time. Run tensor-parallel for latency, the crossing is a quarter to a half of the communication time and 10 to 15 percent of the bytes, nearly all of it the all-reduces that end each layer. (M) |
| c | See the table above. Sizes are at the reference operating point; the throughput mode's are up to 8 times larger. The latency target is for the crossing alone, from a bridge on one NoC to a bridge on another, on top of the traffic on each NoC (Q2). (M) |

## 5. Part 2: optional, tell us what you can

Answer what you can answer easily, and skip the rest. These questions add detail to Part 1, but
we can work without them.

### Q4 Which group shapes do the collectives use, and what runs alongside them?

For each collective you use, say which shape of group it runs on, how it is called, and what
other communication is in flight while it runs.

- **Group shape**: one of these five. If an operation uses several, give each with a rough share,
  for example "Row 60%, All 40%".
  - **All**: every participant.
  - **Row**: the participants in one row of the array. Each row may run its own operation.
  - **Column**: the participants in one column of the array.
  - **Block**: a rectangle of the array, several rows and columns wide but not the whole array.
  - **Scattered**: participants chosen by the application that form no row, column or block.

  ```
  All           Row          Column       Block        Scattered
  # # # # #     . . . . .    . . # . .    . . . . .    # . . # .
  # # # # #     # # # # #    . . # . .    . # # # .    . . # . .
  # # # # #     . . . . .    . . # . .    . # # # .    . . . . #
  # # # # #     . . . . .    . . # . .    . . . . .    # . . . .
  # # # # #     . . . . .    . . # . .    . . . . .    . # . . .
  ```

- **Blocking / non-blocking**: the share of calls that are blocking (the caller waits until the
  operation completes) and non-blocking (the caller goes on, and checks for completion later),
  for example "80 / 20".
- **What else runs at the same time**: for example "nothing", "other collectives",
  "point-to-point or one-sided traffic" or "background data loading", with a rough share if you
  know it.

| Operation | Group shape | Blocking / non-blocking (% of calls) | What else runs at the same time |
|---|---|---|---|
| Broadcast | | | |
| Scatter | | | |
| Gather | | | |
| Reduce | | | |
| All-reduce | | | |
| Reduce-scatter | | | |
| All-gather | | | |
| All-to-all | | | |
| All-to-all, uneven | | | |
| Scan | | | |
| Barrier | | | |

**Q4 (continued).** Do Row and Column operations run at the same time, for example an
all-reduce on every row and on every column of the array together? If so, what share of
communication time does that take?

Answer: ______________

### Q5 Which operations must not wait behind others?

When two operations compete, which must not wait behind the other? List the pairs, for example
"a small all-reduce must not wait behind a large broadcast". How many priority levels do you
need?

| Must go first | Ahead of | Why |
|---|---|---|
| | | |
| | | |
| | | |

### Q6 Which reduction operations and datatypes do you use?

For Reduce, All-reduce, Reduce-scatter, Scan and Accumulate, mark each reduction operation and
the datatypes it combines.

| Reduction operation | Datatypes (for example FP32, BF16, FP8, INT32, INT16) | Used? (Y/N) |
|---|---|---|
| Sum | FP32 for all of today's in-network sums: projection partial sums, attention merge sums, sums of squares for normalization. We also need BF16, INT32, UINT32, INT16 and UINT16, and BF16x2 and INT16x2: two 16-bit values packed in each 32-bit word, summed lane by lane under the same rounding and overflow rules. Input, arithmetic and output in one datatype; integer sums wrap or saturate, chosen per operation. | Y (H: the uses; M: the other datatypes) |
| Scaled sum (each element multiplied by one number) | — | N: each participant scales its own data before contributing, as in the attention merge (H) |
| Max | FP32, BF16, INT32, UINT32, INT16 and UINT16 | Y, in every group shape a reduction uses (row, column, rectangle) and in all-reduce, as for sum. Our first use is the first phase of the attention merge, which today gathers the statistics and takes their maximum in software. (M) |
| Min | FP32, BF16, INT32, UINT32, INT16 and UINT16 | Needed, in every group shape and in all-reduce. (M) |
| Max of absolute values | FP32, BF16 | Needed, in every group shape and in all-reduce: it gives the scale for quantizing a vector spread over several participants. (M) |
| Other: | none: no product, argmax, bitwise operations or FP8 contributions | N (H) |

**Q6 (continued).** Must a reduction give exactly the same result, bit for bit, on every run? If
so, also when several participants accumulate into the same place at once? How must subnormal
numbers be handled?

Answers: Yes, bit for bit on every run, including the combine of expert outputs. Also when several participants contribute to one place at once: the combine order must be fixed by the group and its root, never by arrival order, and we use no accumulation in arrival order. (H)

### Q7 Do you already have collective algorithms in mind?

We choose the algorithms on the NoC side, weighing other concerns too, such as working around
nodes that are disabled. So you don't need to answer this. But if you already know or prefer an
algorithm for a collective, for example a ring, a tree, recursive doubling or a 2-D ring of rings,
tell us, and why.

| Collective | Algorithm you have in mind | Why |
|---|---|---|
| | | |
| | | |
| | | |

### Q8 How do participants synchronize, and how must operations complete?

Tell us what you can; partial answers help.

- **a.** How does a participant learn that data sent to it has arrived? For example: the sender
  writes a flag or adds to a counter after the data, and the receiver polls it; a notification
  that arrives with the data; a fence or flush call that waits for earlier writes; or a barrier.
- **b.** How does a sender learn that the receiver's buffer is free? For example, the receiver
  sends back a credit, or all participants pass a barrier between steps.
- **c.** When a participant writes a flag after its data, must the flag take effect only after all
  of that data has? Is that needed only for data sent to the same participant, or for data sent
  to every participant?
- **d.** Must operations between one pair of participants complete in the order they were
  issued?
- **e.** Does a collective's caller need to know when the whole operation is complete, or only
  when its own part is?
- **f.** How often does a participant synchronize, and how long may one synchronization take?
- **g.** Will synchronization travel over the NoC itself, or over a separate control network?

Answers: ______________

### Q9 Is any participant much busier than the others?

- **a.** For Broadcast, Scatter, Gather and Reduce, is the root always the same participant, or
  does it change from one call to the next?
- **b.** For uneven all-to-all, how uneven is it? Give the busiest participant's bytes divided by
  the average.
- **c.** For atomic operations and Accumulate, how many participants update the same location at
  once? What is the largest atomic operation, in bytes?
- **d.** Is any participant, for example one that bridges to another NoC, the source or
  destination of much more traffic than the others?

Answers:

- **a.** It changes from call to call. Each call names its root, which follows where the call's data lives: for row operations, the row-end participant that holds the row's residual stream; for an expert's reductions, the participants that hold the expert; for an attention head's merge trees, the participant that merges it. A collective whose data stays in place keeps its root from step to step. With uneven expert routing, which collectives run in a step, and how much each carries, change from step to step, so the busiest roots change too; our model assumes balanced routing (b). (H: the roots in our model; M: uneven routing)
- **b.** Within a NoC there is no all-to-all. Across NoCs, the expert-parallel dispatch and combine: about 1 in our model, which assumes balanced routing at steady state, each expert receiving the same number of tokens per layer; we have not modeled uneven routing. How we would carry it is in Q10, item 8. (M)
- **c.** Which atomic operations we need is not decided yet (Q10, item 9). What we know: we will not accumulate data in arrival order, since results must be reproducible bit for bit (Q6); and for one operation up to 28 messages complete on one receiver, one from every participant counting its own piece, when a NoC runs all 4 × 7 (a participant receiving an all-gather; 24 in the typical 4 × 6 case); 7 in a row, 4 in a column. (H: the counts; the rest not decided)
- **d.** Yes: the row-end participants. Row operations gather into them and broadcast from them, and the traffic to and from other NoCs passes through them. In the expert-parallel deployment about 60 percent of a NoC's bytes start or end at them, and the busiest carries about 1.4 times the average load; the waiting is on the links towards them. The top-row participants are busier than average too, as the roots of the column reductions. With uneven expert routing, the NoCs and participants that hold the most-chosen experts are busier still; we have not modeled this (b). (H; uneven routing not modeled)

### Q10 What have we not asked about?

Is there an operation, or a requirement, that matters for the NoC and is not covered above? For
example: isolation between two jobs, configuration traffic, or debug and trace traffic.

Answer: The items below are requirements from our side; their numbers are working values. (M unless an item says otherwise)

1. **In-network reduce and broadcast are a requirement, not an option.** Reduce along a row, a column or a rectangle, with the result at an end or a corner; broadcast to a row, a column or a rectangle; all-reduce (a reduce, then a broadcast back to the same group); the operations and datatypes of Q6, combined in a fixed order. We can share a draft requirement with use cases. (M)
2. **Landing.** The landing of a message is its notification: the receiver learns from the landing itself that its data has arrived, with no separate flag write and no polling. A message's data must be visible at its destination before its notification takes effect. How the data lands in the participant and how the notification is carried are on our side and not decided yet. (H: the semantics)
3. **Latency.** At most 5 NoC cycles per hop.
4. **Disabled nodes.** The array is 4 × 7 nodes. A NoC with defective nodes runs as a 4 × 6 logical array: nodes are disabled one at a time, one in each row. A NoC with none runs all 4 × 7. The NoC must support both: when partially good, forward through or around a disabled node and map logical rows and columns onto physical ones, so groups defined on logical positions may span a disabled node and hop counts vary; when fully good, all 28 participants. Our figures are for the 4 × 6 case, the typical one. (H: the array and the two cases; M: the mechanism)
5. **Ports.** At each participant, 128 B/cycle into the NoC and 128 B/cycle out of it at the same time. (H)
6. **Clock domains.** If the array is split into clock domains, each crossing adds to a hop's latency. We need the cost per crossing, and where and at what cost the NoC's clock meets the participants' clock.
7. **Isolation.** No two model instances share a NoC.
8. **Uneven expert-parallel dispatch.** With uneven routing a NoC does not know in advance how many tokens it will receive for its experts. We would still use one-sided writes, as for every message we send (Q1, Put), in one of two ways: receive slots sized for the worst case at every NoC, up to 8 times the balanced case when every token of every request chooses experts on the same NoC; or a first exchange of counts, a few hundred bytes from every NoC to every other, followed by the data into slots allocated from them, which adds one crossing (Q3 c) to every layer's dispatch. Either way the NoC needs no two-sided matching, no receive queues and no handshake. (M)
9. **Not decided on our side: flow control, fences, barriers and remote atomics.** We know the semantics in item 2 (the landing is the notification; a message's data is visible before its notification) and in Q6 (nothing accumulates in arrival order). How senders are held back, what ordering across messages we need, whether we need barriers and over which groups, and which remote atomic operations we need, we have not decided; we would like to work them out with you. (not decided)

### Q11 Can you share data, and whom should we contact?

The data behind your answers is even more useful to us than the answers. Can you share any of
these?

- [ ] Results from a performance model
- [ ] Output from a simulator
- [ ] Communication traces. A trace is most useful when each call records its operation, its
  group, its message size, and its start and end times.

Who should we contact with follow-up questions? Give each person's name, team and topics.
Answer: ______________
