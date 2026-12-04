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
以及本节专属的 **X1–X3**。**F18(写响应 B,§12)已实现并冻结:`--trace-write-ack`
为 trace 模式默认开(2025-12-01 起;`--no-trace-write-ack` 关闭;仅引擎
组合自动关闭,见 §12.4)。**ack 域 = unicast-only(2025-12-01 晚起,
multicast/reduce/allreduce 不回 B,§12.4)**。注:同日 flit-datagram 仲裁亦
改为全模式默认开(AGENTS.md §2),write-ack × datagram 组合已在四窗口全绿
验证(§12.7),**两个默认叠加 —— 默认 trace 运行 = datagram + vcs=1 +
write-ack(unicast-only)**。**
**本窗口废止/不启用:** F3、F4(规则 a/b,已被 [A3] after-only 取代),
F10(dateline 两类 VC,本窗口不需要——见 X2)。
**在评估、未批准:** router 内 reduce 合并缓冲(§11.1-④)与 wire 级
ack-combining(§12.6),不得据此实现。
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
- **F18 写响应 B(trace 模式默认开,2025-12-01 起;规格 §12,已实现)**:
  `--trace-write-ack` 打开时,每个**真实 dir pop 的 unicast** trace W 在 pop 后
  向该消息 `Requestor` 回一条 `RELAY_ACK`(control 类,恒 1 flit,vnet2);
  **multicast / reduce / allreduce 记录不回 B**(fire-and-forget,运行时计入
  `trace_ack_suppressed`,分类来自 plan 末列 `skind`,§12.4);REWRITE 中继不
  pop、不产生 B。`--no-trace-write-ack` 显式关闭(恢复 F9 零响应,与旧基线
  逐位一致);仅 `--enable-multicast` / `--enable-reduction` 下自动关闭
  (显式要求则 fatal)—— datagram 组合已验证(§12.7),两个默认叠加生效。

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

**实现状态(2025-12-03)**:上述规范语义已落地——`--trace-discipline`
(choices `after-only`/`burst-group`,**默认 `after-only`**,仅 trace 模式有效)
接入 tester(`GarnetSyntheticTraffic::traceIssueHead`,rule b 仅在
burst-group 下生效)。验证:burst-group 与全部既有基线**逐位一致**
(s1-a events cmp 相同);after-only 四窗口 reconcile A–F+G PASS + per-link
EXACT,makespan 较 burst-group **−23.3/−25.7/−27.3/−27.8 %**
(1816000/1508000/4687000/4270000 vs 2367000/2029000/6447000/5915000,
dg+vcs1+unicast-ack 口径)。历史口径(A3 废止依据,2026-11 vcs=2+repeat=2):
READY head 被异 msg 组压住 1548/1349/4792/4666 次,中位 35/52/100/105 cyc;
当时 makespan −11~16% —— 现行默认下网络更快(dg vcs=1),注入侧组串行化
占关键路径比例更大,故收益扩大到 −23~−28 %。**所有 2025-12-03 之前的
makespan 基线均为 burst-group 语义**,复现时加 `--trace-discipline=burst-group`。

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
| `src/mem/ruby/network/garnet/router_in_network/*` | fork buffer / 分支发送 / 归约引擎(engine-on 复制路径,§11) |
| `src/mem/ruby/network/garnet/SwitchAllocator.{hh,cc}` | 每端口统一仲裁(普通 flit + internal 请求,§11) |
| `src/mem/ruby/network/garnet/CrossbarSwitch.cc` | 每 inport 每拍 1 flit + internal slot |
| `src/mem/ruby/network/garnet/NetworkInterface.cc` | `calculateVC` 无 class 约束(trace/合成都一样) |
| `src/mem/ruby/network/garnet/Router.{hh,cc}` | `traceHook` / `traceOutportForNext`(四方向) |
| `src/mem/ruby/protocol/AIGCIC_NOC-*.sm` | `RELAY_PUTX`:L1 转发 vnet0 + 本地完成;dir 静默 pop(`--trace-write-ack` 时 pop 后回 `RELAY_ACK` 给 `Requestor`,§12) |
| `src/mem/ruby/structures/TraceScheduler.*` | §5.4 协议 |
| `src/cpu/testers/garnet_synthetic_traffic/*` | `TRACE_` 模式 + §5.3 FSM(`extraData` 高 32 位 = 全局 rec id+1,低 32 位 = burst 字节) |
| `configs/example/aigcic_noc_synth_traffic.py` | `--synthetic=trace --trace-plan=<dir>/_plan/plan.txt --trace-repeat --inter-layer-cycles --trace-event-log` |

---

## 6. 统计与分析口径

**默认配置(当前工作区,2025-11-30)**:`--vcs-per-vnet=2`、
`--router-latency=3`(flit 在输入 VC 等 latency−1 拍再进 SA)、
`--ni-out-latency=2`、`--buffers-per-data-vc=8`;**`--enable-multicast`
关闭**,fan-out 由 `--trace-fanout-reinject`(engine off 时 driver 默认打开)
实现:hook 只改写直行/首选 continuation,fork router eject,归属 tester 通过
`relayLeg(...)` 重新注入其余腿;`--enable-multicast` 打开时切回 router 内
fork 引擎并强制 reinject 关闭,两者互斥。tap 默认 `copybuf`、
`--trace-tap-copybuf-depth=32`;`branch` 需 `--enable-multicast`。下文 §6
基准表与 §11 的数字均按各自运行时 config.ini 为准(旧表在 vcs=2 /
router_latency=2 / buffers=4 / ni=1 / engine-on branch 下测得,不是当前默认);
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
- 不得为 trace 模式引入写响应、DRAM 往返、GETX/DATA。**唯一豁免:**
  `--trace-write-ack`(§12,F18;trace 模式默认开,datagram 组合已验证叠加)
  允许写响应 `RELAY_ACK`
  (control 类,无 DRAM 往返、无 GETX/DATA、无数据内容);`--no-trace-write-ack`
  或引擎自动关闭时本条禁令原样生效。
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

# 写响应 B(§12,trace 模式默认开;engine-off 专用,虫洞与 datagram 均可
#   —— datagram 组合已四窗口全绿验证,两个默认叠加。--enable-multicast /
#   --enable-reduction 下自动关闭,显式加 --trace-write-ack 则 fatal;
#   --no-trace-write-ack 恢复 F9 零响应,与旧基线逐位一致)
#   --sim-cycles 需为 ACK_DRAIN 预算余量
```

---

## 11. router 内复制与暂存(已实现:multicast 复制;未实现:reduce 合并缓冲)

> 状态(2025-11-30):fan-out 复制有**两条互斥的现行路径**:(a) **默认**的
> eject + 归属 tester 重新注入(`--trace-fanout-reinject`,engine off 时 driver
> 默认打开;hook 只改写直行/首选 continuation,其余腿由 `relayLeg(...)` 注入);
> (b) **可选的** router 内组播引擎(`--enable-multicast`;§11.2 的
> serial/parallel copy-leg **已删除**,perflit/packet/tap-bw 也一并删除;
> §11.2/§11.3/§11.5/§11.6 保留为历史记录)。两者同时设置是 fatal;带 fan-out
> 的 plan 只在两者都未设置时才在加载期 fatal。
> **reduce 暂存仍为讨论稿未实现**(§11.1-④),不得据此写代码。
> §11.0/§11.1 是最初评估记录(供追溯)。
> 分支按该 vnet 的空闲 out-VC 发送,不再有 VC class;tap 形状 `copybuf`
> (driver 默认)/`branch`(需 engine),见 §11.5.2。§11.5.2/§11.7/§11.8 的
> branch/copybuf 数字均为 **engine-on、旧 latency/buffer 配置**下的参考,
> 不是当前 driver 默认列(见 §11.9)。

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
> 一起删除;当前 tap 形状只有 `copybuf`(driver 默认,见 §11.5.1)与
> `branch`(需 engine,见 §11.5.2)。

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
② 作为"副本不得独占 Local 出 VC"这一不变式的可验证实现。copybuf 现为
driver 默认(engine off + reinject);branch 需 engine on,见 §11.5.2。

### 11.5.1 M3(当前默认):`--trace-tap-copy-mode=copybuf` —— 每 input 一个副本 buffer

**动机**:perflit 只是把"副本独占 Local 出 VC"的时长压到 1 flit,
副本仍与主流共享同一条 1 flit/cycle 的 Local 通路(以及 SA 授权、
credit、dir NI 准入)。要让"副本对主流零影响",副本必须**完全不进入**
这条通路。

**机制(已实现)**:
- `TraceReplay::hook` 在 LOCAL tap 处不再生成 `CopyInfo` 腿,而是把刚到达
  的 head flit 交给 `Router::pushTapCopy(inport, t_flit)`;副本在该 input
  port 自己的 FIFO(`std::vector<std::deque<flit*>> m_tap_copy_fifos`,
  深度 `--trace-tap-copybuf-depth=32`)里,满则**丢弃**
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

**验证(历史配置:vcs=2 / latency=2 / serial mcast;packet 形状已删除)**:

| window | copybuf makespan | 无 tap(`--no-trace-tap-real`) | 旧 perflit+tap 参照 | 副本数 / 字节 | reconcile |
|---|---|---|---|---|---|
| s1-layer-a | 2 313 000 | 2 313 000 | 2 471 000 | 1067 / 259 056 | PASS |
| s1-layer-b | 1 971 000 | 1 971 000 | 2 102 000 | 830 / 222 176 | PASS |
| s4-layer-a | 6 621 000 | 6 621 000 | 7 100 000 | 2086 / 794 304 | PASS |
| s4-layer-b | 6 069 000 | 6 069 000 | 6 406 000 | 1849 / 646 784 | PASS |

- **逐位一致性证明**:copybuf 与 no-tap 的 `events.txt` 去掉 `TAP_LOCAL`
  /`TAP` 记账行后**逐字节相同**;`ext_in_link_utilization` /
  `ext_out_link_utilization` 逐值相同;makespan 四窗口逐值相同。即"副本
  对主流时序影响严格为零",这是 copybuf 的验收依据;它现为 driver 默认
  (engine off + reinject,§6),branch 仅在 engine on 时可选(见 §11.5.2)。
- 相对旧 perflit+tap 参照快 6.4% / 6.2% / 6.8% / 5.3%(副本不再挤占 Local 口
  与协议 buffer)。
- 副本投递保真:每字节仍是一份真实副本,计数与 perflit 基线一致。

**门禁**:copybuf 需要 `--trace-tap-real`(否则 fatal;no-tap 基线用
`--no-trace-tap-real`,不再有 packet 形状)；`--trace-tap-copybuf-depth >= 1`。
tap 形状只有 `copybuf|branch`(perflit/packet/`--trace-tap-bw` 已删除)。

### 11.5.2 可选(需 engine):`--trace-tap-copy-mode=branch` —— 拷贝作为组播分支

`--enable-multicast` 打开时可选用 branch 形状(driver 默认仍是
`copybuf`+reinject;branch 不再是默认):不克隆进
input 端口 FIFO,而是作为被 tap 包的**额外 LOCAL 分支**共享 fork buffer,
再以真正的多 flit 包从 **Local 输出端口**发出(自己的 out-VC / credit /
统一仲裁)。数据通路不需新代码(`deliverLocalTap` 在 copybuf 关闭时本来
就会把 Local `CopyInfo` 放进 `HookResult.copies`),branch 模式是显式门禁
+ 放弃策略。

**门禁**(config 期 fatal):需要 `--trace-tap-real` 与 `--enable-multicast`;
engine 与 `--trace-fanout-reinject` 互斥(engine on 会把 reinject 强制关掉),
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

| window | branch(engine on) | copybuf | 差 | reconcile | 每链路 flit |
|---|---|---|---|---|---|
| s1-layer-a | 2 131 000 | 2 156 000 | −1.2% | PASS | EXACT 13633 |
| s1-layer-b | 1 821 000 | 1 819 000 | +0.1% | PASS | EXACT 11920 |
| s4-layer-a | 6 502 000 | 6 439 000 | +1.0% | PASS | EXACT 47636 |
| s4-layer-b | 5 928 000 | 5 891 000 | +0.6% | PASS | EXACT 42904 |

(s4-layer-b branch 在引擎默认 128/32 下重测为 5 928 000;旧默认 64/8
下有 2 次准入拒绝,测得 5 927 000。其余三窗 0 次拒绝,bit 级不变。)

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

**注**:2025-11-30 起 driver 默认重新是 copybuf(engine off + reinject),
branch 只是 engine-on 的可选形状;§11.5.1 的 copybuf 表仍是 copybuf 口径的
参照。"引擎关闭"时代的 copy-leg 基线(2 313 000 等)已不可复现;现在的
engine-off 默认走 eject+tester reinject,本表两列都是 engine-on 数字。

### 11.7 更密窗口:`s8/s16/s32-layer-{a,b}`(2025-11-18)

**动机**:把 s4 的流量密度按整数倍放大,得到接近饱和的窗口,用于压测与瓶颈
归因(用户需求见 m00001)。窗口仍属于**默认 trace 家族** `noc-trace-4x6-xy`
(全局先横后纵),格式、语义、回放规则与 §2–§4 完全一致。

**生成器** `tools/trace_plan/scale_trace_window.py`:

```
python3 tools/trace_plan/scale_trace_window.py \
    --base traffic/trace/noc-trace-4x6-xy/s4-layer-a \
    --target-s 16 --out traffic/trace/noc-trace-4x6-xy/s16-layer-a
python3 tools/trace_plan/compile_trace_plan.py traffic/trace/noc-trace-4x6-xy/s16-layer-a
```

参数:`--base <目录>`(S 从目录名 `s(\d+)-layer-` 推断,或 `--base-s`)、
`--target-s`(须为基数的整数倍,k = target/base)、`--mcast-max-bytes`
(默认 **2048**,见下)、`--flit-bytes`(默认 128)。规则由 s1→s4 的逐算子
实测反推:

1. **复制型算子**(`A16`、`M07`、`M08`,以及 `M05` 的单播腿):消息条数
   ×k、每跳字节不变;副本的 `after` 与原件**完全相同**(同消息依赖指向
   自身副本,跨消息依赖指向 copy 0),`lclock` 不变。这与 s1→s4 的实测
   一致(A16 的 4 份副本共享同一份依赖列表 t001529;…;t001630)。
2. **其余算子**:消息条数不变,每跳字节 ×k。
3. **fan-out 分包**:放大后的多播载荷超过 `--mcast-max-bytes` 时拆成
   ⌈bytes/cap⌉ 条同 dst/同路径/同依赖/同 `joins` 的消息(末片可略小,
   例如 25344 B → 7 片 3621×4 + 3620×3)。单播/归约不参与分包(它们
   不进 fork buffer,§4 的 data 类 flit 化按 `DataLength` 整包算)。
4. 重排与重建:每 router 的 `seq` 按基窗口顺序(副本紧跟原件)重编为
   1..N;`records.csv` 按 `(lclock, router, seq)` 排序后重编 `rec` =
   `t%06d`;依赖在排序后回填;`messages.csv`、`links.csv`、
   `routers/*.csv`、`summary.json` 全部重建,再由
   `compile_trace_plan.py` 做 EXACT 对账(§7 的 A–F 门)。

**窗口表**(cap = 2048 B;"链路 flit"= `links.csv` 汇总,运行侧 EXACT):

| 窗口 | 记录 | 消息 | 单播/多播/归约/allreduce | 链路字节 | 链路 flit | tap 记录 | `lclock_max` | 相对 s4 |
|---|---|---|---|---|---|---|---|---|
| `s4-layer-a`(基数) | 10,196 | 1,652 | 604/624/420/4 | 5,709,752 | 47,636 | 2,385 | 392 | ×1 |
| `s8-layer-a` | 19,168 | 2,912 | 888/1,216/804/4 | 11,419,504 | 94,562 | 4,579 | 392 | ×2 |
| `s16-layer-a` | 36,582 | 5,358 | 1,456/2,326/1,572/4 | 22,839,008 | 188,485 | 8,701 | 392 | ×4 |
| `s32-layer-a` | 71,462 | 10,250 | 2,592/4,546/3,108/4 | 45,678,016 | 376,589 | 16,931 | 392 | ×8 |
| `s4-layer-b`(基数) | 9,417 | 1,464 | 468/578/414/4 | 5,155,384 | 42,904 | 2,144 | 339 | ×1 |
| `s8-layer-b` | 18,221 | 2,712 | 752/1,158/798/4 | 10,310,768 | 85,504 | 4,246 | 339 | ×2 |
| `s16-layer-b` | 35,355 | 5,138 | 1,320/2,248/1,566/4 | 20,621,536 | 170,775 | 8,215 | 339 | ×4 |
| `s32-layer-b` | 69,787 | 9,998 | 2,456/4,436/3,102/4 | 41,243,072 | 341,325 | 16,200 | 339 | ×8 |

链路字节严格 ×k(s8 ×2、s16 ×4、s32 ×8);`lclock_max` 与基窗口相同
(依赖图不变,只是每个节点多了副本)。plan 注入占用(rule b)超出 100%
是密度放大的预期结果:s8-a `r0c5=121.0%`、s16-a `r0c5=238.3%`、
s32-a `r0c5=473.0%`、s8-b `135.7%`、s16-b `268.4%`、s32-b `534.3%`
(窗口估计仍是 5880 / 5085 周期)。

**关键发现(旧默认 64/8 下):fork buffer 的可用包长远小于 32 flit**

- `multicast_max_packet_flits = 32` 只是**硬性准入**上限(超长包直接
  `BadPacketLength`,永不截断);可用上限由
  `multicast_buffer_capacity = 64` + `multicast_admission_policy =
  full_packet` 决定——整包原子预留,所以 23 flit 的包只能同时驻留 2 个
  (46/64),第 3 个留在链路上做 HOL 等待(不还 credit)。
- 密度 ≥s16 时驻留包的剩余 flit 到不齐 → 分支读不出
  (`MulticastUnit::branchReady`: `br.read_index >= pkt.arrived`)→
  `releasePacket` 不释放预留 → 准入**永久**失败,端口卡死。特征:事件流
  在几千周期处停止、`WINDOW_DONE` 缺失、`multicast_admission_failures`
  增长到数十万而 `admitted == completed`、`active_packets/branches`
  停在 2/4、`multicast_admission_stall_cycles = 0`。
- 实测矩阵(s16/s32 layer-a,20 万周期上限,`--enable-multicast`):

| 配置 | 结果 |
|---|---|
| s16 branch,vcs=2 / vcs=3 | 死锁 |
| s16 branch,`--multicast-tap-abandon-cycles=200` | 死锁(放弃只对尚未发出 flit 的 LOCAL 分支生效) |
| s16 branch,vcs=4 | 完成 21,899,000 |
| s16 **branch + cap 2048** | 完成 22,294,000 |
| s16 branch + cap 1024 | 完成 22,577,000 |
| s32 branch,vcs=2 / 4 / 6 / 8 | 死锁 |
| s32 branch + cap 2048 | 完成 45,228,000 |
| s32 branch + cap 1024(layer-b) | **仍死锁**(见下) |
| s16/s32 copybuf,vcs=2 | 完成 22,992,000 / 45,210,000 |

所以 dense 窗口的生成器默认把 fan-out 包限在 **2048 B = 16 flit**
(每个输入口可驻留 4 个),这是 **engine-on branch 形状** 在 s8 / s16 / s32-a
跑通的前提;当前 driver 默认(engine off + reinject + copybuf)不受这个
fork-buffer 预留限制。s4 基
窗口保持原样(25 flit,负载低,无须分包),因此**基窗口与 dense 窗口的
cap 不同**,这不是不一致,而是各自密度下的可用上限。

**s32-layer-b 在旧默认下的 branch 死锁(历史,已被 §11.8 修正)**:即使 cap 2048,该窗口在
`--trace-tap-copy-mode=branch` 下触发**真死锁检测**
(`NetworkInterface.cc:664: panic: panic condition vc_busy_counter[vnet]
> m_deadlock_threshold occurred: system.ruby.network.netifs10: Possible
network deadlock in vnet: 0 at time: 54213000`,vcs=2/3/4/6 全部复现,
cap 2048/1024 都复现,事件流在 ~5k 周期处即停止、`admission_failures =
0`)。当时的归因是 branch 的 tap 拷贝要占一个 Local out-VC、在 534% 注入占用
下等待环闭合(§11.8 证明不完整:真正 binder 是 fork buffer 的两个旋钮)。
`copybuf` 不占 out-VC,该窗口可用
`TAP=copybuf` 回放。结论:本窗口集下 branch 形状的可行边界在
**s32-layer-a(473%)可行 / s32-layer-b(534%)不可行**之间。

> **2025-11-20 修订**:上述"与 fork buffer 无关、Local out-VC 等待环"
> 的归因不完整。根因是 `multicast_max_branches=8`(全表驻留分支上限)
> 与 `multicast_buffer_capacity=64`(驻留周转不足)两个旋钮,与
> out-VC 争用无关(vcs=2..8 均死锁排除了 VC 因素)。提高两个默认值后
> branch 可完整回放 s32-layer-b 且快于 copybuf,见 §11.8;本节表格与
> 结论保留为旧默认值下的历史记录。

**运行与验收**

- 参考 runner:`tools/run_dense_trace.sh <window>` 显式传
  `--enable-multicast`,默认 `TAP=branch`(**engine-on 参考列**,不是 driver
  默认);`TAP=copybuf` 为对照;`SIM_CYCLES` 默认 200000000 = 20 万周期 ≈
  窗口估计的 34 倍。
- 八窗口全部:`reconcile_event_log.py` **A–F 全 PASS**;
  `check_link_flits.py` **每链路 EXACT**(总数见表);所有 branch 运行
  `multicast_tap_flits_dropped = 0`、`multicast_tap_branch_abandoned = 0`、
  `admitted == completed`。

**参考结果**(engine on,vcs_per_vnet=2、router_latency=2、repeat=1、
20 万周期上限;**旧引擎默认 branches=8/capacity=64 下测得**,历史记录——
现行引擎基线见 §11.8;不是当前 driver 默认):

| window | branch(engine on) | copybuf | 差 | reconcile | 每链路 flit |
|---|---|---|---|---|---|
| s4-layer-a | 6 502 000 | 6 439 000 | +1.0% | A–F PASS | EXACT 47,636 |
| s4-layer-b | 5 927 000 | 5 891 000 | +0.6% | A–F PASS | EXACT 42,904 |
| s8-layer-a | 11 688 000 | 11 590 000 | +0.8% | A–F PASS | EXACT 94,562 |
| s8-layer-b | 10 903 000 | 10 777 000 | +1.2% | A–F PASS | EXACT 85,504 |
| s16-layer-a | 22 294 000 | 22 990 000 | −3.0% | A–F PASS | EXACT 188,485 |
| s16-layer-b | 20 655 000 | 21 271 000 | −2.9% | A–F PASS | EXACT 170,775 |
| s32-layer-a | 45 228 000 | 43 063 000 | +5.0% | A–F PASS | EXACT 376,589 |
| s32-layer-b | **死锁**(vnet0) | 41 848 000 | — | A–F PASS(copybuf) | EXACT 341,325 |

两条形状的差在 s16/s32 上扩大到 −3%…+5%(s4 时只有 ±1%):高密度下
branch 拷贝要串行占用 Local 口,与注入争用,方向可以两边倒;copybuf
的拷贝是并行 FIFO、因果自由,所以两者不是严格的"快/慢"排序,而是
同一窗口的两种传输模型。

**注**:`multicast_admission_failures` 非零是**正常背压**(每拍重试
计数),只要 `admitted == completed` 且 `dropped = 0` 就没有丢包,
例如 s32-layer-a branch 为 2,448 次失败 / 14,617 包全部完成。

### 11.8 s32-layer-b branch 死锁根因与引擎默认值修复(2025-11-20)

**任务**:定位 §11.7 记录的 s32-layer-b branch 死锁(m00950)。结论:
§11.7 当时"branch tap 占 Local out-VC、等待环闭合"的归因**不完整**——
真正的 binder 是 fork buffer 的两个配置旋钮(下述实验排除了 VC/flow/
容量单独因素),修复是改两个默认值,无代码改动。

**判别方法**:用已存在的 `--garnet-deadlock-threshold` 提高检测阈值
(默认 50000 会在首个 watchdog 转储前就 panic,且 panic 时 gem5 写空
stats.txt)。探针判别式 = 最后事件 tick 是否越过冻结点(4 997 000)
且 ARRIVE 数是否 >2770;**死锁跑在阈值足够大时不会 panic、exit 0**,
不能以事件行数或退出码判别。

**排除与确认**(s32-layer-b、branch tap、vcs=2、cap 2048 窗口):

| 实验 | 结果 |
|---|---|
| `--multicast-buffer-capacity=128/256`(branches=8) | 与默认 64 在**同一 tick 4 997 000** 冻结,40 条 stuck 记录完全一致 |
| `--multicast-max-flows=16…128` | 全部同样冻结(`route->flow_id = src_ni`,InputUnit.cc:283,flow 槽不是 binder) |
| vcs = 2/3/4/6/8 | 全部死锁(VC 数无关) |
| `--multicast-max-branches=64` | **越过冻结点**(ARRIVE 2770→3263);12/16/24/64 结果相同 → 最小值在 (8,12] |
| branches≥12 但 capacity=64 | 仍在 5 355 000 冻结(第二 binder) |
| branches=64 + capacity=128/256 | 20M 探针窗跑满不冻结 |
| branches=32 + capacity=128 全窗 | **完成 40 975 000**,A–F 全 PASS(0 violations)、per-link EXACT、无损 |

**根因机理**:

- `ForkBufferTable::admit`(ForkBufferTable.hh:161)按
  `m_active_branches + branches > m_max_branches` 拒绝——
  `m_active_branches` 是**全表累计**(所有驻留包的分支之和),不是每包
  上限;原 `--multicast-max-branches` 的 help 文案("per packet")有误,
  已更正。默认 8。冻结点处 plan 侧分支需求:r1c2=18(6 包×3 腿)、
  r1c3=15、r1c4=12 → 上限 8 只允许 2 包驻留。
- full_packet 原子预留策略下,admit 失败的头 flit 留在 input VC
  **不还 credit**(InputUnit.cc:326),upstream 在链路中段停车并占住
  out-VC。驻留包的分支要向下游发,下游的 input VC 同样被它自己的被拒
  包占着 → "input VC → fork-table 预留 → out-VC → 下游 input VC" 的
  资源环。s32-b 的 A14 波在列方向双向同时施压(每路由 5-6 个并发
  3-4 分支包),环在列 SCC 内闭合,NI 侧 vnet-0 out-VC 永久忙 →
  `NetworkInterface.cc:664` 检测。**§3 的 XY/dateline flit 级信道序
  不覆盖这条资源环**——这是 fork buffer 引入的新依赖维度。
- copybuf 幸存的原因:tap 副本不进 fork buffer,每包只有 2 个网络分支
  (8 槽恰好容纳 4 包 × 2 分支),周转足够。

**修复(改默认值)**:`configs/network/Network.py` 的
`multicast_max_branches` 8→32、`multicast_buffer_capacity` 64→128。
依据:(a) 旧默认 8 违反引擎自身准则——cap 2048 窗口下 capacity=64
可驻 4 包 × 每包至多 4 分支(3 网络腿 + 1 tap)= 16 分支需求,branches
必然先于 capacity 成为 binder;(b) 实测最小组合 branches≥12 ∧
capacity≥128,新默认含余量;(c) s4/s8 无准入失败,新默认下 s4 数字与
旧基线一致(见下表),证明提上限只放开拒绝、不改变无拒绝路径的时序。

**重测基线**(engine on,2025-11-20,新默认 branches=32/capacity=128,
其余配置同 §11.7;branch 列在 `log/aigcic_noc/trace/dense_<win>`,copybuf
对照列在 `dense_<win>-copybuf`;旧默认数字保留在 §11.7 表与
`log/aigcic_noc/trace/dbg_s32b/old_br8cap64/`;不是当前 driver 默认):

| window | branch(engine on) | copybuf | 差 | reconcile | 每链路 flit |
|---|---|---|---|---|---|
| s4-layer-a | 6 502 000 | 6 439 000 | +1.0% | A–F PASS | EXACT 47,636 |
| s4-layer-b | 5 928 000 | 5 891 000 | +0.6% | A–F PASS | EXACT 42,904 |
| s8-layer-a | 11 709 000 | 11 590 000 | +1.0% | A–F PASS | EXACT 94,562 |
| s8-layer-b | 10 857 000 | 10 777 000 | +0.7% | A–F PASS | EXACT 85,504 |
| s16-layer-a | 22 997 000 | 22 990 000 | +0.03% | A–F PASS | EXACT 188,485 |
| s16-layer-b | 20 693 000 | 21 271 000 | −2.7% | A–F PASS | EXACT 170,775 |
| s32-layer-a | 43 881 000 | 43 063 000 | +1.9% | A–F PASS | EXACT 376,589 |
| s32-layer-b | **40 975 000** | 41 848 000 | −2.1% | A–F PASS | EXACT 341,325 |

16 个运行全部:reconcile A–F 全 PASS(ARRIVE 数 = 记录总数,无缺失)、
`check_link_flits.py` 每链路 EXACT、无损(`admitted == completed`、
`tap_flits_dropped = 0`、`tap_branch_abandoned = 0`;admission_failures:
s16-a 6、s32-a 12、s32-b 1 263,其余 0,均为正常背压重试)。

- **copybuf 列与旧默认表 bit 级一致**(copybuf 模式在所有密度下
  admission_failures = 0,提上限不改变其时序)——天然回归证明。
- s4-a branch 同样 bit 级一致(0 次失败);s8 ±0.4%(个别拒绝被放开)。
- s16-a branch 22 997 000 比旧默认 22 294 000 慢 3.1%:旧 branches=8
  的拒绝节流了注入(人为背压),快是假象;上限放开后是真实传输时序。
- s32-b branch 比 copybuf 快 2.1%——§11.7 的"branch 密度信封"结论废止,
  8 窗口在 engine-on branch 形状下全部可回放。

**给 engine spec 的 sizing 建议**:
`multicast_max_branches ≥ (CAP/L_MAX) × (max_fanout + 1)`(每驻留包
的分支 = 网络腿数 + tap)且 `CAP ≥ 并发驻留包数 × L_MAX`;dense 窗口的
并发驻留需求随 S 增长(s32-b 处 r1c2 已达 6 包 × 3 腿),更高密度
(s64+)需先按此式复核。

### 11.9 当前 driver 默认(2025-11-30,工作区未提交)

本文件里的数字都按各自运行时 config.ini 解释;下列才是当前工作区默认:

| 参数 | 当前工作区默认 | 说明 |
|---|---|---|
| `--vcs-per-vnet` | 2 | 不变 |
| `--router-latency` | 3 | 原参考表用 2 |
| `--ni-out-latency` | 2 | 原参考表用 1 |
| `--buffers-per-data-vc` | 8 | 原参考表用 4 |
| `--enable-multicast` | off | fan-out 默认走 reinject |
| `--trace-fanout-reinject` | on(auto) | engine off 时的 driver 默认;engine on 强制 off |
| `--trace-tap-copy-mode` | copybuf | `branch` 仅 engine on |
| `--trace-tap-copybuf-depth` | 32 | 原参考表用 16 |
| `multicast_buffer_capacity` | 128 | 引擎默认 |
| `multicast_max_branches` | 32 | 全表驻留上限 |
| `--enable-reduction` | off | |

- engine off = eject + 归属 tester reinject;engine on = router 内
  `MulticastUnit` fork engine。两者互斥;两者都关且 plan 含 fan-out 才在
  加载期 fatal。tap 在 engine off 下只能是 copybuf;branch 需 engine on。
- §11.5.2/§11.7/§11.8 的 branch/copybuf 两列都是 **engine-on、旧
  latency/buffer 配置**下测得的参考,不是当前 driver 默认列。
- **TODO**:当前默认(engine off + reinject + copybuf depth 32、
  router_latency=3/buffers=8/ni_out_latency=2)的四窗口与 dense 基线尚未
  重测;重测后应替换/并列本节,并把各表头的 "engine on" 标清楚。

---

## 12. 写响应 B(engine-off;`--trace-write-ack`,trace 模式默认开)

> 状态:**已实现并验证**(2025-12-01;默认开关状态见下)。本节是 F9
> "零响应"的修订:打开后被 dir pop 的 **unicast** trace 写载荷回一条 B;
> `--no-trace-write-ack` 关闭(与 F9 逐位一致)。**2025-12-01 起 trace
> 模式默认开**(engine-off 虫孔;`--enable-multicast` / `--enable-reduction`
> 组合自动关闭,显式要求 fatal —— 保持引擎路径与既有基线逐位不变)。
> **2025-12-01 晚(§12.4 修订):ack 域收窄为 unicast-only** ——
> multicast / reduce / allreduce 记录一律 fire-and-forget(不回 B,
> 计入 `trace_ack_suppressed`);此前“每个 pop 一条 B”的四窗口数据
> 移入 §12.7 历史列。
> **2025-12-04:ack 域做成开关** —— `--trace-ack-domain=unicast`(默认,
> 即上段收窄后的语义)/ `--trace-ack-domain=all`(**恢复 v1 “每个 pop
> 一条 B”**,multicast / reduce / allreduce 记录同样回 B,
> `trace_ack_suppressed` 恒 0)。两域四窗口 bit-identical 验证:all 与
> 12-01 收窄前的 v1 基线(dgack_*)events.txt 逐位一致(退出
> 2406000/2070000/6638000/6065000,acks 1629/1403/4144/3916),默认
> unicast 与现行基线(uack_noc_*)逐位一致 —— 开关关闭时是纯 no-op,
> 见 12.4。
> 目标:为 3ch 通道化方案(`docs/gem5-garnet3-3ch-sim-design.md`,E1/E4)提供
> WR_RSP 通道的**真实网内流量**,同时保持本规范的逐跳 / EXACT / 无死锁性质。
> 范围:**multicast engine off + reduction engine off**(driver 默认);
> engine-on 的 B 语义(ack 域 = 原始 master,而非 fork 节点)推迟到
> engine-on 对照实验规格化时再定,不猜。

### 12.1 语义规则(v1 = not-wait)

- **F18a 触发点 = 真实 dir pop + ack 域(默认 unicast-only;2025-12-04
  起可切换)**。**默认域(unicast)**下每个被 dir pop 的 **unicast** trace
  W(`RELAY_PUTX`)产生**恰一条** B;**multicast / reduce / allreduce
  记录的 pop 不回 B**(fire-and-forget,运行时计入
  `trace_ack_suppressed`;语义分类取自 records.csv `kind` 列,由 plan
  末列 `skind` 随计划下发)。**`--trace-ack-domain=all` 域**下恢复 v1
  语义:**每个**被 pop 的 trace W(不论分类)回一条 B,multicast /
  reduce / allreduce 的 pop 同样回 B(`trace_ack_suppressed` 恒 0)。
  pop 的来源不变:
  * 终点投递(含 tap 终点 —— 流物理终止于该 dst router,本来就 pop);
  * EJECT pop:X3 的等待者(merge 成员、after-hold、bend 兜底)+
    F8 sibling 腿、drain 腿各自的终端;
  * **REWRITE 中继不 pop、不产生 B** —— 该腿事务延续在延续流上,
    由最终 pop 点 ack。
  动机:与真实总线语义对齐(B 只属于单点写事务);collective
  (multicast/reduce/allreduce) 的响应在真实协议里走完成信号/聚集
  通道,不在本阶段建模。
- **F18b 身份**:B = 新 `CoherenceResponseType:RELAY_ACK`,control 类、
  恒 1 flit、无 payload、无 DRAM 往返、无 TBE。宿 = 该 W 的 `Requestor`
  (msg.sm 已有;REWRITE 不换消息对象,身份随流存活;relayLeg 注入的新消息
  Requestor = fork 节点 L1,即"腿的事务主设备")。addr 回带原 W 的 addr
  (块偏移含 rec 索引),供 master 侧对账。
- **F18c 通道**:vnet2(响应类;3ch 拓扑下 = WR_RSP 链路组)。逆向路径
  = XY(反向仍是 XY);响应单类 CDG 与正向同构无环(X2 对称性)。
- **F18d not-wait(默认)**:B 不 gate 任何记录 —— F15 语义、HoldGroup、
  tester FSM(WAIT→READY→FLIGHT→DONE)全部不变;`WINDOW_DONE` 仍只由
  `ARRIVAL_DONE` 驱动。B 的清空仅用于对账:最后一个 `WINDOW_DONE` 后等待
  ack outstanding = 0,记 `ACK_DRAIN_DONE` 再退出(repeat>1 时 ack 以 tid
  消歧,允许跨 `WINDOW_DONE`;`--sim-cycles` 要为 drain 预算余量)。
- **F18e 死锁**:W→B 是 request→response 的向上依赖(vnet0→vnet2),符合
  全局 vnet 序规则;dir **先 pop 后入队**响应(`responseFromDir` 满则请求
  留在 dir 队列 = 向上反压)—— 与 synthetic `WB_ACK` 同构,已被现行
  fabric 无死锁运行覆盖。B 自身无依赖。

### 12.2 对既有规则的修订(ack on 为 trace 模式默认;off 显式要求)

| 规则 | ack off(`--no-trace-write-ack`) | ack on(默认) |
|---|---|---|
| F9 零响应 | 原样 | 唯一豁免:pop 后 `RELAY_ACK`(§8 禁令的显式例外) |
| X3 等待期不持有信道 | 原样 | 不变:pop 完成即释放,响应在 dir 响应缓冲排队 |
| links.csv / per-link EXACT | 原样 | 正向 flits 仍 EXACT;B 的逆向 flits 走新增对账(12.4) |
| makespan / 基准数 | 原样 | **不比较**:B 占 vnet2,现行共享 fabric 下正向时序会变(3ch 下 WIDE 不受影响)——这正是 C1/C2 对比的测量对象(v1 全 pop 域实测影响:s1/s4 四窗 makespan +0.3~0.7%,flits +21~31%;unicast-only 后更低,见 12.7) |

### 12.3 已知偏差(engine-off 固有;写明供对比解读)

> 注:**2025-12-01 晚起 ack 域收窄为 unicast-only**(§12.1 F18a):
> 下表第 1–5 条描述的 multicast/reduce/allreduce B 语义**整体作废**
> —— 这些记录现在一律不回 B(v1 时代它们是实测对象,v2 起只是
> 历史记录)。unicast 记录的偏差 2(sibling 腿 B 回 fork 节点)同样
> 随 v2 消失:unicast 无 sibling 腿。unicast-only 域下仍存在的偏差:
> B 时刻 = pop 时刻(吸收即回,非写深完成);tap 中间节点对 unicast
> 不适用(unicast 流无 tap 分叉)。

1. **(v1 历史)中间 tap 无 B**:copybuf tap 副本从不 pop dir →
   multicast 中间投递无 B;每条 multicast wire 流只有其终点(及
   sibling 腿终端)回 B(v2:multicast 整体无 B)。
2. **(v1 历史)sibling 腿的 B 回 fork 节点**(reinject 语义)。
3. **(v1 历史)拆分事务多计**:after-hold / merge 成员的延续在上游
   pop 点回 B,下游延续流的 pop 再回 B(v2:这些记录无 B)。
4. B 时刻 = pop 时刻(吸收即回),不 gate 在 merge / reduction 完成
   上 —— reduce 的"真响应"由 continuation / 结果流承担。
5. **(v1 历史)下行 fwd 链在链尾回 B 给 root**(每窗口 2/2/4/4 条)。

### 12.4 实现落点与对账(已实现 2025-12-01)

- **loadPlan 解析修正(2025-12-01 晚,随 skind 引入)**:旧解析把
  `m00001` 形式的 msg 字段直接读进 `int`,流静默失败,`msg/op/stage/
  rid` 自始为空(无消费方,无行为影响);现在读临时字符串再取数字
  部分,五个字段真实解析。旧行为无影响,新旧行为对等(除 skind 外)。
- **plan 格式(2025-12-01 晚起)**:plan.txt 每条记录末列追加 `skind`
  (窗口语义分类,来自 records.csv `kind` 列:unicast / multicast /
  reduce / allreduce;由 `compile_trace_plan.py` 生成,`TraceReplay::
  loadPlan` 强校验,缺失/未知值 fatal —— 旧 plan 必须重新编译)。该列
  只服务 ack 资格判定,不参与路由/对账。
- **ack 资格(`TraceReplay::ackEligible(tid)`,经
  `AbstractController::traceAckEligible` PROTOTYPE 暴露给两个 dir .sm)**:
  `tid % n_recs` → 记录 → `skind == "unicast"` 才回 B;否则计数
  `trace_ack_suppressed`(stats:`trace_replay.trace_ack_suppressed`)
  并跳过。`ra_sendRelayAck` 在 enqueue 前 if-gate。两协议
  (AIGCIC_NOC / AIGCIC_3CH)同规则。
- `.sm`:`AIGCIC_NOC-msg.sm` 增 `RELAY_ACK` 类型;`ResponseMsg` 增
  `RelayTid` 字段(刻意不叫 `TraceId` —— 该名字会生成 `getTraceId()`
  覆盖,NI 会让 response 携带 `route.trace_id` 而误触 router 钩子);
  `AIGCIC_NOC-dir.sm` 机器参数 `trace_write_ack` 门控,`RelayPut` 规则
  (I/IM/MI 三态)pop 前 `ra_sendRelayAck`:peek → `enqueue
  RELAY_ACK(in_msg.Requestor, addr echo, RelayTid := in_msg.TraceId)`
  (延迟 1,模式镜像 synthetic `WB_ACK` 路径)+ `traceAckIssue(tid)`
  —— 二者整体包在 `if (traceAckEligible(in_msg.TraceId))` 内
  (unicast-only 门,AIGCIC_3CH-dir.sm 同);
  `AIGCIC_NOC-cache.sm` 增 `Relay_Ack` 事件 + `I` 态规则:`rr_`
  `relayAckArrive`(peek → `traceAckArrive(in_msg.RelayTid)`)+ pop。
  **ack 在 L1 pop 处终止** —— 不到 sequencer/tester(写完成在注入时
  已由 `completeRelayWriteback` 本地结算,二次回调会破坏 outstanding
  表),故 tester 零改动。消息对象在网内从不改写,dir pop 时读到的
  `TraceId` 就是注入流的 ISSUE tid(对账 join key);`Requestor` 同理是
  注入 L1(master)。
- 事件上报链:`AbstractController::traceAckIssue/traceAckArrive(int tid)`
  (两个新增虚无关方法,`dynamic_cast<GarnetNetwork*>` → `traceReplay()`
  → `scheduler()`,非 trace 运行为 no-op;`.sm` 侧以 PROTOTYPE 声明,
  模式同 `profileMsgDelay`)→ `TraceScheduler::ackIssued/ackArrive`。
- driver / 参数:`--trace-write-ack` / `--no-trace-write-ack`
  (default=None 哨兵;**trace 模式解析为默认开**,仅 engine 自动关
  +警告,显式要求 fatal,非 trace 模式强制 False)→ `trace_write_ack`
  (AIGCIC_NOC.py 布线到 dir 控制器;SLICC bool 字面量默认会生成
  `Param.Bool((false))` 的非法 Python,故参数无默认、Python 恒显式置
  位);fatal 门:非 `--synthetic=trace` / 与 `--enable-multicast` /
  `--enable-reduction` 互斥(v1 仅 engine-off;**datagram 组合已于
  2025-12-01 四窗口全绿验证后解除互斥**,见 12.7);**ack off 已验证
  bit-identical 于现状**(见 12.7)。
- 事件:`ACK_ISSUE`(dir pop:tid、router)、`ACK_ARRIVE`(master L1
  pop:tid、router)。reconcile_event_log.py 增 **G 检查**(无 ACK 事件
  时自动跳过,旧日志兼容):**域自适应(2025-12-04)** —— 被回 ack 的
  流中出现任一非 unicast 记录即判 `all` 域,否则 `unicast` 域(打印
  `write-ack domain: ...`;两域 G1 判据都由此得出,误标域会被 G1 抓
  住:漏回/多回都算)。G1 = 每**合格** ISSUE(含腿)恰一条
  `ACK_ISSUE`:unicast 域合格 = unicast 记录,且**非 unicast 记录出现
  ACK_ISSUE 即违规**(分类取自 records.csv `kind` 列);all 域合格 =
  一切记录(v1 规则)。G2 每 `ACK_ISSUE` 恰一条 `ACK_ARRIVE`;G3 因果
  `ISSUE.tick ≤ ACK_ISSUE.tick ≤ ACK_ARRIVE.tick` 且 `ACK_ISSUE` 晚于该
  流最后 `ARRIVE`(pop 在交付之后);G4 `ACK_ARRIVE.router == ISSUE.router`
  (ack 回到注入 master);G5 ≤1 次 `ACK_DRAIN_WAIT`、其后必
  `ACK_DRAIN_DONE`。
- 退出语义(not-wait + drain):最后一次 `WINDOW_DONE` 时若仍有
  outstanding ack,记 `ACK_DRAIN_WAIT outstanding=N` 并**不退出**;
  ackArrive 归零时记 `ACK_DRAIN_DONE` 并以 `"trace replay complete
  (ack drain)"` 退出(`--sim-cycles` 须为 drain 预算余量)。`repeat>1`
  时中间窗口不等 ack(计数器跨窗口持续,tid 全局唯一消歧),仅最后
  一次窗口完成触发 drain —— `--trace-repeat=2` 已验证(2 窗、drain 仅
  一次、2×1635 ack 全部 G PASS)。
- per-link:check_link_flits.py 增可选第 4 参 `events.txt`:由
  (ACK_ISSUE.router=pop, ISSUE.router=master) 对的确定性 XY 逆路径
  (E/W 权重 1 < N/S 权重 2,逐跳最小权唯一候选 → 行对齐后列对齐,与
  garnet 路由表实现一致)累加 1 flit,与 stats 的 `network_link.flits`
  (全 vnet 合计)对账:runtime = 正向期望 + ack 期望,逐链路 EXACT
  (links.csv 只含正向,逆向期望为派生量)。
- 统计:`trace_scheduler.trace_ack_issued` / `trace_ack_arrived` /
  `trace_ack_latency_cycles`(issue→arrive 直方图);vnet2 流量由
  `packets_injected` 向量的 vnet-2 桶自动覆盖。
- **域开关验证(2025-12-04,`log/aigcic_noc/trace/ackdom/`)**:四窗口 ×
  {默认 unicast, `--trace-ack-domain=all`},burst-group 纪律(与冻结
  基线同 vintage)+ datagram + vcs=1:
  * all 域 events.txt 与 v1 基线(`dgack_*`,收窄前)逐字节相同
    (cmp 通过):退出 2406000/2070000/6638000/6065000,acks
    1629/1403/4144/3916,suppressed=0 —— **v1 语义完整恢复**;
  * 默认 unicast 域 events.txt 与现行基线(`uack_noc_*`)逐字节相同
    (退出 2401000/2063000/6481000/5949000,acks 391/255/604/468)
    —— 开关关闭是纯 no-op;
  * 八个运行 reconcile A–F + G1–G5 13/13 PASS(域自适应正确:打印
    `write-ack domain: all` / `unicast`)、per-link flits EXACT(含
    ack 逆向跳);after-only 纪律 + all 域(s1-a)同绿:退出
    1855000、acks 1646 —— 组合无回归。

### 12.5 Phase 1b:tap-B(关闭 12.3-①)

`drainTapCopy` 读出的副本在 ack 模式下不再删除,改为**协议级真实投递**:
经本地 NI 中转入本地 dir 请求缓冲(pop → 按统一规则回 B)。不占网内
链路 / VC / 信用 —— tap 的"因果零成本"性质在 ack 模式下换成
"1 次 dir pop + 响应入队";事件驱动(router 事件上下文内调度,非热路径
同步调用,遵守 §8)。可选敏感性列:wire-real(副本走 Local 口真实链路、
占 Local out-VC,逼近 engine-on branch tap 的保真度)。

### 12.6 Phase 2(只定口径,未批准实现)

- **ack-gated**(`--trace-ack-gated`):send group 的准出额外等本组腿的
  `ACK_ARRIVE` —— F15 的显式例外,必须独立 flag;gate 粒度 = per-leg。
- **ack-aggregate**(`--trace-ack-aggregate`):master 侧对同宿 B 域做
  AND 记账,gate 粒度 = 1 条聚合 B(engine-off 无 wire 级合并;wire 级
  ack-combining 需要 router 状态,与 §11.1-④ 同类,**未批准**)。
- reads 模式(AR / R)不在本节,另立规格(3ch 文档 §5.2 模式 3)。

### 12.7 验证记录(2025-12-01,v1 已实现并验证)

**Ack off = bit-identical(实证)**:以同一工作树减去本 feature 重建参
考二进制(HEAD + 当时未提交的 datagram 改动,无 ack 代码),同配置跑
s1-layer-a:`events.txt` 逐字节相同(cmp 通过),全部网络统计行相同,
退出 tick 同为 2498000。`--no-trace-write-ack` 与该参考**逐位一致**
(实证:cmp events.txt 通过,退出 tick 2498000)。

**默认与优先级(2025-12-01,两次默认翻转 + 组合验证后的最终语义)**:
同日两个默认翻转原本互斥(write-ack 默认开时 datagram 组合未验证,
datagram 默认开时 ack 哨兵自动关闭),当日晚些时候**四窗口 dg+ack 矩阵
全绿后解除了互斥**,两个默认直接叠加:**默认 trace 运行 = datagram +
vcs=1 + write-ack**(s1-a 退出 2406000,与显式 `--flit-datagram
--vcs-per-vnet=1 --trace-write-ack` 逐位一致;见下表)。优先级链:
`--no-trace-write-ack` = dg+零响应(与 dg 基线逐位一致,s1-a 2364000);
`--no-flit-datagram` = wormhole+vcs2+write-ack(与 ack-on 虫洞参考逐位
一致,s1-a 2549000);`--no-flit-datagram --no-trace-write-ack` = 零响应
虫洞基线(2498000,与旧基线逐位一致);`--enable-multicast` /
`--enable-reduction` 使 datagram 与 write-ack 都自动关闭(引擎基线不变),
显式 ack + 引擎仍 fatal;非 trace 模式 ack 静默 False、datagram 默认开。

**Ack on(wormhole;`--no-flit-datagram` 后的默认。vcs=2 / router=3 /
  ni_out=2 / buf=8 / engine off / reinject / copybuf,repeat=1)**:四窗口全部
reconcile A–F + G1–G5 PASS、per-link EXACT(正向 flits 与无-ack 基线
完全一致,ack 逆向逐链路精确叠加)、退出信息均为
`trace replay complete (ack drain)`:

| 窗口 | ack 数 | ack 跳数 | 正向 flits | 总 flits(runtime=want) | drain 后退出 tick |
|---|---|---|---|---|---|
| s1-layer-a | 1635 | 4261 | 13633 | 17894 | 2549000 |
| s1-layer-b | 1409 | 3482 | 11920 | 15402 | 2135000 |
| s4-layer-a | 4143 | 10196 | 47636 | 57832 | 6994000 |
| s4-layer-b | 3915 | 9417 | 42904 | 52321 | 6426000 |

交叉验证(以 s1-a 为例):`packets_injected` vnet-2 桶 = 1635 =
`trace_ack_issued` = `trace_ack_arrived` = G1 计数;ack 延迟(issue→
arrive)s1 窗均值 20.5 cyc、max 66 cyc,s4 窗均值 ~24 cyc、max 205 cyc
(拥塞尾部)。`--trace-repeat=2`(s1-a):2 次 WINDOW_DONE,drain 仅在
最后一次后触发(outstanding=9 → 3270 ack 全部返回,G PASS)。

**性能影响(ack on vs off,同配置同机)**:

| 窗口 | flits 总量 | makespan(完成) | 退出(drain 后) | vnet0 flit 网络延迟 | flit 排队延迟 |
|---|---|---|---|---|---|
| s1-layer-a | 13633→17894 (+31%) | 2498k→2515k (+0.7%) | 2498k→2549k (+2.0%) | 22424→22599 (+0.8%) | 2585→2457 (−5%) |
| s1-layer-b | 11920→15402 (+29%) | 2086k→2101k (+0.7%) | 2086k→2135k (+2.3%) | 22351→22508 (+0.7%) | 2399→2349 (−2%) |
| s4-layer-a | 47636→57832 (+21%) | 6910k→6960k (+0.7%) | 6910k→6994k (+1.2%) | 41824→42120 (+0.7%) | 3221→3794 (+18%) |
| s4-layer-b | 42904→52321 (+22%) | 6376k→6392k (+0.3%) | 6376k→6426k (+0.8%) | 41832→42065 (+0.6%) | 2740→3457 (+26%) |

解读:ack 是 1-flit 控制类消息、独占 vnet2 的 VC(与 vnet0 无 VC 级
HOL 干扰),只共享物理链路带宽与 SA 时隙;四个窗口链路利用率均有
余量,所以 +21~31% 的 flit 量只换来 <1% 的 makespan 与 ~0.7% 的正向
flit 延迟。可见的竞争代价在 flit 排队延迟(s4 窗 +18~26%)与 drain 尾
(退出比窗口完成晚 ~0.5–0.8%)。ack 自身以近零负载速度移动(均值
~16.5k ticks ≈ 跳数×pipeline + NI)。注:flit 延迟中位数下降
(19k→18k、22k→20k)是短 ack 混入统计的假象,非真实改善;另 s4-a
在 ack-on 下有 2 条记录从 REWRITE 翻转为 EJECT+腿重注入(hook 时
延续的外部 after 尚未清零,spec 5.1 的时序依赖分支),逐链路 flits
仍 EXACT(差异只在本地口穿越),注入消息数 +2。负向门
实测:`--enable-multicast` / 非 trace 模式 / 显式 `--flit-datagram` + 显式
ack 三种组合均 fatal(datagram × ack 组合已验证解除互斥,见下)。正向
makespan 在 ack on 时会变(共享 fabric 上 vnet2 与 vnet0 竞争链路带宽,
s1-a 窗口完成 2498000 → 2515000)—— 预期内(12.2),3ch 拓扑下 WIDE
通道不受影响,正是 C1/C2 要测的量。

**Ack on × datagram(2025-12-01 组合验证,当日解除互斥;现为无 flag
默认。vcs=1(engine-off datagram 唯一合法值)/ 其余同上,repeat=1)**。
本表为 **v1 全 pop 域**(当时尚未收窄 unicast-only)——2025-12-04 起
可经 `--trace-ack-domain=all` 逐位复现(ack 数/退出/事件流与下表
完全一致,§12.4 域开关验证):
四窗口 reconcile 13/13(A–F + G1–G5)全 PASS、per-link EXACT:

| 窗口 | ack 数(dg) | ack 数(wh) | 总 flits | 退出(drain 后) | vs dg-only |
|---|---|---|---|---|---|
| s1-layer-a | 1629 | 1635 | 17894 | 2406000 | +1.8% |
| s1-layer-b | 1403 | 1409 | 15402 | 2070000 | +2.1% |
| s4-layer-a | 4144 | 4143 | 57832 | 6638000 | +3.0% |
| s4-layer-b | 3916 | 3915 | 52321 | 6065000 | +2.6% |

与虫洞参考的差异仅 ack 数 ±6/±1:根因是 HOOK 的 REWRITE/EJECT 分裂本
身就随时序摆动(实测 s1-a:wh REWRITE/EJECT=2507/351,dg=2513/345;
s4-a:wh 5802/1420,dg 5801/1421),而 ack 数 = 常量 final-destination pop
数 + EJECT 数(s1-a: 1284+351 / 1284+345),与 s4-a 虫洞 ack-on 下
2 条 REWRITE→EJECT 翻转是同一现象类。总 flits 与虫洞 ack-on 完全相同
(17894/15402/57832/52321):被翻记录的 ack 都是 0 跳(pop 路由器 =
master 路由器,单跳 owner 记录),跳数守恒。代价:datagram 下 ack 使 makespan
+1.8~3.0%(虫洞下仅 +0.3~0.7%),ack 延迟均值 19.5 cyc(s1-a);
机制未归因(仅记录)。运行目录 `log/aigcic_noc/trace/dgack_*`、
`dgonly_*`。默认验证(解除互斥后):无 flag 运行 = dg+ack(与
`dgack_s1-layer-a` 逐位一致,2406000);`--no-trace-write-ack` =
dg-only(2364000,逐位);`--no-flit-datagram` = 虫洞+ack(2549000,
逐位);引擎自动关两者、显式 ack+引擎 fatal(exit 1)。

### 12.8 与 3ch 文档的对应

E1(not-wait)= 本节 v1 + 1b;E4(vnet0 HOL:W+R 混流)依赖 reads 模式
(12.6);C1/C1s/C2/C3/C4 配置矩阵照 `docs/gem5-garnet3-3ch-sim-design.md`
§6。engine-off 下 B 的语义模型 = **"腿主设备的写完成信号"**,不是总线级
事务响应 —— 与 12.3 偏差清单一起构成 C1 与真实 tssv-noc B 流量的
解读边界。

### 12.8 unicast-only 修订验证(2025-12-01 晚,v2 = 当前语义)

实现:`skind` 随 plan 下发 → `TraceReplay::ackEligible`(经
`AbstractController::traceAckEligible` PROTOTYPE)→ 两个 dir .sm 的
`ra_sendRelayAck` if-gate;非 unicast pop 计入 `trace_ack_suppressed`。
AIGCIC_NOC(共享 fabric,`uack_noc_*`)与 Mesh_XY_3ch(`uack_3ch_*`)
各四窗口 + AIGCIC_3CH 协议孪生(`uack_3chp_s1-layer-a`,events 与
`uack_3ch_s1-layer-a` **逐位一致**)全部:reconcile A–F + G1–G5
13/13 PASS、per-link EXACT(含 ack 逆向)、`trace_ack_issued ==
trace_ack_arrived == ACK_ISSUE 事件数`。

ack 语义几何:一条 unicast **消息**只有终端记录 pop(中间跳 REWRITE
不 pop),故 v2 ack 数 = unicast 消息数,v1 ack 数 = 全部 pop 数:

| 窗口 | v1 acks(全 pop) | v2 acks(unicast) | v2 suppressed | 总 pop 校验 |
|---|---|---|---|---|
| s1-layer-a | 1629 | 391(−76%) | 1238 | 391+1238=1629 ✓ |
| s1-layer-b | 1403 | 255(−82%) | 1148 | 1403 ✓ |
| s4-layer-a | 4144 | 604(−85%) | 3536 | 4140(±4 = REWRITE/EJECT 时序翻转) |
| s4-b | 3916 | 468(−88%) | 3446 | 3914(同上,3ch 侧 3448) |

性能(datagram + vcs1,WINDOW_DONE = 窗口完成;exit = drain 后退出;
两种 fabric 的 v2 窗口完成与零响应基线(dg-only,共享 fabric
2364000/2028000/6447000/5912000)对照):

| 窗口 | v2 done(共享) | v2 done(3ch) | 零响应基线 | v2 exit(共享/3ch) | v1 exit(共享) | ack 延迟均值 |
|---|---|---|---|---|---|---|
| s1-layer-a | 2367000 | 2364000 | 2364000 | 2401000 / 2398000 | 2406000 | 19.8 cyc |
| s1-layer-b | 2029000 | 2028000 | 2028000 | 2063000 / 2062000 | 2070000 | 19.2 cyc |
| s4-layer-a | 6447000 | 6447000 | 6447000 | 6481000 / 6481000 | 6638000 | 19.7 cyc |
| s4-layer-b | 5915000 | 5912000 | 5912000 | 5949000 / 5946000 | 6065000 | 19.3 cyc |

结论:
1. **3ch fabric 上 ack 干扰 = 0**:v2 窗口完成 tick 与零响应基线**逐
   tick 相等**(2364000/2028000/6447000/5912000)—— unicast ack 全部
   走 WR_RSP(vnet2)并行链路组,与正向 WIDE/RD_REQ 无共享物理链
   路,信道隔离完整实现(设计目标 AC-3 的实测量)。
2. 共享 fabric 上残余干扰极小:窗口完成 +300~0 ticks(≤0.013%),
   v1(全 pop)时为 +0.3~0.7% 的量级 —— unicast-only 把共享 fabric 的
   ack 代价压到噪声级。
3. drain 尾恒为 34000 ticks(四窗口、两种 fabric 全部相等):最后一
   条 unicast ack 的往返 + 退出事件对齐,与负载无关。
4. C1-vs-C2(3ch vs 共享)makespan 差在 v2 下缩小到 −0.13%~0%
   (v1 全 pop 域下为 −0.33%~−2.4%):ack 越少,共享 fabric 的 vnet2
   干扰越小,3ch 的隔离收益相应变小 —— 对比实验必须同时报告 ack 域
   口径(v1/v2)与 fabric。
