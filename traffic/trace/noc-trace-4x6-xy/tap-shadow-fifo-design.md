# 方案 3：tap 副本影子队列（shadow FIFO）— 实现细节草案

> **状态：设计草案，未实现、未批准（本文件）。**
> **但它的目标已由另一条更轻的路子达成**：`--trace-tap-copy-mode=copybuf`
> （`trace-replay-spec.md` §11.5.1）用「每 input port 一个副本 FIFO +
> 每拍每 buffer 读 1 条到 monitor」做到了副本零资源占用、与 no-tap 逐位
> 一致，且副本**不进入** SA / out-VC / credit / 协议 buffer，因此不需要
> 本文件讨论的 per-VC 影子队列与 CDG 扩展;2025-11-30 起它重新是 driver
默认(engine off + reinject;见 `trace-replay-spec.md` §11.9)。
> 本方案给 router 内部增加按 (input port, vnet, vc) 划分的副本缓冲，
> 属于 `trace-replay-spec.md` §11 明确列为「未批准」的类别
> （router-internal combine/temp buffer）。实现前必须得到明确批准。

窗口/基线:`traffic/trace/noc-trace-4x6-xy/{s1,s4}-layer-{a,b}`;本草案
记录的历史配置是 `vcs_per_vnet=2`、`router_latency=2`、
`--trace-mcast-replication=serial`、`--trace-tap-real`(该机制已删除)。

---

## 1. 目标

让 **tap 副本的推进不再依赖同包主腿的推进**，从而切断
「副本腿必须排在主腿前」这条依赖边，使 Local 出 VC 不再被一个
在途包长期占用，最终让 `vcs_per_vnet=1` + `tap-real` + `serial`
也不再出现环形等待。

不可动的约束（见 AGENTS.md / spec）：

* `links.csv` 逐链路 flit 计数必须保持 EXACT（Local 口不进口径，天然满足）；
* `reconcile_event_log.py` A–F 全 PASS；
* tap 字节闭环：`trace_tap_local_delivered_bytes` 必须等于旧口径
  （每字节一份真实副本）；
* 4 vnets、XY 前提（F17）、deadlock 顺序规则（vnet0/1 → vnet2/3）不变；
* 跨维 fan-out 的腿集合/顺序语义不变（旧 `--trace-mcast-replication`
  机制已删除,本草案只保留语义约束,不是可运行选项）。

---

## 2. 根因与本方案切掉的那条边

今天（`copies` 全部塞进输入 VC 的腿表，`InputUnit::TraceVc::copies`）：

```
输入 VC 的腿序列 = copy(0) primary(0) copy(1) primary(1) … copy(F-1) primary(F-1)
                   ↑ 每条腿占一个 SA 拍；副本在前
```

由此产生三个互相叠加的依赖（`E` = 等待边）：

| 边 | 内容 | 后果 |
|---|---|---|
| E1 | Local 出 VC 只有包 **TAIL 副本**发完才释放 | 一个包独占 Local 口整个包时长 |
| E2 | `copy(F-1)` 排在 `primary(F-2)`/`primary(F-1)` 之后 | 主腿一停，副本流尾永远发不出 |
| E3 | 输入 VC 的**上游 credit** 要等所有腿（含副本）发完才归还 | 副本卡住 → 上游 link credit 不还 → 对向流也停 |

方案 3 的做法：**副本不再作为输入 VC 的一条“腿”，而是该 flit 在
到达 router 的当拍被克隆进一个独立队列**，队列由 Local 口独立排空。
于是：

```
输入 VC 的腿序列 = primary(0) primary(1) …     ← 只剩单腿，纯 XY DAG
副本队列         = [clone(0), clone(1), …]      ← 独立生产者/消费者
```

* E2 消失（副本不再是 leg，无法被主腿挡住）；
* E3 消失（输入 VC 归还上游 credit 只看主腿是否发出）；
* E1 变成「Local 出 VC 由副本包自己持有」，而副本包**永远在前进**
  （消费者是 dir NI，实测 dir 对 `RELAY_PUTX` 同步 pop，且 NI 每 flit 回 credit），
  所以它是有界占用，不再是“停在环上”。

---

## 3. 结构总览

```
                 ┌───────────────────────── Router ────────────────────────┐
   from link ───►│ InputUnit(port,vc) ──insertFlit──► virtualChannels[vc]  │
                 │        │                                                 │
                 │        │ 若该 flit 属于被 tap 的流：                    │
                 │        └──── clone flit ──────────► TapQueue(port,vc)   │──┐
                 │                                       (S flits, FIFO)    │  │
                 │                                                          │  │
                 │ SwitchAllocator:                                         │  │
                 │   - 主腿：vc → SA-I → SA-II → 网络输出 VC                │  │
                 │                                                          │  │
                 │ TapDrainer (Consumer, 每拍):                             │  │
                 │   取 TapQueue 头 → 分配 Local 出 VC → 送 Local 链路 ◄────┘  │
                 └──────────────────────────────────────────────────────────┘
                                                    │
                                                    ▼
                                     dir NI（收到 tail 立即回 FreeVC credit）
```

关键：`TapQueue → Local 出 VC → dir NI` 这条链上的**每一个资源都保证前进**
（TapQueue 只要有元素就能在 ≤1 拍内拿到 Local 口；dir NI 从不阻塞）。

---

## 4. 数据结构

```cpp
// InputUnit.hh
struct TraceVc
{
    // ... 既有 rec/cls/dest/flits ...
    std::vector<Copy> copies;   // 只保留【网内】扇出副本（复制/分支），
                                // 不再包含 tap 的 Local 腿
    // 新增：本 VC 的 tap 影子队列
    std::deque<flit *> tapQ;    // S flits; 仅在 trace_tap_real 时非空
    int tapDeferredCredits = 0; // 因 tapQ 满而暂扣的上游 credit
};
```

`TapQueue` 也可以做成 router 级（每个 Local 出端口一个）共享 FIFO；
共享版更省面积，但需要动态 credit 记账（见 §12 备选 M3）。
**基准设计用 per-(port,vc) 私有队列**：不引入跨流耦合，推理最简单。

---

## 5. 生产路径（入队）

**位置**：`InputUnit::wakeup()`
（HEAD 分支 `src/mem/ruby/network/garnet/InputUnit.cc:124-158` 之后；
body/tail 分支 `:203-220`）

今天的做法是在 HEAD 到达时把 `hr.copies`（含 Local tap）挂到
`tvc.copies`；**新做法**：

```cpp
// TraceReplay::hook() 只返回【网内】扇出；tap 改由 flag 表达
//   hr.tapHere = (e.tap && m_tap_real && action==HOOK_REWRITE);
// InputUnit::wakeup()，每个 flit（HEAD/BODY/TAIL）都做：
if (trace && tid >= 0 && hr_or_tvc.tapHere) {
    flit *cp = t_flit->clone(/* 独立 MsgPtr */);
    cp->set_type(t_flit->get_type());          // 保持 HEAD/BODY/TAIL
    cp->set_route(localRoute(/*net_dest = m_local_dest[router]*/));
    tapQ.push_back(cp);                        // 生产
    m_tapLocalEnqueued++;                      // 新统计
}
```

要点：

* **按 flit 克隆，按到达时刻入队** —— 这是与「grant 时入队」的关键区别：
  入队不由主腿触发，所以主腿停不会阻塞副本生产。
* tap 的目标恒为本 router 的 dir NI：`m_local_dest[router_id]`
  （沿用现有 `TraceReplay::hook()` 里 `ti.net_dest = m_local_dest[...]`）。
* 队列满时的处理见 §6；不允许丢包（丢包会破坏字节闭环）。

---

## 6. 消费路径（出队）与流控

### 6.1 出队

**位置**：新增 `Router::tick()`/Consumer 回调 `TapDrainer::wakeup()`。

```cpp
void TapDrainer::wakeup() {
    if (tapQ.empty()) return;
    int local_outport = m_local_port;          // Router::traceOutportForNext(self)
    OutputUnit *ou = m_router->getOutputUnit(local_outport);
    int vnet = get_vnet(tapQ.front()->get_vc());
    int outvc = ou->select_free_vc(vnet, /*cls=*/kTAP_CLASS);
    if (outvc < 0) return;                      // Local 出 VC 忙：下一拍再试（有界）
    flit *f = tapQ.front(); tapQ.pop_front();
    f->set_vc(outvc);
    f->set_outport(local_outport);
    ou->decrement_credit(outvc);
    m_router->grant_switch(local_outport, f);   // 直接进 CrossbarSwitch → ExtLink
}
```

两种可选接法：

| 接法 | 说明 | 优劣 |
|---|---|---|
| **T1 SA 集成**（推荐） | 把 TapDrainer 注册为 SA-I 的一个额外 requester（`SwitchAllocator::arbitrate_inports` 之外的新分支），与网络腿共用 SA/VC 分配 | 带宽记账统一；需要新 requester 类型 |
| **T2 SA 旁路** | 直接压 `grant_switch`（如上），不经 SA | 代码少；但要自己保证 Local 链路 ≤1 flit/cycle（检查 `localLinkReady`），且与 eject 流争同一个 Local 口 |

### 6.2 流控（关键：把背压放到“到达前门控”）

今天副本是 leg，所以背压表现为「主腿停」；新设计必须把背压改为
**上游 credit 门控**，否则 tapQ 会无限增长：

```cpp
// 规则：只有当 (输入VC有空槽) && (tapQ 有空位) 时才向上游回 credit
void InputUnit::maybeReturnCredit(int vc) {
    bool vcFree  = virtualChannels[vc].isReady(...);
    bool tapFree = m_trace_vc[vc].tapQ.size() < kTapDepth;
    if (vcFree && tapFree)  { increment_credit(vc, …); }
    else if (vcFree)        { m_trace_vc[vc].tapDeferredCredits++; }  // 暂扣
}
// tapQ 出队后（TapDrainer 每弹一个）：
if (m_trace_vc[vc].tapDeferredCredits > 0 &&
    m_trace_vc[vc].tapQ.size() < kTapDepth) {
    m_trace_vc[vc].tapDeferredCredits--;
    increment_credit(vc, …);                    // 补还
}
```

于是「tapQ 满」等价于「该输入 VC 的输出端口拥塞」——只是一条普通的
credit 背压，落在 **XY 单向 DAG** 上，不构成新的环。

> **实施分两步**，降低风险：
> **P1（先做）**：不加 defer 逻辑，只把 `S` 设为 `buffers_per_data_vc`
> 并增加统计 `trace_tap_queue_max` / `trace_tap_queue_full_cycles`；
> 四窗口跑完后若 `full_cycles == 0`，说明现实负载下队列永不满，
> P2 的 credit 门控可长期不做（但要写进 spec 作为负载上升时的风险）。
> **P2（按需）**：实现 §6.2 的 deferred-credit。

---

## 7. 死锁自由度论证

把资源图的三类节点与边列全：

| 边 | 存在？ | 说明 |
|---|---|---|
| 网络输出通道 → 网络输出通道 | ✅ 但**无环** | 单腿（只剩 primary），XY 单向 ⇒ 每方向通道图是 DAG（spec X2） |
| 网络输出通道 → tapQ | ✅ | 到达时克隆（不阻塞主腿）：`tapQ` 满只会推迟**上游 credit**，属普通背压 |
| tapQ → Local 出 VC | ✅ | TapDrainer 1 flit/拍前进 |
| Local 出 VC → dir NI | ✅ | NI 收到 flit 即回 credit；tail 回 FreeVC |
| dir NI → 任何 | ❌ | dir 对 `RELAY_PUTX` 同步 pop，**下游无等待** ⇒ 汇点 |
| tapQ → 网络输出通道 | ❌ | **本方案刻意删除的边**（副本不再是 leg，主腿不看副本） |

因为没有从 Local 回到网络的路，任何环都不可能经过 tapQ/Local；
而网络部分本身是无环的。∎

**与今天的关键区别**：今天的环是
`Local →网络 → Local`（由“副本腿在输入 VC 里排在主腿前”制造），
本方案删掉了 `Local → 网络` 这一半。

**注意**：这个论证成立的前提是
(a) dir NI 对 tap 消息**无条件 pop**（trace 模式下成立：`RELAY_PUTX` 静默 pop，
dir 的 `requestToDir` 不因背压拒收）；
(b) TapDrainer 不会被饿死（T2 旁路下天然 1 拍内可发；T1 SA 集成下
需要给 tap requester 至少 RR 一票，可证明有界）。
若未来 dir 侧引入接收背压（例如真 DRAM 回写队列），(a) 失效，
必须把 `Local 出 VC` 视为普通通道并重新论证。

---

## 8. 尺寸估算

参数：`S` = 每 (port,vnet,vc) 的 tap 队列深度；4x8 fabric = 32 router；
每 router 入端口 5 个（N/S/E/W + Local）；只有承载 trace 流的 vnet 需要
（实测 trace 只跑 vnet0/1，通常仅 vnet0）。

| vcs_per_vnet | S | 每 router 字节 | 全网字节 |
|---|---|---|---|
| 1 | 2 | 5×1×2×128 = 1 280 | 41 KB |
| 1 | 4 | 5×1×4×128 = 2 560 | 82 KB |
| 2 | 4 | 5×2×4×128 = 5 120 | 164 KB |
| 4 | 4 | 5×4×4×128 = 10 240 | 328 KB |

对比：spec §11 评估过的「输出侧 temp buffer」版是 **18 432 B/router**
（144 flits 最坏情况）。本方案默认配置（vcs=2, S=4）是 5 120 B/router，
**约为其 28%**；且 `--trace-tap-real=false` 时可完全不为 tapQ 分配
（队列空、零开销）。

`S=4` 的选取依据：`S = buffers_per_data_vc` 使被 tap 的流不因副本队列
比主 VC 浅而额外掉吞吐；`S=2` 是「明显更省面积、可能轻微掉吞吐」的折中。

---

## 9. 代码改动点

| 文件 | 位置 | 改动 |
|---|---|---|
| `TraceReplay.cc` | `hook()` `:367-380`（single-cont）、`:450-462`（branch） | 不再把 tap 腿塞进 `hr.copies`；改为返回 `hr.tapHere=true`（`Copies` 只留网内扇出） |
| `TraceReplay.hh` | `HookResult` | 新增 `bool tapHere` |
| `TraceReplay.cc` | `onArrival()` `:544-556`、`:303-309` | 虚拟口径分支不变；`m_tapLocalDelivered` 计数点改为「入队」或「出队」（二选一，见 §10） |
| `InputUnit.hh` | `struct TraceVc` `:158-205` | 加 `tapQ`、`tapDeferredCredits`；`copies` 语义收窄为“网内扇出” |
| `InputUnit.cc` | `wakeup()` HEAD/BODY 分支 | 克隆入队；HEAD 时清空 `tapQ`（新包） |
| `InputUnit.cc` | `increment_credit()` `:272` | credit 归还按 §6.2 门控（P2） |
| `Router.hh/.cc` | 新增 `TapDrainer`（Consumer） | 每拍排空 `tapQ`（T1/T2 二选一） |
| `SwitchAllocator.cc` | `arbitrate_inports()` `:154-260` | T1：TapDrainer 作为额外 requester；`grantLeg()` `:280-430` 的 replicating 分支不再需要为 tap 处理 copy 游标 |
| `GarnetNetwork.hh/.cc/.py` | `traceTapReal()` 邻近 | 新增 `tap_queue_depth` 参数（SimObject 参数，驱动暴露 `--trace-tap-depth`） |
| `TraceReplay.cc` | `regStats()` `:642-650` | 新增 `trace_tap_queue_max`、`trace_tap_queued_bytes`、`trace_tap_deferred_credit_cycles` |

净效果：`SwitchAllocator` 里那套「副本腿 + `copy_pos`/`primary_sent` 游标 +
Local 口 outport 延迟解析」可以整块退化成**只处理网内扇出**
（并行复制仍需要它），tap 路径独立。

---

## 10. 口径与统计

| 口径 | 影响 |
|---|---|
| `links.csv` 逐链路 flit | **不变**（Local 口不进口径） |
| `reconcile_event_log.py` A–F | **不变**：`tapDelivered` 只做记账（`TraceScheduler::tapDelivered` 仅累加 `m_tapBytes` + 写 `TAP` 事件，见 `src/mem/ruby/structures/TraceScheduler.cc:216`），不参与 any 依赖门控 ⇒ 副本交付时刻可推迟不影响 causality |
| `trace_tap_local_delivered_bytes` | 必须保持等值；建议计数点放在**出队（真正发给 NI）**，与旧口径“每字节一份真实副本”一致 |
| dir 侧 `requestToDir.m_msg_count` | 维持“每条被 tap 的流 1 条消息”（副本仍是整包） |
| 新增统计 | `trace_tap_queue_max`（压力探针）、`trace_tap_deferred_credit_cycles` |

**时序副作用**：副本交付会比今天晚 0～几拍（取决于 Local 口当时是否忙），
而不是与主腿第一跳同拍。旧口径刻意让副本“与网内推进同拍起步”是为了
对齐 [A2] 虚拟基线；本方案放弃这一点，需在 spec 里显式记录
（makespan 预期 +1~2%，要实测）。

---

## 11. 验证计划（改完后必须全绿）

1. **新增死锁回归（本方案的核心价值）**：`vcs=1 + serial + tap-real +
   buffers=4` 四窗口必须全部 `WINDOW_DONE`（今天 3/4 死锁）。同时保留
   `vcs=2/4` 四窗口作对照。
2. **口径**：每窗口 `reconcile_event_log.py` A–F 全 PASS；
   逐链路 flit vs `links.csv` EXACT（76 条链路零差异）；
   `trace_tap_local_delivered_bytes` = 基线值（s1-a 259 056）。
3. **回归旧路径**：`--trace-tap-real=false` 时行为与统计必须与今天逐位一致
   （虚拟 tap 计数 1067 等）。
4. **复制档位**：`off/serial/parallel` × vcs={2,4} 四窗口，
   per-link flit 全部仍与 `links.csv` 一致（确认与并行复制不打架）。
5. **压力探针**：记录 `trace_tap_queue_max`；若四窗口下 >0（队列被用到），
   说明 S 偏小或负载偏高，需要报告；若 `full_cycles>0`，P2 的 defer
   逻辑必须实现，否则不可上线。
6. **`--sim-cycles`** ≥ 10× `plan_report.txt` 估计（s4-a 最大 5 880 ⇒ ≥ 58 800）。

---

## 12. 风险与开放问题（实现前需要拍板）

1. **spec §11 的“未批准”类别**：本方案确实是 router 内缓冲，
   但比被否的 18 432 B 版本小一个量级（5 120 B/router @ vcs=2,S=4）。
   需要确认是否可以按这个更小的形态批准。
2. **dir NI 无条件 pop 是前提**：一旦 dir 侧变成会阻塞（真实 DRAM 背压、
   dir 队列满），Local 出 VC 就会变成普通通道，论证失效 ⇒ 必须重新做
   CDG 检查（可以把 `Local` 通道与网络通道放到同一张图上验环）。
3. **与 HOOK_EJECT 共用 Local 口**：eject 流和 tap 副本都会走 Local 口。
   两者消费者都是 dir（不阻塞），理论上无环；但要保证 SA 不给 tap
   requester 造成 eject 饿死（RR 即可，优先级优化另说）。
4. **与 `parallel` 复制的交互**：`copies` 里仍有网内扇出，`copy_pos`/
   `primary_sent` 游标语义要在“copies 不含 tap”后重新核对一遍
   （尤其是 `flitDone()` 的判据与 TAIL 释放条件）。
5. **多 flit 的 tap 与 packet 语义**：副本仍是整包（HEAD/BODY/TAIL），
   这样 dir 侧消息数不变；若要进一步简化，可把每个副本 flit 发成
   独立的 `HEAD_TAIL` 小包（M2，见下），让 Local 出 VC 每 flit 释放，
   代价是 dir 侧消息数 ×flits。
6. **面积/功耗**：每 router 多 20 个 FIFO（vcs=4 时），需要给出一版
   综合估算；若目标是“面积中立”，只能选 `S=2` 或共享 FIFO（M3）。

### 备选形态

* **M2（per-flit 副本小包）**：副本 flit 全部发 `HEAD_TAIL`，Local 出 VC
  每拍释放 ⇒ Local 口退化成无状态管线。改动小、证明更干净，
  但 dir 消息数 ×F，统计/口径需同步改。
* **M3（router 级共享 FIFO）**：每 Local 口一个共享 FIFO，
  省面积（每 router 只 1 个队列），代价是需要动态 credit 记账
  （上游 credit 依赖共享 FIFO 占用）⇒ 引入跨流耦合，论证变复杂。

---

## 13. 与其它方案的关系

| 方案 | 切哪条边 | 可证明 | 代价 |
|---|---|---|---|
| 方案 1 `vcs>=2`（现行门禁） | E1 的独占性（靠第二个 VC） | ⭕ 经验 | 面积 ×2，vcs=2 已默认 |
| 方案 2 副本专用 VC 类 | 同 1，但结构性 | ⭕ 半可证 | 小改动，仍需 vcs≥2 |
| **方案 3 影子队列（本文）** | **E2、E3 直接删除** | ✅ | 5 120 B/router @ vcs=2,S=4，需批准 |
| 方案 4 Local 无流控旁路 | 只能切 `Local→网络` 半边 | ⭕ | 与 3 组合才根治 |
| 方案 5 加深 buffer | 想切 E3 | ❌ 实测无效 | 已实测：buf8/buf32 仍死锁或静默 stall |

**建议落地顺序**：方案 3 的 P1（不加 defer、先测 `trace_tap_queue_max`）
→ 四窗口验证（含 vcs=1 新回归）→ 视压力决定是否做 P2。
