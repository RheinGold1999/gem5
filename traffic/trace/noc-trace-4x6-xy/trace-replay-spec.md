# trace 回放实现规格 —— `noc-trace-4x6-xy` → gem5 NULL_AIGCIC_NOC

> **文档地位**:本文件是 **`noc-trace-4x6-xy/` 四窗口(先 row 后 col 版 trace)的
> 唯一权威实现规格**。历史窗口 `noc-trace-4x6/`(col-first 版)继续由
> `../noc-trace-4x6/trace-replay-spec.md` 描述,两者共用同一套引擎实现;
> 冲突时:**本文件对 `-xy` 窗口优先**。
>
> **总前提(硬条件,不得放宽)**:本窗口的全部流量满足**全局先 row 后 col
> (XY 维序)**——每条网内 run 至多拐一次弯,且转弯方向只能是 **row→col**;
> 不存在 col→row 转弯,也不存在同轴折返(U 型)。这一前提由编译器的 F17
> 门禁强制执行(`--require-xy` 默认 `on`,违规即 **plan 编译失败**)。
>
> 本文件由 2025-11-07 的讨论定稿;实现者必须严格遵循,任何偏离须先经用户
> 批准并回写本文件。与代码冲突时以本文为准。

---

## 0. 变更控制

**冻结决策(F):** F1、F2、F4b、F5、F6、F7、F8、F9、F15、F16、F17(见 §4),
以及本节专属的 **X1–X3**。
**本窗口废止/不启用:** F3、F4(规则 a/b,已被 [A3] after-only 取代),
F10(dateline 两类 VC,本窗口不需要——见 X2)。
**在评估、未批准:** router 内 temp buffer(multicast 复制 / reduce 暂存),
见本文件 §11;不得据此实现。

规格未覆盖处:取与 `AGENTS.md` 冻结设计一致的最小附加改动;仍不确定时**停下来问用户**。

---

## 1. 范围与目标

1. 在 4×6 active mesh(4×8 fabric,`--num-active-columns=6 --num-active-rows=4`)上
   回放本目录四窗口:`s1-layer-a` / `s1-layer-b` / `s4-layer-a` / `s4-layer-b`。
2. **逐跳中继**:trace 的一条记录 = 相邻 router 间一跳;多播/归约树形已烘焙进
   逐跳记录,gem5 **不做**网内复制、不做归约运算(`joins`/`@next` 只是标注)。
3. **保真口径**:inter-router 链路的字节/记录数与 `links.csv` **逐条精确一致**
   (编译器强制的 EXACT 对账)。
4. **闭环**:rec 的执行由真实网络事件(到达完成)驱动,无预排程、无标定延迟。
5. **零响应**:全部传输是写请求 `RELAY_PUTX`,dir 静默 pop。
6. 不影响既有模式(`uniform_random`/`table`)的行为;trace 模式全部参数门控。

---

## 2. trace 事实(本窗口实测,四窗口 repeat=1)

| 事实 | s1-a | s1-b | s4-a | s4-b | 用途 |
|---|---|---|---|---|---|
| 记录数 / 消息数 | 4261 / 842 | 3482 / 654 | 10196 / 1652 | 9417 / 1464 | — |
| 记录类型 allreduce / multicast / reduce / unicast | 12/1842/1356/1051 | — | 24/3463/5100/1609 | — | — |
| 每消息跳数 min/中位/max | 1/3/23 | 1/3/23 | 1/3/23 | 1/3/23 | 树深度有界 |
| **同 msg 同链路重复流(双流冗余)** | **0** | **0** | **0** | **0** | 多播单流逐跳展开,无需网内 1→k 复制 |
| **拐弯直方图** | E→S/E→N/W→S/W→N = 505;col→row = 0;U 型 = 0 | 470;0;0 | 1636;0;0 | 1601;0;0 | X1/F17 的依据 |
| 两阶段 allreduce 衔接边(hop 反向) | 2 | 2 | 4 | 4 | F16 降级为整份送达边 |
| 分叉腿撞同一出口 port | **0 组**(119 个分叉) | **0 组**(95) | **0 组**(251) | **0 组**(227) | multicast 不需要多 VC |
| **单类信道依赖图(single-class CDG)** | **0 环**(76 节点/111 边) | 0 环 | 0 环(76/111) | 0 环 | **X2:一个 VC 即无死锁** |
| dateline 类(仅交叉校验,max) | 1(112 节点/134 边,0 环) | 1 | 1 | 1 | 运行时不使用(见 X2) |
| 汇聚组大小 {2: n, 3: m} | {68, 56} | {68, 56} | {272, 224} | {272, 224} | 释放组规模有界 |
| 链长(记录数)直方图 top | 1:1315, 2:1175, 3:980, 4:581 … 8:11 | — | 1:3090, 2:2902, 3:2503 … | — | 网内 run 短 |

**router 编号**:`r行c列` → fabric id = `行×8 + 列`(FABRIC_COLS=8);tester i ↔ L1 i ↔ router i;
tester 24–31(闲置 router)不加载记录。
**地址**(mpu52):relay 目的 = 目标 router 的 4GiB dir 窗口基址
`(列<<2 | 行) << 32`,块偏移携带 rec 索引;dir 静默丢弃。

---

## 3. 语义模型(提供者澄清 + 四窗口审计,[A3] after-only)

1. **after 含全部依赖(数据 + 同步),依赖图无环;记录只按 after 发,seq 不是约束。**
   seq 仅为各 router 的发送次序记录;同时就绪的记录由 NoC 仲裁决定先后。
2. **边分类(逐边判定,F16)**:设 `rec` 为子记录、`ref` 为 after 中引用的记录,
   - **流水边**:`ref.msg == rec.msg && ref.next == rec.router` **且两 hop 不反向**
     ——数据一到本 router 即转发(head 级,cut-through);
   - **整份送达边**:其余全部(含同步边与两阶段 allreduce 衔接边)——被引用记录的
     流**完整到达其 next router**(`ARRIVAL_DONE`)才解除阻塞。
3. **fwd**:只由 router 转发(单播拐弯、多播分叉、全归约回程),不经 PE。
4. **reduce / reduce-root**:router 把上游部分和与本地部分和相加后直接发出,
   上游的和不经 PE;`joins` 列出本跳交部分和的 core(`@next` = 下一跳交)。
   树首跳只有本核部分(无流水边)。
5. **send**:本地 PE 注入一条新消息(因此 send **不得**有同 msg 上游引用)。
6. **消息内无 PE 中转跳**;消息可有**多个头**(源级分叉)——trace 里已是
   两条无上游记录,回放按普通 T/R 处理,**不需要在消息中间插入 eject**。

**审计精化(两处字面表述的修正,均有数据实证):**

- **交付点 ≠ 本 PE**:跨消息 after 边的落点可以是本 PE、**join router**(`@next`),
  或**任意位置**(纯同步边,被引用消息根本不到达本 router)。按“送进本 PE”
  字面实现会**死锁**;本实现统一用“被引用记录 ARRIVAL_DONE”作门。
- **源级分叉 = PE 发多条流**(s1-a 157 / s4-a 256 条消息两个头,均 ≤2 流)。

---

## 4. 执行模型(冻结规则)

- **F1 逐跳网内中继**:kind F 的 rec 由到达 router 的 InputUnit 钩子在**路由计算(RC)之前**
  处理;纯链中继在 **head flit** 到达即改写 dst(cut-through),body/tail 跟随输入 VC。
  源 router 对自己刚注入的流直接放行(NI 已按 `rec.next` 盖章)。
- **F2 完成定义(唯一)**:`ARRIVAL_DONE` = 该 rec 的 burst 在其 `next` router 的
  InputUnit **计满(tail flit 到达,逐 flit 计数)**。sequencer 本地完成、末 flit
  离开本地 NI、整条消息端到端送达,都**不是**完成事件。
- **F4b 准出规则**:READY(T/R rec)的准出条件 = 该 rec 的每条外部 after 边解除
  (整份送达边/同步边 → 被引用记录 ARRIVAL_DONE)。就绪记录的注入先后由 NoC 仲裁,
  不引入任何额外串行化。
- **F5 规则 c**:汇聚点**不享受**同 msg 流水豁免——多成员组须等**全部成员 burst 计满**
  且延续的外部 after 清零,延续**恰好实现一次**。
  **在 `-xy` 中汇聚点全部出现在 reduce/allreduce 上(trace 事实)。**
- **F6 head 改写的准许**:仅限"单成员组 + 外部 after 已清零 + **该跳网内可改写**"
  (X1)。带外部依赖的单成员、多成员组的成员流,一律不得在 head 改写。
- **F7 tap**:到达 router ∈ msg dst → 虚拟投递(调度器 `tapDelivered` + 计数),
  不发本地口 flit。
- **F8 branch**:一到达触发 k>1 延续 → **一条**延续为 head 改写(优先直行;
  无直行则取 row→col 腿),其余延续为 `relayLeg`,由 owner tester 注入。
- **F9 全部传输 = 写请求**:`CoherenceRequestType:RELAY_PUTX`(数据类,`DataLength=rec.bytes`),
  L1 转发 vnet0 并**本地完成**(不占 outstanding、无 TBE),dir **静默 pop**。
- **F15 after-only 语义(冻结)**:准出只由外部 after 边决定;seq 不是语义约束;
  消息可有多个头;等待门逐边逐记录生效,禁止 per-message 或在途组级别的额外门。
- **F16 边分类规则(冻结)**:见 §3.2。编译器静态检查:F rec 的 `ups` 全为流水边、
  send 无流水边;违反即 fatal。
- **F17 全局 XY 维序检查(冻结,`--require-xy` 默认 `on`)**:编译器对每条网内 run
  逐边校验,只允**直行**与**单次 row→col 转弯**;**col→row 与同轴反向(U 型)一律
  fatal(plan 编译失败)**。唯一豁免:两阶段 allreduce 的 root 衔接边
  (`child.pkind=="R" && child.role=="fwd" && child.mkind=="allreduce"`)。
  报告行:`XY ordering: ENFORCED -- <row->col 转弯数>, <衔接边数>, <违规数>`。

### 本窗口专属冻结项

- **X1 网内可改写方向**:`直行 ∨ 单次 row→col 转弯`;col→row 与 U 型**永不网内改写**。
  判定函数 `TraceReplay::turn_allowed(dr, dc, cr, cc2)`,delta 约定
  **`dc != 0` = row 段(E/W)**,**`dr != 0` = col 段(N/S)**;判定表:

  | 到达 hop → 续段 hop | 网内改写 |
  |---|---|
  | 直行(同 delta) | ✅ |
  | row→col(E/W → N/S,四个方向组合) | ✅ |
  | col→row(N/S → E/W) | ❌ EJECT 兜底(F17 保证正常 plan 不出现) |
  | 同轴反向(N→S / E→W) | ❌ EJECT 兜底 |
  | 对角 hop(非相邻) | ❌ panic(plan 非法) |

- **X2 死锁论证(本窗口的核心性质)**:因全局先 row 后 col,信道依赖只从 row 信道
  单向流向 col 信道;garnet 的 E/W、N/S 是**物理互不相交的有向链路**,故
  **单类 CDG 无环(实测 76 节点/111 边,0 环,四窗口一致)**。
  ⇒ **`vcs_per_vnet = 1` 即无死锁,VC 类(dateline)机制在本窗口不需要**:
  运行时 hook 一律 `cls = -1`(unconstrained),NI 注入不再强制 class-0 起点。
  编译器仍计算 dateline 类(0/1)作**交叉校验**,但运行时不用;换新 trace 必须
  重跑 **单类 CDG 检查**(必须 0 环)与 F17。

- **X3 汇聚/after-hold 的等待位置**:等待期**不持有任何信道**(EJECT 到本地 dir,
  dir 静默 pop),因此信用死锁面为零;延续由 owner tester 以新包重注入。
  每个汇聚/after-hold 点代价 = +2 次本地口穿越 + 1 次 dir pop(不进 links.csv 口径)。

---

## 5. 机制细节

### 5.1 释放组(HoldGroup)

每个 F rec 构成一个释放组:`group_size = |ups| + |abs|`,
状态 = `{arrivals_remaining, afters_ok, fired}`。

**单成员组(group_size == 1;纯链中继或 after-hold):**
```
head 到达 → 外部 after 已清零 且 该跳网内可改写(X1)?
  是 → REWRITE:改写 dst/身份为延续 rec(纯链即此路径)
  否 → EJECT:流弹入本地 dir(dir 静默 pop),不持有任何信道;
        该 burst 计满(ARRIVAL_DONE)计入组,外部 after 清零(aftersCleared)
        → maybeFire → 恰好一条 relayLeg → owner tester 重注入延续流
```

**多成员组(merge,group_size > 1;本窗口全部是 reduce/allreduce):**
```
每个成员流 head 到达 → 一律 EJECT(绝不 head-rewrite);
该成员 burst 计满 → arrivals_remaining--
arrivals_remaining == 0 且 afters_ok 且 !fired
  → fired = true(单次)→ relayLeg → owner tester 重注入恰好一条延续流
吸收腿(abs)同样 EJECT 计数,但其流被排干(不产生延续)
```
本窗口 `abs` 恒为 0(无被传递约简隐藏的汇聚成员)。

### 5.2 钩子行为表(InputUnit 头 flit,RC 之前)

| 条件(hook 视角) | 动作 |
|---|---|
| rec.owner == 本 router | 源直通(身份/目的已正确) |
| rec.next != 本 router | panic(身份/路由 bug) |
| 无延续(conts 空) | 终点:正常路由弹入本地 dir,dir 静默 pop |
| 单成员组 & afters_ok & 直行或 row→col | **REWRITE**(X1) |
| 单成员组 & afters_ok & col→row / U 型 | bend 兜底 EJECT(F17 保证不出现) |
| 单成员组 & after 未清零 | EJECT → leg 路径 |
| 多成员组成员 | 一律 EJECT → leg 路径(F5) |
| branch(k>1 延续) | 一条腿(直行优先,其次 row→col)REWRITE;其余由调度器发 relayLeg |

热路径 = 按 `trace_id` 查表 + 计数器,无跨对象同步调用。

### 5.3 tester 状态机(每 router 一个,只管自己的 T/R rec)

```
WAIT ──(AFTER_SATISFIED: 外部 after 全解除,F4b)──► READY
READY ──(端口可发;无任何额外串行化)──► FLIGHT(发 RELAY_PUTX,L1 本地完成)
FLIGHT ──(自己的 ARRIVAL_DONE → SELF_DONE)──► DONE
```
- 规范模式**无 seq 纪律、无在途组记账**;同 router 同拍多记录就绪时按 plan seq
  排序仅为**确定性**,不是等待条件。
- 诊断模式 `--trace-discipline=burst-group`(默认 off)保留旧规则 a/b,仅用于
  对照实验(归因其代价),**不得作为默认**。
- 动态 leg 队列(`m_trace_legs`):调度器 `relayLeg` 的延续/分支腿直接注入,
  不受任何 discipline 阻塞;端口拒绝时保留队头,leg 保序。
- 每窗口重复时重置(pending0 重装、状态归 WAIT)。

### 5.4 调度器事件协议(TraceScheduler,唯一状态权威)

```
入:ARIVAL_DONE(tid)             // 来自接收 router 钩子(burst 计满)
   [内部] aftersCleared(cont)   // 外部 after 集清零(调度器自身计数驱动)
出:traceAfterSatisfied(rec)     // → owner tester:外部 after 全清(WAIT→READY)
   traceSelfDone(rec)           // → owner tester:send 完成(FLIGHT→DONE)
   traceInjectLeg(tid)          // → owner tester:重注入延续/分支腿
   tapDelivered(tid, bytes)     // 虚拟 tap 投递(统计)
   WINDOW_DONE(rep)             // 全部 rec ARRIVAL_DONE → 下一遍(加间隙)/退出
```
调度器状态 = 每 rec `{外部 after 计数, 依赖者反边}`;testers 之间零直接通信;
router 钩子不直接调 tester。

### 5.5 组件/文件级改动清单

| 部件 | 内容 |
|---|---|
| `tools/trace_plan/compile_trace_plan.py` | plan 编译器 + 单类/类 CDG 检查 + 对账 + **F16 边分类** + **F17 XY 维序(`--require-xy`,默认 on)** |
| `src/mem/ruby/network/garnet/TraceReplay.{hh,cc}` | plan 加载、释放组、钩子行为表(§5.1/5.2)、**`turn_allowed()`(X1)** |
| `src/mem/ruby/network/garnet/InputUnit.cc` 等 | 头 flit 钩子接入(REWRITE/EJECT/terminal)、`RouteInfo::trace_id` 随流携带 |
| `src/mem/ruby/network/garnet/Router.{hh,cc}` | `traceHook` / `traceOutportForNext`(四方向) |
| `src/mem/ruby/protocol/AIGCIC_NOC-*.sm` | `RELAY_PUTX`:L1 转发 vnet0 + 本地完成;dir 静默 pop |
| `src/mem/ruby/structures/TraceScheduler.*` | §5.4 协议 |
| `src/cpu/testers/garnet_synthetic_traffic/*` | `TRACE_` 模式 + §5.3 FSM(`extraData` 高 32 位 = 全局 rec id+1,低 32 位 = burst 字节) |
| `configs/example/aigcic_noc_synth_traffic.py` | `--synthetic=trace --trace-plan=<dir>/_plan/plan.txt --trace-repeat --inter-layer-cycles --trace-event-log` |

---

## 6. 统计与分析口径

**ni_src 门状态(trace 模式语义)**:held rec 永不出 tester 门,因此——

| 状态 | 含义 |
|---|---|
| IDLE | 模型规定的静默:WAIT_AFTER(外部 after 未全解除)、burst 已注入但未到达完成 |
| XFER | burst 正在注入 |
| BUSY | 门上 out-VC credit 耗尽 = **真网络反压**(饱和探针) |

**TraceReplay 计数器**:`trace_relay_rewrites / relay_holds / relay_drains(+flits) /
tap_delivered(+bytes) / branch_legs`。

**本窗口基准(repeat=1,XY 转弯模式生效后实测)**:

| 统计 | s1-a | s1-b | s4-a |
|---|---|---|---|
| `trace_relay_rewrites` | 2622 | 2069 | 6055 |
| `trace_relay_holds`(EJECT;全部是 reduce 汇聚) | 355 | 355 | 1418 |
| `trace_relay_drains` | 175 | 175 | 698 |
| `trace_branch_legs` | 149 | 125 | 353 |
| `trace_tap_delivered` | 1067 | 830※ | 2086※ |
| makespan(ticks) | 2 333 000 | 1 983 000 | 6 926 000 |

事件日志交叉验证(`--trace-event-log`):`RELAY act=REWRITE` 2503/1974/5804,
`act=EJECT` 355/355/1418,`act=BRANCH` 119/95/251(**全部带合法 cont**,
即不存在“分支无可用改写腿”的兜底 EJECT);**multicast / unicast 的 EJECT = 0**。

> ※ 运行时虚拟投递计数;它与 §2 表的 `taps`(plan 里 `tap=1` 的 F 记录数,1162/921/2385/2144)
> 口径不同:前者按到达事件计,后者按计划标注计。对账以 §2 为静态口径、§6 为运行口径。

**逐链路 flit 计数**:`system.ruby.network.int_links<N>.network_link.flits`
(链路 src/dst 取自 config.ini 的 `src_node/dst_node`),供与 `links.csv`
**逐链路**对账(聚合口径不充分)。

**运行时断言(零容忍)**:到达 flit 数 == `ceil(bytes/flit_bytes)`(尾 flit 处 panic);
`rec.next != 到达 router` 即 panic;merge 计数恰清零且延续单次;pending 计数不为负;
`turn_allowed` 为 false 的续段**不得**进入 REWRITE 路径。

**msg 粒度对账**:`tools/trace_plan/reconcile_event_log.py <events.txt> <window>`:
(A) 每 rec 恰好一次 ARRIVE;(B) 每 F rec 恰好实现一次、每 T/R 恰好一次 ISSUE;
(C) 因果:start(rec) ≥ gate(dep),门按边分类取 ARRIVE(流水边由 hook 实现,不在此检查);
(D) after 因果完备性(不要求 seq 序);(E) 每 msg 记录集合完备;
(F) 每 msg 字节与 makespan 表。全部 ✓ 才算 PASS。

---

## 7. 实施顺序与验收门

1. **编译 plan**:四窗口 `--require-xy` 默认 **on** → 必须 `0 violation`、
   单类 CDG 0 环、`links.csv + summary.json` **EXACT**。
2. **负向用例(必须全部 FATAL,编译不产出 plan)**:在 `records.csv` 上注入
   (a) `col→row` 转弯、(b) 列轴 U 型、(c) 行轴 U 型。参考实现:
   `t000230 r0c1→r1c1 then r1c1→r1c2`(col→row)、
   `t000230 r1c1→r0c1`(列轴 U 型)、`t000011 r0c2→r0c1`(行轴 U 型)。
3. **构建**:`scons build/NULL_AIGCIC_NOC/gem5.opt -j <N>`(零新增警告)。
4. **冒烟**:`s1-layer-a --trace-repeat=1`;`--sim-cycles` 取窗口估计的 ≥10×余量。
   验收:全部 rec ARRIVAL_DONE、WINDOW_DONE 自终止、断言零触发、无 panic。
5. **对账**:`reconcile_event_log.py` A–F 全 PASS;逐链路 flit vs `links.csv`
   逐条零差异;ni_src 三态与运行周期自洽(idle+xfer+busy = 周期 ±1)。
6. **全量**:四窗口 × `--trace-repeat` 扫描 + 报告(对照 §6 基准表)。

**已达成(2025-11-07)**:四窗口编译 0 violation / EXACT;s1-a、s1-b、s4-a
repeat=1 冒烟全部 WINDOW_DONE、断言零触发;`reconcile_event_log.py`
对 s1-a 输出 **A–F 八项全 PASS**;multicast EJECT 由旧 segmented 模式
200/165/455 降为 **0**。

---

## 8. 禁止事项

- **不得放宽 XY 前提**:不得用 `--require-xy=off` 编译本目录的窗口,不得
  绕过 F17 换用任何新 trace(换 trace 必须重跑 F17 + 单类 CDG 检查)。
- **不得允许 col→row 或 U 型转弯进网内改写**;`turn_allowed` 的 delta 约定
  (`dc!=0`=row 段 / `dr!=0`=col 段)不得颠倒(曾因此导致 multicast 残留 EJECT)。
- **不得在本窗口启用 dateline VC 类**(X2:单类即无死锁;`cls` 恒 -1)。
- 不得让 held/READY rec 提前出 tester 门(破坏 ni_src IDLE 语义)。
- 不得为 trace 模式引入写响应、DRAM 往返、GETX/DATA。
- 不得手编 `plan.txt`;不得在热路径(router wakeup / 钩子)做跨 SimObject 同步调用。
- 永远不用 `configs/example/ruby_random_test.py` 验证(与无一致性协议不兼容)。
- 不得改变 `uniform_random`/`table` 模式的任何行为或既有统计口径。

---

## 9. 与历史窗口(`noc-trace-4x6/`)的差异

| 维度 | `noc-trace-4x6/`(历史) | `noc-trace-4x6-xy/`(本文件) |
|---|---|---|
| 树形状 | 任意(col-first 存在) | **全局先 row 后 col** |
| col→row 转弯 | 存在(306 处违规) | **0**,编译期禁止 |
| 重复双流链路 | 15 条 | **0** |
| 拐弯中继 | EJECT + 重注入(分段模式) | **网内 REWRITE**(X1) |
| VC 类 | 需要(dateline,2 类) | **不需要**(X2:单类 CDG 无环) |
| multicast EJECT | 200/165/455 | **0** |
| reduce 汇聚/after-hold | EJECT + 重注入 | 相同([A1],待 §11 评估) |
| 编译门禁 | `--require-xy=off` | `--require-xy=on`(默认) |

---

## 10. 命令参考

```bash
# 编译 plan(CDG / 对账 / F17 任一失败即 fatal)
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s1-layer-a

# 构建
scons build/NULL_AIGCIC_NOC/gem5.opt -j <N>

# 冒烟/运行(规范模式:after-only + XY 转弯,无 seq/在途组纪律)
./build/NULL_AIGCIC_NOC/gem5.opt -d log/aigcic_noc/trace/xy_s1-layer-a \
    configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=trace \
    --trace-plan=traffic/trace/noc-trace-4x6-xy/s1-layer-a/_plan/plan.txt \
    --trace-repeat=1 --sim-cycles=8000000 \
    --trace-event-log log/aigcic_noc/trace/xy_s1-layer-a/events.txt

# 归因/reconcile
python3 tools/trace_plan/reconcile_event_log.py \
    log/aigcic_noc/trace/xy_s1-layer-a/events.txt \
    traffic/trace/noc-trace-4x6-xy/s1-layer-a

# 对照实验(仅归因旧规则 a/b 代价;不得作为默认)
#   追加 --trace-discipline=burst-group
```

---

## 11. [P] 候选机制评估:router 内 temp buffer(multicast 复制 / reduce 暂存)

> 状态:**部分已实现(2025-11-07)**,见 §11.6:
> - **multicast 网内复制**已实现为 `--trace-mcast-replication={off,serial,parallel}`,
>   但**受同轴约束**(跨维扇出仍走 eject + tester leg)——实测跨维复制会死锁;
> - **reduce 暂存**(router 内合并缓冲)**仍为讨论稿,未实现**,不得据此写代码。
>
> 本节 §11.0–§11.5 保留最初的评估记录(供追溯),§11.6 是最终落地形态与
> 实测结论。

### 11.0 现状 eject 清单([A3]+XY 转弯模式之后,`-xy` 窗口 repeat=1 实测)

| 场景 | 处置 | s1-a | s1-b | s4-a |
|---|---|---|---|---|
| multicast 全部中继(含转弯/分叉) | **REWRITE(网内)** | EJECT = **0** | 0 | 0 |
| unicast 拐弯 | **REWRITE(网内)** | EJECT = 0 | 0 | 0 |
| **merge 成员流**(多成员汇聚) | **EJECT + tester 重注入** | **304** | 304 | **1216** |
| **after-hold 单成员**(head 到达时外部 after 未清) | **EJECT + tester 重注入** | **51** | 51 | **202** |
| branch 兄弟腿 | 不 eject 到达流;兄弟流由 tester 注入 | legs 149 | 125 | 353 |
| 两阶段 allreduce root 重启(F16 衔接边) | 不 eject;tester 注入下行流 | 2 | 2 | 4 |

结论:**消息内 eject 的唯一来源是 reduce 汇聚([A1] 近似)**。multicast/unicast
已经零 eject,只剩“兄弟腿注入走本地口”这一非 eject 开销。

### 11.1 用户提案(2025-11-07,五点)

1. 每个 router 在 output unit 侧增加 temp flit buffer,存 multicast 兄弟腿
   副本或 reduce 的暂存成员流;
2. 用 mux 把 crossbar 出口与 temp buffer 接入 output unit;
3. multicast 多腿时兄弟腿复制源 flit **同步**外发,temp buffer 与 input VC
   缓冲同大小即可;一路 pending 则源端 input VC 也 pending;
4. reduce 多流异步到达 → 缓冲收集齐 + 出路可发后,下发 reduce 后的 flit
   (**只模拟链路行为,不做实际运算**);
5. temp buffer 不满足发送条件时,mux 接通 crossbar 出口。

### 11.2 评估结论(逐条)

| 提案 | 结论 | 必须补充/修正的点 |
|---|---|---|
| ① temp buffer 放 output 侧 | **可行,方向正确** | 必须解决 **credit 归属**:gem5 的 outvc 在 SA 阶段分配并扣 credit;若 temp 队列不记账,等于多出一级不受 credit 管理的缓冲,破坏基于 credit 的死锁证明。**推荐做法:temp buffer 不新建无主队列,而是预留若干输出 VC**(每 port 若干)专供 temp 路径,flit 进入 temp 时即扣减下游信用,mux 只做数据通路选择 |
| ② mux(crossbar / temp → OutputUnit) | **可行** | 需明确 **LT 阶段与链路调度照旧**(否则 `per-link flits` 对账口径会漂);temp 侧 flit 也必须走 `OutputUnit` 的链路调度,不能直插链路 |
| ③ multicast lockstep(同步复制、源 VC 随最慢腿 pending) | **死锁上安全,性能上有代价** | ①**死锁**:F17 保证「行轴到达 → 腿只能是 row 或 col;列轴到达 → 腿只能是 col」,hold-set 只可能是 `{row}`/`{col}`/`{row,col}`,永不出现 col→row 边;且 garnet 的 E/W、N/S 是物理互不相交的有向 link,同行反方向不共享资源 → 依赖图仍无环。需加**编译期断言**(每 fork 的腿或同向、或 row→col)+**运行时断言**(腿里出现 col→row 即 panic)。②**性能**:lockstep 的队头耦合会把不同维度的拥塞绑在一起(混轴腿:`row+col` 分叉 s1-a **69** 处、s4-a **81** 处),一路慢则另一路信用/链路空转;同轴双腿(如同一列上向北+向南)同样互相拖累 |
| ④ reduce 暂存(收集齐 → 下发,不做运算) | **可行,收益最大** | ①**链路字节不变**(成员各自 hop + 延续 hop 都已在 links.csv,下发延续流即 `cont.bytes`);②成员 flit 进 merge buffer 时应**立即向上游归还 credit**(buffer 是输入 VC 的扩展);③**池容量**:按 lclock 重叠的并发峰值估算,最忙 router 需要 **18 432 B = 144 flits = 12 组并发**(r2c1;s4-a 同),次之 12 288 B(r2c4/r1c4)——远大于 `buffers_per_data_vc=4`,必须参数化(`--merge-buffer-flits`);④**CDG 扩图**:merge buffer 作为额外缓冲级,需把 `(成员链路) → merge buffer → 延续链路` 加入编译器的类 CDG 检查;⑤**新能力**:当前 router 不造包(只有 tester/NI 造),router 内下发延续流需合成 flit(packet id/vnet/route.trace_id/msg_ptr);**替代方案**:merge buffer 仅作“等待场所”,fire 后仍由 tester 注入(改动小、语义等价、不需要造包) |
| ⑤ mux 在 temp 不可发时接 crossbar | **需改写规则** | 不能用“有货但发不出就永久让位”(会造成 temp 饥饿);应为**每周期 work-conserving 公平仲裁**(round-robin 或 per-port 独立),“暂不可发”仅指资源条件(credit/链路),**不得**包含“等同伴腿”这类协议条件,否则 lockstep 退化为取消 |

### 11.3 关键更正记录(避免按错误前提设计)

初评曾判断「同向双腿(如 `col+col`)落在同一输出 port,lockstep 需
`vcs_per_vnet ≥ 2`」——**该判断错误,已用数据推翻**:

- 「同向」指**同一条轴**,不等于**同一个 port**。示例 **m00180**(A14,
  multicast,354 B,源 r2c2):`t000862` 沿第 2 行西行到 r2c0 后,腿为
  `t000901 r2c0→r1c0`(North 口)+ `t000902 r2c0→r3c0`(South 口)——
  两腿同为 col 轴但**不同 port**,各有独立 outvc/credit,lockstep 可同时授予;
- 同一 router 同一方向只通向唯一邻居,因此「同 port 双腿」等价于
  「同 msg 同链路重复流」;`-xy` trace 的重复流为 **0**,实测分叉中
  同 port 冲突组数 = **0**(s1-a 119 个分叉全部不同 port,s4-a 251 个全部不同 port)。
- 因此 **P2 不需要提高 `vcs_per_vnet`**;只有旧 trace 的重复双流
  (t001658/t001659 型)才会撞同一 port。

### 11.4 建议的实施顺序(待批准)

| 阶段 | 内容 | 收益 | 风险 |
|---|---|---|---|
| **P1** | reduce merge buffer(唯一剩余 eject 来源),先采用“buffer 只作等待场所、fire 后仍由 tester 注入” | 消除全部消息内 eject;省 2 次本地口穿越 + 1 次 dir pop + tester 唤醒 | 中:容量参数、上游 credit、CDG 扩图 |
| **P2** | multicast lockstep temp buffer | 仅省兄弟腿的本地口往返(multicast 已零 eject) | 中:队头耦合、mux 公平仲裁、可选 router 造包 |
| P3 | 真做加法(格式/精度)或网内 1→k 复制 | 结构保真度 | 很高:需改 trace 模型与对账口径 |

### 11.5 待拍板的问题(实现前必须确认)

1. **credit 归属**:temp buffer 用“预留输出 VC”(推荐)还是独立池自建 credit?
2. **reduce 延续由谁发出**:tester 注入(推荐,改动小)还是 router 造包(更保真)?
3. **merge 池容量**:按 144 flit/port 峰值上界预留,还是取更小值并接受吞吐上限?
4. **mux 仲裁**:轮转 / 优先级 / per-port 独立?
5. **P2 是否立项**:multicast 已零 eject,仅剩注入路径的延迟收益。

### 11.6 落地记录(2025-11-07):multicast 网内复制已实现,受同轴约束

**实现形态(不是 temp buffer + mux,而是上游原地复制)**:

| 部件 | 改动 |
|---|---|
| `GarnetNetwork` | `trace_mcast_replication` Param(`off`/`serial`/`parallel`,默认 `off`)→ `traceMcastMode()` 0/1/2 与 `maxCopiesPerInport()`(off/serial=1, parallel=4) |
| `TraceReplay` | `HookResult::copies`;`ArrivalEntry::replicate` 在 `loadPlan` 预计算;**只有同轴扇出才复制**,混轴扇出保留 `relayLeg` 回退;stats `trace_mcast_copies`;事件日志新增 `act=COPY cont=<tid>` |
| `InputUnit` | `TraceVc::copies[]`(每腿 outport/dest/net_dest/outvc)+ `copy_pos` + `primary_sent`;每腿 outvc 在头部授予时分配、活满整个包 |
| `SwitchAllocator` | 请求结构从单值 `m_port_requests` 改为 per-inport `(outport,invc,leg)` 列表;SA-I 按 mode 产生 1 或 k 条腿请求(parallel = 跨 port 全或无预检);SA-II 按 outport 独立仲裁同一 inport 的多腿请求;新增 `grantLeg()`;**所有腿发完才 pop 输入 VC** |
| `CrossbarSwitch` | 每 inport 每拍 pop 上限 = `maxCopiesPerInport()` |
| `flit` | `clone()` / `clone(MsgPtr)`——每副本必须有自己的 flit 对象**和自己的 Message 对象**(Message 的 last-enqueue time 是每消息字段,共享会触发 `MessageBuffer ... dequeued early` 断言) |

**关键实测结论(推翻 §11.2 的“死锁上安全”判断)**:**跨维(row+col)且多 flit**
的扇出在 router 内复制会死锁(`s4-layer-a`/`s4-layer-b`,serial 与 parallel 均触发
`netifs03: possible network deadlock in vnet 0`,50000 cycle 阈值)。

三项判决实验(临时放宽规则后逐一跑 s4-layer-a parallel):

| 实验 | 规则 | 结果 |
|---|---|---|
| A | 跨维复制,仅限**单 flit** 扇出包 | ✅ 正常完成 |
| B | 跨维复制,仅限**多 flit** 扇出包 | ❌ **死锁**(复现) |
| C | 同轴复制(全尺寸) | ✅ 正常 |

⇒ **死锁的充要条件是「跨维 ∧ 多 flit」**,不是单纯跨维。

**机制(50 140 000 tick 的现场 dump 佐证)**:多 flit 包跨维复制时,两条腿的 outvc
全程保留,而**每个 flit 都需要两维的 credit 同时就绪**;于是包一边持有某一维的
缓冲槽(已发出的副本在飞),一边等另一维的 credit —— 这种“两阶段保留”正是
维序路由禁止的形态。现场(row 0)可见一串西行包各自占满下游 `inEast` VC
(rec122/158/188/169,`nflit4` 全满、`outWest credit0`),而每个这样的包同时持有
**已派发的 North 副本**(`copies[rec61->North pos1]`、`rec154->North`、
`rec189->North`),即“持有列、等待行”;闭环的另一侧是“持有行、等待列”。
单 flit 包不存在跨 flit 的等待,故安全。

**最终规则(冻结)**:`replicate = 同轴扇出 ∨ 扇出包 = 1 flit`。多 flit 的跨维扇出
继续 eject + tester leg。

**数据(四窗口,repeat=1)**:

| 窗口 | 复制分叉(其中单 flit 跨维) | `trace_mcast_copies` | `branch_legs` off→serial/parallel |
|---|---|---|---|
| s1-layer-a | 56 (36) | 80 | 149 → 69 |
| s1-layer-b | 52 (32) | 76 | 125 → 49 |
| s4-layer-a | 184 (116) | 280 | 353 → 73 |
| s4-layer-b | 184 (116) | 280 | 329 → 49 |

静态预测(按最终规则)与运行时 `trace_mcast_copies` **完全一致**。

**验收(s4/s1 四窗口 × 3 模式)**:

- 12/12 运行 `trace replay complete`,无 panic/断言;
- **逐链路 flit vs `links.csv`:76 条链路零差异**(总量 13633/11920/47636/42904
  三模式完全相同);
- `reconcile_event_log.py` **A–F 全 PASS(12/12)**;
- `off` 模式与改动前**逐位一致**(`branch_legs`/`relay_*` 统计完全相同);
- makespan(s1-a 2333k → 2327k/2331k,s4-a 6926k → 6996k/6938k)。

**后续若要覆盖剩余的“多 flit 跨维”扇出**——路线 1(两维独立 VC)已于
2025-11-07 落地,见 §11.7:

1. ~~让混轴扇出也走复制但给两维独立 VC~~ **已实现**(XY 类模式,§11.7);
2. 每腿**整流拷贝缓冲**(复制点不再与另一维耦合)→ 新增缓冲级,必须把缓冲
   纳入 CDG 扩图检查,且容量 = 包长×腿数(最坏 1536 B/扇出)——未立项;
3. 维持现状——已被路线 1 取代。

### 11.7 落地记录(2025-11-07):XY 类模式——两维独立 VC 打开跨维多 flit 复制

**动机**:§11.6 把跨维复制限制在单 flit(死锁条件 = 跨维 ∧ 多 flit)。本节
用**两维独立 VC**解除该限制:行腿与列腿持有**互不相交的 VC 类**
(行腿 = VC offset 0,列腿 = VC offset 1),依赖只在**同类内**等待,类间只有
`row→col` 的**单向升级**边 —— 经典 dateline 论证:环必须类内闭合,而类内是
单调维序链,闭合不了。跨维复制包"同时持有两维 VC"不再构成两阶段保留闭环:
它对列 VC 的获取永远发生在行 VC 之后(升级方向),且从不反向索要行资源。

**作用范围(全网统一,无"只约束复制节点"的中间态)**:死锁是全局性质,
等待环可以穿过任何一跳,部分约束无法证明。但落地代价极小:
- 分类是**机械规则**(腿方向 E/W→类0,N/S→类1),不依赖 plan 语义;
- 普通流(不转弯、不复制)在规则下行为不变(类单调,自然满足);
- 真正被类约束"卡住"的只有转弯/复制点——正是它该发力的位置。

**实现(全部为既有管道的重新启用,无新结构)**:

| 部件 | 改动 |
|---|---|
| `TraceReplay::hook` | `hr.cls` / `CopyInfo.cls` 按腿方向机械映射(E/W→0,N/S→1);仅 `mcast_mode==2` 启用,其余档 `cls=-1`(不约束) |
| `InputUnit::TraceVc::Copy` | 增加 `cls` 字段 |
| `SwitchAllocator::grantLeg` | 副本腿用自己的 cls 调 `select_free_vc(vnet, cls)`(`OutputUnit` 的类受限分配是 F10 遗产,直接复用) |
| `NetworkInterface::calculateVC` | 恢复 `trace` 参数:trace 流注入必须从 **class 0(行段)** 起步——否则流可能生在 col 类随后又走行腿(类下降),是论证唯一不能容忍的形态;`vcs_per_vnet==1` 时自动旁路 |

**生效条件与类→VC 映射**:`--trace-mcast-replication ∈ {serial, parallel}`
**且** `--vcs-per-vnet >= 2` **且为偶数**(driver 强制 fatal;GarnetNetwork
构造期对绕过 driver 的配置 warn,`grantLeg` 有 panic 兜底)。

**类→VC 映射(offset 相对 vnet base)**:类 0(行腿)占**偶数** offset
`0,2,4,…`,类 1(列腿)占**奇数** offset `1,3,5,…`;vcs=2·Q 时每类 Q 个 VC
等深。`select_free_vc`/`has_free_vc(vnet, cls)` 在该类自己的偶/奇 offset 上
轮询;NI 注入(`calculateVC`)只取偶 offset(流必须生于类0)。

| vcs_per_vnet | 类0(行)可用 VC | 类1(列)可用 VC |
|---|---|---|
| 2 | {0} | {1} |
| 4 | {0, 2} | {1, 3} |
| 6 | {0, 2, 4} | {1, 3, 5} |

vcs>2 的富余深度让行/列各自吸收更多 credit 往返(s1-a makespan:
vcs=2 1999k/1988k → vcs=4 1779k/1771k)。offset 2·Q 及以上不存在
(vcs=2·Q 恰好用满);非 trace 流不受映射影响(cls=-1 无约束)。
1 类(vcs=1)时类机制退化,回退为 §11.6 的同轴/单 flit 规则。
编译器的类-CDG 检查(plan 编译时)仍是窗口级正确性证明。

**验证(四窗口,`--vcs-per-vnet=2`)**:

| 检验 | 结果 |
|---|---|
| 完成 | off/parallel × 四窗口 repeat=1 + **parallel repeat=2** 全部 `trace replay complete`,无 panic |
| 逐链路 flit vs `links.csv` | 76 条零差异(13633/11920/47636/42904) |
| `reconcile_event_log.py` | A–F 全 PASS |
| 复制覆盖 | `trace_mcast_copies` 80/76/280/280(与静态预测一致),`branch_legs` 149→69 / 353→73 |
| makespan(vcs=2) | off 2004k/1719k/5814k/5329k → parallel 1988k/1704k/5772k/5308k(−0.4%~−0.9%) |

**基线影响(重要)**:`vcs_per_vnet` 是全局参数。本改动**只在 trace 流的类分配
上生效**(非 trace 流、以及 `mcast_mode!=2` 的 trace 流的 cls 仍为 -1,
`calculateVC`/`select_free_vc` 行为不变),因此:
- `vcs=1`:本节逻辑自动旁路,§11.6 行为与既有基线不变;
- `vcs=2` + trace + parallel:这是新模式,数字必须注明
  (`--trace-mcast-replication=parallel --vcs-per-vnet=2`);
- 非 trace 模式:不受影响。

**结论**:多 flit 跨维扇出现在也走网内复制;残余 tester leg 全部来自
**EJECT 兜底**(col→row/U 型,F17 保证正常 plan 不出现)与
**merge/after-hold**([A1],唯一剩下的消息内 eject,见 §11.2 评估)。
