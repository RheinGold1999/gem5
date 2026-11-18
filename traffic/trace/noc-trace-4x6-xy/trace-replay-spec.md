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
**在评估、未批准:** router 内 reduce 合并缓冲(§11.1-④),不得据此实现。
(multicast 由 router 内组播引擎实现,见 §11;旧的
`--trace-mcast-replication` 已删除。)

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
| `src/mem/ruby/network/garnet/TraceReplay.{hh,cc}` | plan 加载、释放组、钩子行为表(§5.1/5.2)、**`turn_allowed()`(X1)**、fan-out 计划(`HookResult.copies` → router 内组播引擎,§11) |
| `src/mem/ruby/network/garnet/InputUnit.cc` 等 | 头 flit 钩子接入(REWRITE/EJECT/terminal)、引擎准入(peek→admit)、`RouteInfo::trace_id` 随流携带 |
| `src/mem/ruby/network/garnet/router_in_network/*` | fork buffer / 分支发送 / 归约引擎(唯一复制路径,§11) |
| `src/mem/ruby/network/garnet/SwitchAllocator.{hh,cc}` | 每端口统一仲裁(普通 flit + internal 请求,§11) |
| `src/mem/ruby/network/garnet/CrossbarSwitch.cc` | 每 inport 每拍 1 flit + internal slot |
| `src/mem/ruby/network/garnet/NetworkInterface.cc` | `calculateVC` 无 class 约束(trace/合成都一样) |
| `src/mem/ruby/network/garnet/Router.{hh,cc}` | `traceHook` / `traceOutportForNext`(四方向) |
| `src/mem/ruby/protocol/AIGCIC_NOC-*.sm` | `RELAY_PUTX`:L1 转发 vnet0 + 本地完成;dir 静默 pop |
| `src/mem/ruby/structures/TraceScheduler.*` | §5.4 协议 |
| `src/cpu/testers/garnet_synthetic_traffic/*` | `TRACE_` 模式 + §5.3 FSM(`extraData` 高 32 位 = 全局 rec id+1,低 32 位 = burst 字节) |
| `configs/example/aigcic_noc_synth_traffic.py` | `--synthetic=trace --trace-plan=<dir>/_plan/plan.txt --trace-repeat --inter-layer-cycles --trace-event-log` |

---

## 6. 统计与分析口径

**默认配置(当前分支)**:`--vcs-per-vnet=2`、`--router-latency=2`
(flit 在输入 VC 等 latency−1 拍再进 SA)、`--enable-multicast`(带 fan-out
的 plan 必须打开)、tap 形状 `copybuf`。下文 §6 基准表与 §11 的数字凡未注明者
均按各自运行时的 config.ini 为准;旧基线(vcs=1/latency=1/off)用的
`--trace-mcast-replication` 已删除,不再可复现。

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

**已达成**:四窗口编译 0 violation / EXACT;四窗口冒烟全部 WINDOW_DONE、
断言零触发;`reconcile_event_log.py` **A–F 全 PASS**;multicast EJECT 由旧
segmented 模式 200/165/455 降为 **0**。当前分支只有 router 内组播引擎
(旧的 off/serial/parallel 三档与 copy-leg 已删除,§11);四窗口 × copybuf/branch
全部 reconcile A–F PASS + 逐链路 flit EXACT。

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

## 11. router 内复制与暂存(已实现:multicast 复制;未实现:reduce 合并缓冲)

> 状态:**multicast 网内复制已实现**,且现行实现只有一种:router 内组播引擎
> (§11.2 的 serial/parallel 复制 **已从本分支删除**,perflit/packet/tap-bw
> 也一并删除;§11.2/§11.3/§11.5 保留为历史记录,数字不可用当前 build 复现)。
> **reduce 暂存仍为讨论稿未实现**(§11.1-④),不得据此写代码。
> §11.0/§11.1 是最初评估记录(供追溯)。
> 现行语义:带 fan-out 的 plan 必须开 `--enable-multicast`(否则加载期 fatal),
> 分支按该 vnet 的空闲 out-VC 发送,不再有 VC class;tap 只有 `copybuf`/`branch`
> 两种形状(§11.5.2)。现行参考 makespan(copybuf):2 167 000 / 1 822 000 /
> 6 439 000 / 5 891 000,branch:2 131 000 / 1 821 000 / 6 502 000 / 5 927 000
> （fork buffer 读出与 router 流水线对齐后的数字,见 §11.5.2）。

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

### 11.1 评估摘要(初评提案 → 落地时的修正)

用户提案五点:①output 侧 temp flit buffer;②mux(crossbar/temp → output unit);
③multicast 腿同步外发(lockstep);④reduce 暂存收集齐再下发(不做运算);
⑤temp 不可发时 mux 接通 crossbar。

评估修正(落地时偏离提案的地方,均有依据):

- **①②被放弃**:未记账的 temp buffer 会成为 credit 体系外的一级缓冲,
  破坏死锁证明;若给它记账则等价于"预留输出 VC"——不如直接做
  **上游原地复制**(credit 全复用,见 §11.2),mux/仲裁/预留池全部不需要。
- **③lockstep 的"同 port 双腿"担忧不成立**:同轴 ≠ 同 port(m00180 实例:
  r2c0 的 North+South 双腿);同 port 双腿 ⇔ 同 msg 同链路重复流,
  `-xy` trace 为 0(119/251 个分叉全部不同 port)。
- **④reduce 暂存是唯一剩余的 eject 来源**(§11.0),仍是唯一未立项项:
  关键参数为池容量(并发峰值实测 18 432 B ≈ 144 flits,r2c1)、
  上游 credit 归还时机、CDG 扩图检查、"router 造包 vs tester 注入"
  的取舍;**未批准前不得实现**。
- **⑤mux 仲裁规则**:若未来引入 temp buffer,必须 work-conserving
  公平仲裁,"暂不可发"仅指资源条件,不得含协议条件(否则 lockstep 退化为取消)。

### 11.2 复制落地(2025-11-07):上游原地复制,`--trace-mcast-replication`

> **历史记录(已删除)**:serial/parallel 复制与 `--trace-mcast-replication`
> 已从 `multicast-reduction-router` 分支删除,fan-out 只由 router 内组播引擎
> 实现。以下内容用于追溯旧数字,当前 build 无法复现。

**实现形态(不是 temp buffer + mux,而是上游原地复制)**:

| 部件 | 改动 |
|---|---|
| `GarnetNetwork` | `trace_mcast_replication` Param(`off`/`serial`/`parallel`,默认 `off`)→ `traceMcastMode()` 0/1/2 与 `maxCopiesPerInport()`(off/serial=1, parallel=4) |
| `TraceReplay` | `HookResult::copies`;`ArrivalEntry::replicate` 在 `loadPlan` 预计算;**只有同轴扇出才复制**,混轴扇出保留 `relayLeg` 回退;stats `trace_mcast_copies`;事件日志新增 `act=COPY cont=<tid>` |
| `InputUnit` | `TraceVc::copies[]`(每腿 outport/dest/net_dest/outvc)+ `copy_pos` + `primary_sent`;每腿 outvc 在头部授予时分配、活满整个包 |
| `SwitchAllocator` | 请求结构从单值 `m_port_requests` 改为 per-inport `(outport,invc,leg)` 列表;SA-I 按 mode 产生 1 或 k 条腿请求(parallel = 跨 port 全或无预检);SA-II 按 outport 独立仲裁同一 inport 的多腿请求;新增 `grantLeg()`;**所有腿发完才 pop 输入 VC** |
| `CrossbarSwitch` | 每 inport 每拍 pop 上限 = `maxCopiesPerInport()` |
| `flit` | `clone()` / `clone(MsgPtr)`——每副本必须有自己的 flit 对象**和自己的 Message 对象**(Message 的 last-enqueue time 是每消息字段,共享会触发 `MessageBuffer ... dequeued early` 断言) |

**关键实测结论(推翻初评“死锁上安全”的判断)**:**跨维(row+col)且多 flit**
的扇出在 **parallel** 档复制会死锁(`s4-layer-a`/`s4-layer-b`,
`netifs03: possible network deadlock in vnet 0`,50000 cycle 阈值)。

三项判决实验(临时放宽规则后逐一跑 s4-layer-a parallel):

| 实验 | 规则 | 结果 |
|---|---|---|
| A | 跨维复制,仅限**单 flit** 扇出包 | ✅ 正常完成 |
| B | 跨维复制,仅限**多 flit** 扇出包 | ❌ **死锁**(复现) |
| C | 同轴复制(全尺寸) | ✅ 正常 |

⇒ **死锁的充要条件是「跨维 ∧ 多 flit ∧ 同拍合取等待」**。

**机制(50 140 000 tick 的现场 dump 佐证)**:parallel 档下两条腿的 outvc 全程
保留,而**每个 flit 都需要两维的 credit 同时就绪**(全或无预检);于是包一边持有
某一维的缓冲槽(已发出的副本在飞),一边等另一维的 credit —— 这种“两阶段保留”
正是维序路由禁止的形态。现场(row 0)可见一串西行包各自占满下游 `inEast` VC
(rec122/158/188/169,`nflit4` 全满、`outWest credit0`),而每个这样的包同时持有
**已派发的 North 副本**(`copies[rec61->North pos1]`、`rec154->North`、
`rec189->North`),即“持有列、等待行”;闭环的另一侧是“持有行、等待列”。
单 flit 包不存在跨 flit 的等待,故安全。

**serial 免疫性(2025-11-07 补充实验)**:serial 档的 SA 每拍只请求**一条腿**
(`nextLeg()` 单值),跨维多 flit 包在任一拍只被**一个维度**反压——腿 A 的授予
完成后腿 B 才开始等列 credit,两维等待被时间上串行化,合取条件不存在,
**不开启类映射也不死锁**(实验:serial + 跨维多 flit + vcs=2 完成,5 896 000 tick)。
因此类映射(偶/奇分维)是 **parallel 档专属**;serial 档所有 VC 等价,
cls 仍为 -1(启用类映射只会把每类深度砍半而无收益)。

**规则演进(冻结)**:初版规则 `replicate = 同轴`(跨维全走 tester leg);
现行规则 `replicate = 同轴 ∨ 扇出包 = 1 flit`(单 flit 跨维安全);
**多 flit 跨维在 parallel 档由 §11.3 的类模式解除,在 serial 档天然安全。**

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
2025-11-07 落地,见 §11.3:

1. ~~让混轴扇出也走复制但给两维独立 VC~~ **已实现**(XY 类模式,§11.3);
2. 每腿**整流拷贝缓冲**(复制点不再与另一维耦合)→ 新增缓冲级,必须把缓冲
   纳入 CDG 扩图检查,且容量 = 包长×腿数(最坏 1536 B/扇出)——未立项;
3. 维持现状——已被路线 1 取代。

### 11.3 XY 类模式(2025-11-07):两维独立 VC 打开跨维多 flit 复制

**动机**:§11.2 的初版规则把跨维复制限制在单 flit(死锁条件 = 跨维 ∧ 多 flit)。本节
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

**生效条件与类→VC 映射**:**仅 `parallel` 档**(serial 的逐拍单维请求天然
无合取等待,不需要也不使用类映射,cls 恒 -1),且 `--vcs-per-vnet >= 2`
**且为偶数**(driver 强制 fatal;GarnetNetwork 构造期对绕过 driver 的配置
warn,`grantLeg` 有 panic 兜底)。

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
1 类(vcs=1)时类机制退化,回退为 §11.2 的同轴/单 flit 规则。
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
- `vcs=1`:本节逻辑自动旁路,§11.2 行为与既有基线不变;
- `vcs=2` + trace + parallel:这是新模式,数字必须注明
  (`--trace-mcast-replication=parallel --vcs-per-vnet=2`);
- 非 trace 模式:不受影响。

**结论**:多 flit 跨维扇出现在也走网内复制;残余 tester leg 全部来自
**EJECT 兜底**(col→row/U 型,F17 保证正常 plan 不出现)与
**merge/after-hold**([A1],唯一剩下的消息内 eject,见 §11.2 评估)。

### 11.4 落地记录(2025-11-07):tap 真实化 —— 副本经 Local 口真实 eject(`--trace-tap-real`)

**语义**:`--trace-tap-real`(默认 **true**;`--no-trace-tap-real` 回退 [A2]
虚拟口径)。到达 router ∈ msg dst 的流,其**副本作为一条 LOCAL 腿**真实穿越
Local output port → NI → dir(`RELAY_PUTX` 仍静默 pop)。这与 [A2] 的虚拟投递
(只记事件、不发 flit)相对。

**serial 模式下的腿顺序(设计决策)**:local 副本排在腿表**最前**——
serial 逐拍授予下,local 交付与网内第一跳同拍起步;若放最后,
副本 tail 要等全包网内发完才进 dir,交付时刻系统性晚半个包,
tap 与依赖释放之间出现人为错拍。parallel 档无顺序问题(同拍授予)。

**关键架构认知(实现中踩出的坑)**:一个 router 可挂**多根 ext_link**
(`l1_cntrl` + `dir_cntrl`),因此有**多个方向都叫 "Local" 的 output port**,
各通向不同 NI。而 vnet0 的 `fromNetQueue` 只在 **dir** 侧注册
(`dir_cntrl.requestToDir`);`l1_cntrl` 的 NI 的 `outNode_ptr[0] == null`。
直接取第一个 "Local" 口会把 tap 副本送进没有 vnet0 接收端的 NI → segfault。
**修复**:local 腿的 outport 不预解析,发送时按 `net_dest` 走
`route_compute` 查路由表(与 EJECT/terminal **完全同路径**),
命中 dir 那根 Local 口;结果缓存在 copy 表项。

**口径**:
- `links.csv` 不变(local 口不进口径),逐链路对账照旧零差异;
- dir 负载真实增加:实测 `dir_cntrl2.requestToDir.m_msg_count` 47(虚拟)→
  133(真实);
- tap 字节闭环:`trace_tap_local_delivered_bytes`(259 056,s1-a)与旧虚拟口径
  `trace_tap_delivered_bytes` 完全相等——每字节一份真实副本;
- `--no-trace-tap-real` 回退:虚拟计数恢复(1067),local 计数 0。

**验证(默认配置,四窗口)**:4/4 完成、逐链路 flit 零差异、A–F PASS、
`trace_tap_local_delivered` = 1067(= 虚拟口径计数,闭环)。

### 11.5 vcs=1 + tap-real 的死锁与本节的 per-flit 修复(`--trace-tap-copy-mode=perflit`)

> **历史记录(已删除)**:`perflit`/`packet`/`--trace-tap-bw` 已随 copy-leg
> 一起删除;当前 tap 形状只有 `branch`(**默认**,见 §11.5.2)与
> `copybuf`(可选,见 §11.5.1)。

**现象(实测)**:`--vcs-per-vnet=1 --trace-mcast-replication=serial
--trace-tap-real`(§11.4 的 packet 形态)在四个窗口里 **3 个死锁**:
s1-layer-a / s4-layer-a / s4-layer-b 在冻结后 50 000 周期触发
`netifsXX: Possible network deadlock in vnet: 0`;s1-layer-b 侥幸完成。
无 tap(`--no-trace-tap-real`)时 4/4 完成、A–F 全 PASS——印证 §11.3 的
X2 论证(单类 XY 无环),说明问题只由 tap 副本引入。
日志:`log/aigcic_noc/trace/vcs1_{notap,tap}_<窗口>/`。

**根因(逐 flit 日志还原,`--debug-flags=RubyNetwork`)**:
副本腿与主腿共用**同一条输入 VC**且**副本在前**(§11.4 的设计决策),
于是同一个包在同一条 VC 上同时持有两类输出资源,构成两阶段持有:

```
输入 VC 腿序列 = copy(0) primary(0) copy(1) primary(1) …
E1  Local 出 VC 要等该包 TAIL 副本才释放      → 一个包独占 Local 口整包时长
E2  copy(N) 排在 primary(N-1)/primary(N) 之后 → 主腿停 ⇒ 副本流尾永不发出
E3  输入 VC 的上游 credit 要等所有腿发完才归还 → 副本停 ⇒ 上游 link credit 不还
```

三条边合成环:**Local 通道 ↦ 网络通道 ↦ Local 通道**。实测的八步环
(s1-layer-a,tick 787 000 冻结)在 `r1c0`/`r2c0` 之间由两条相向列广播
(A=m00209 北向、B=m00217 南向)闭合,`dir NI 40/48` 各持有一条未完成的
副本消息(5/6、4/6 flit)。诊断见 `tap-shadow-fifo-design.md`。

**修复(M2,已实现)**:`--trace-tap-copy-mode=perflit` 让副本的**每个 flit
被重新标记为独立的 `HEAD_TAIL_` 单 flit 包**,于是 NI 收到即回 `free`
credit,**Local 出 VC 逐 flit 释放**(E1 消失);输入 VC 的腿序不变
(E2/E3 仍在),但它们不再能让某个包长期独占 Local 口,环因此无法闭合。

实现点:
- `TraceReplay`/`InputUnit`:LOCAL 副本新增 `Copy::local` 标记
  (`next == 本 router`),作为"是 tap 副本"的判据(port 解析后被缓存,
  不能再靠 `outport == -1` 判断);
- `SwitchAllocator::legOutvc`:`local && perflit` 的腿**恒返回 -1**,
  迫使 `send_allowed` 每拍重新检查 `has_free_vc`;
- `SwitchAllocator::grantLeg`:该腿**不复用**缓存的 out-VC,每 flit
  `select_free_vc` 现取,`select_free_vc` 失败时**放弃本次授予并下拍重试**
  (计入 `routers<i>.sw_perflit_tap_retries`,非致命),随后把克隆 flit
  的 type 改成 `HEAD_TAIL_`;
- `GarnetNetwork`:参数 `trace_tap_perflit`,驱动开关
  `--trace-tap-copy-mode={packet,perflit}`(默认 `packet` = §11.4 原行为,
  逐位不变)。

**门禁调整**:`--trace-tap-real` 的 `vcs>=2` 要求现在只对
`--trace-tap-copy-mode=packet` 生效;`perflit` 在 vcs=1 上已实测 4/4 完成,
故 `vcs=1 + perflit` 直接可用(不再需要 `--allow-unsafe-vcs1`)。

**验证(全部实测)**:

| 配置 | s1-a | s1-b | s4-a | s4-b |
|---|---|---|---|---|
| vcs=1 + packet + tap(对照) | ✗ 死锁 | ✓ 2 542k | ✗ 死锁 | ✗ 死锁 |
| vcs=1 + **perflit** + tap | ✓ 3 270k | ✓ 2 710k | ✓ 9 843k | ✓ 8 837k |
| vcs=1 + notap(参照) | ✓ 2 757k | ✓ 2 349k | ✓ 8 098k | ✓ 7 553k |
| vcs=2 + packet + tap(旧默认,现 opt-in) | ✓ 2 456k | ✓ 2 089k | ✓ 7 082k | ✓ 6 360k |
| vcs=2 + perflit + tap | ✓ 2 471k | — | ✓ 7 100k | — |

- **保真**:perflit 四窗口 `reconcile` A–F 全 PASS;`int_links*.network_link.flits`
  与已认证的 vcs=2 基线**104 条链路零差异**;
  `trace_tap_local_delivered`/`_bytes` 与基线完全相同
  (s1-a 1067 / 259 056,s1-b 830 / 222 176,s4-a 2086 / 794 304,
  s4-b 1849 / 646 784)——每字节仍是一份真实副本。
- **回归**:`packet` 模式在 vcs=2 上 **2 456 000 ticks,与基线逐位一致**,
  说明开关默认值不影响既有结果。
- **代价**:副本按 flit 变成独立协议消息,dir 侧 `requestToDir.m_msg_count`
  总量 s1-a 2695 → 4330(约 ×1.6);vcs=2 下 makespan +0.6%(s1-a)、
  +0.25%(s4-a);vcs=1 下比 notap 慢约 15–22%(这部分主要是 vcs=1 本身的
  VC 压力,packet 形态在 vcs=1 上根本跑不完)。
- `sw_perflit_tap_retries` 四窗口恒为 0 ⇒ 逐 flit 释放从未出现"无 VC 可用"
  的重试,说明 S=1 个 Local VC 已足够。

**结论**:perflit 是 vcs=1 下 tap-real 的**正确性**修复(消除死锁),
但**不是性能优化**。perflit 的定位:① 必须在 vcs=1 上跑 tap 时使用;
② 作为"副本不得独占 Local 出 VC"这一不变式的可验证实现。要真正拿回
吞吐须走 §11.5.1 的 copybuf(已实现,现为可选项;默认已改为 §11.5.2 的
branch)。

### 11.5.1 M3(当时的默认,现为可选项):`--trace-tap-copy-mode=copybuf` —— 每 input 一个副本 buffer

**动机**:perflit 只是把"副本独占 Local 出 VC"的时长压到 1 flit,
副本仍与主流共享同一条 1 flit/cycle 的 Local 通路(以及 SA 授权、
credit、dir NI 准入)。要让"副本对主流零影响",副本必须**完全不进入**
这条通路。

**机制(已实现)**:
- `TraceReplay::hook` 在 LOCAL tap 处不再生成 `CopyInfo` 腿,而是把刚到达
  的 head flit 交给 `Router::pushTapCopy(inport, t_flit)`;副本在该 input
  port 自己的 FIFO(`std::vector<std::deque<flit*>> m_tap_copy_fifos`,
  深度 `--trace-tap-copybuf-depth=16`)里,满则**丢弃**
  (`trace_tap_copy_buf_dropped`),**永不反压主流**。
- `Router::drainTapCopy()`(在每个 `Router::wakeup()` 末尾)每拍从**每个**
  非空 FIFO 取 1 条到 monitor 并删除 —— 即"local out NI 每拍从每个 buffer
  读一条",与普通 Local outport 的 1 flit/cycle **并行**;副本不占 copy leg、
  不占 out-VC、不请求 SA 授权、不占 credit,所以
  `sw_perflit_tap_retries` / `sw_primary_vc_retries` 在 copybuf 下不再出现。
- 副本是独立 `HEAD_TAIL` flit(`set_tap_copy(true)` + 自己的 Message),
  `lat = hook→NI 读` 由 `noteTapCopyRead` 记账;`lat_mean` 实测 1 拍,
  峰值 FIFO 占用 2(每拍每 buffer 只读 1 条)。

**实现点(文件)**:`Router.hh/.cc`(`pushTapCopy`/`drainTapCopy`)、
`TraceReplay.hh/.cc`(`deliverLocalTap(router, hr, inport, t_flit, rec)`,
hook 签名增加 `flit *t_flit`)、`InputUnit.cc:120`
(`m_router->traceHook(m_id, vc, tid, t_flit)`)、`Router::traceHook(...,
flit *t_flit)`、`GarnetNetwork.py/.hh/.cc`(参数 `trace_tap_copybuf` /
`trace_tap_copybuf_depth` + 6 个 `trace_tap_copy_buf_*` 统计 + `lat_mean`
Formula)。**坑**:hook 在 flit 已从输入 VC 取走之后才调用,
`InputUnit::peekTopFlit(vc)` 在空 VC 上返回 `m_buffer.front()`(UB,
实测 `flit::clone` 里 SIGSEGV、`this` 是栈地址)——必须由 hook 透传
`t_flit`,不能再 peek。

**验证(4 窗口,默认 vcs=2 / latency=2 / serial mcast)**:

| window | copybuf makespan | 无 tap(`--no-trace-tap-real --trace-tap-copy-mode=packet`) | 旧 perflit+tap 参照 | 副本数 / 字节 | reconcile |
|---|---|---|---|---|---|
| s1-layer-a | 2 313 000 | 2 313 000 | 2 471 000 | 1067 / 259 056 | PASS |
| s1-layer-b | 1 971 000 | 1 971 000 | 2 102 000 | 830 / 222 176 | PASS |
| s4-layer-a | 6 621 000 | 6 621 000 | 7 100 000 | 2086 / 794 304 | PASS |
| s4-layer-b | 6 069 000 | 6 069 000 | 6 406 000 | 1849 / 646 784 | PASS |

- **逐位一致性证明**:copybuf 与 no-tap 的 `events.txt` 去掉 `TAP_LOCAL`
  /`TAP` 记账行后**逐字节相同**;`ext_in_link_utilization` /
  `ext_out_link_utilization` 逐值相同;makespan 四窗口逐值相同。即"副本
  对主流时序影响严格为零",这是当时把 copybuf 设为默认的验收依据
  (现在的默认是 branch,见 §11.5.2)。
- 相对旧 perflit+tap 参照快 6.4% / 6.2% / 6.8% / 5.3%(副本不再挤占 Local 口
  与协议 buffer)。
- 副本投递保真:每字节仍是一份真实副本,计数与 perflit 基线一致。

**门禁**:copybuf 需要 `--trace-tap-real`(否则 fatal,并提示 no-tap 基线
该用 `--trace-tap-copy-mode=packet`);与 `--trace-tap-bw > 0` 互斥;
`--trace-tap-copybuf-depth >= 1`。`--trace-tap-copy-mode=perflit` /
`packet` 仍可显式选用(§11.5 的历史对照与 vcs=1 分析)。

### 11.5.2 默认:`--trace-tap-copy-mode=branch` —— 拷贝作为组播分支

`--enable-multicast` 打开时,tap 拷贝走 router 内组播引擎(这是**默认**
形状,`copybuf` 为可选):不克隆进
input 端口 FIFO,而是作为被 tap 包的**额外 LOCAL 分支**共享 fork buffer,
再以真正的多 flit 包从 **Local 输出端口**发出(自己的 out-VC / credit /
统一仲裁)。数据通路不需新代码(`deliverLocalTap` 在 copybuf 关闭时本来
就会把 Local `CopyInfo` 放进 `HookResult.copies`),branch 模式是显式门禁
+ 放弃策略。

**门禁**(config 期 fatal):需要 `--trace-tap-real` 与 `--enable-multicast`;
tap 形状只有 `copybuf|branch` 两种(perflit / packet / `--trace-tap-bw`
已随旧复制路径删除)。

**放弃**(`--multicast-tap-abandon-cycles`,**默认 0 = 永不放弃**;N>0 才
有损):只有 LOCAL
分支、且**尚未发出任何 flit**(卡在申请 Local out-VC)时可放弃;阻塞超过阈值
即丢弃该分支尚未发出的引用(计数 `multicast_tap_branch_abandoned` /
`multicast_tap_flits_dropped`),网络内分支永不丢弃。已持有 out-VC 的分支
永不放弃——out-VC 只能由下游 TAIL 的 free-signal 释放,截断会让 VC 泄漏
或与下游 VC 状态失配。s4-layer-a 阈值 8 实测:12 分支放弃、81 flit 丢弃、
793 包全部完成、reconcile PASS、makespan 6 829 000。

**对照**(两列都开 `--enable-multicast`,其余参数相同):

| window | branch(默认) | copybuf | 差 | reconcile | 每链路 flit |
|---|---|---|---|---|---|
| s1-layer-a | 2 131 000 | 2 156 000 | −1.2% | PASS | EXACT 13633 |
| s1-layer-b | 1 821 000 | 1 819 000 | +0.1% | PASS | EXACT 11920 |
| s4-layer-a | 6 502 000 | 6 439 000 | +1.0% | PASS | EXACT 47636 |
| s4-layer-b | 5 927 000 | 5 891 000 | +0.6% | PASS | EXACT 42904 |

**流水线对齐(重要)**:fork buffer 的读出遵守 router 流水线——存入的 flit
在 `到达拍 + pipe_stages-1` 才对分支可读(`flit_ready_cycle` + 对应的
router wakeup),与 stock 输入 VC 的 SA 驻留一致,引擎不再每跳省 1 拍。
对齐前 branch 曾"快 3.8–4.4%"(2 167k/1 822k/6 431k/5 888k 对
2 072k/1 779k/6 318k/5 780k),那是每跳 −1 拍的调度相位效应,不是 tap 传输
差异。对齐后两形状差 ±1.2% 以内,剩下的只是传输本身:branch 拷贝持有
Local out-VC、在 Local 口串行;copybuf 拷贝走并行 FIFO、不碰 Local 口。
tap 拷贝走 Local **ext** link,不改变 `int_links`,每链路计数仍 EXACT。
组播引擎不是瓶颈:0 次 admission 失败、默认 0(永不放弃)下 0 放弃、
每 router 峰值占用 2/2/5/5。

**注**:默认形状改为 branch 后,§11.5.1 的 copybuf 表(copybuf 与 no-tap
逐 tick 相同,2 313 000 等)只是**可选项参照**;"引擎关闭"时代的基线
(copy-leg 复制、2 313 000 等)当前已不可复现——带 fan-out 的 plan 关闭引擎
会在加载期 fatal,那组数字只作历史对照。
