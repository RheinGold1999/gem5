# Garnet 路由器内组播（in-router multicast）工作原理

本文说明 `--enable-multicast` 打开时,一个 fan-out（一进多出）数据包在 Garnet 路由器里
**如何被共享 fork buffer 接住、如何由每个分支独立发送、如何与正常流量共享出端口**。
只讲组播;归约（reduction）是独立模块,见 `docs/multicast-reduction-router-impl.md`。

> 若要按本文的设计去做 **RTL / 独立硬件实现**,请看与仿真器无关的
> [`docs/multicast-engine-spec.md`](multicast-engine-spec.md)（信号/表/状态机/拍级规则/
> 尺寸规则/断言/验证计划）;本文是同一机制的软件实现讲解,两者互为补充。

相关代码（全部在 `src/mem/ruby/network/garnet/` 下）:

| 文件 | 作用 |
|---|---|
| `router_in_network/MulticastUnit.{hh,cc}` | 组播引擎:准入、存 flit、分支调度、发包、统计 |
| `router_in_network/ForkBufferTable.hh` | 纯记账的 fork buffer（容量 / 预留 / 引用计数 / 配额） |
| `router_in_network/McastRoute.hh` | 从 trace plan 得到的 fan-out 描述（主分支 + 各拷贝分支） |
| `InputUnit.{hh,cc}` | 消费侧接入点:`inNetPreConsume()` 里的 peek→准入→存 flit |
| `SwitchAllocator.{hh,cc}` | 统一出端口仲裁:normal / multicast / reduction 三类共享一个端口 |
| `CrossbarSwitch.{hh,cc}` | 每个出端口多出的一块 internal switch buffer,承载引擎产生的 flit |
| `Router.{hh,cc}` | 持有两个引擎,`grant_internal_switch()` 把 flit 送进 crossbar |
| `flit.{hh,cc}` | `InNetKind` 标记（None / Multicast / Reduction） |

---

## 1. 开关语义

`--enable-multicast`（默认 **off**）选择 fan-out 的复制实现;两条路径互斥:

* **engine off（driver 默认）**：没有任何 flit 带 `InNetKind::Multicast`，组播
  引擎不接收 flit/不申请 out-VC/不参与仲裁。带 fan-out 的 plan 仍可回放：hook
  只改写直行/首选 continuation，fork router 负责 eject，归属 tester 通过
  `relayLeg(...)` 重新注入其余腿（`--trace-fanout-reinject`，engine off 时
  driver 默认打开；旧 multicast-off 语义）。tap 走 `copybuf`。
* **engine on（可选）**：只有 **trace hook 判定为 fan-out
  （`HookResult.copies` 非空）的包**进入引擎；其余所有流量（合成流量、
  无 fan-out 的 trace 流、跨 die 流量）仍走原生通路。tap 可选 `branch`
  （`copybuf` 也可）。engine on 会把 `--trace-fanout-reinject` 强制关掉，
  两者同时设置是 fatal。

因此开关不改变既有流量的路径,只改变"需要复制的包"由谁复制;旧 copy-leg
（`TraceVc`+SwitchAllocator 多 leg）已删除(§12)。

---

## 2. 为什么要在 router 内做:两种复制方式的差别

原来的 trace 复制（`--trace-mcast-replication`）是**在输入 VC 上按 leg 逐 flit 复制**:
同一个 flit 被克隆出 N 份、分别申请各自的出 VC,然后原 flit 只有在所有 leg 都发完后
才被弹出、才归还输入 VC 的 credit。由此带来两个结构性限制:

1. 输入 VC 被"最慢的 leg"拖住:某条 leg 没有出 VC 或没有下游 credit 时,整个包的
   剩余 flit 无法继续进入路由器,输入 VC 长期占用,形成队头阻塞;
2. 多 flit 包 × 多 leg 时,复制在输入 VC 上串行化,无法与"别的新包进入"重叠。

router 内组播把这两件事解耦:**flit 只存一份（共享 fork buffer）,credit 存进来就还,
复制动作延后到每个分支真正发送时**。每多一个分支只多一次"读 buffer + 发包",不再多
一份 buffer 占用。

---

## 3. 三层数据结构

### 3.1 Flow（流）

```c++
struct FlowCtx {
    bool     valid;
    uint32_t id;
    uint32_t used;     // 该流当前占用的 entry 数
    uint32_t quota;    // 该流的 buffer 配额
    uint32_t packets;  // 该流进行中的 packet 数
};
```

v1 的 `flow_id` = 源 NI 号（`route.src_ni`）。`quota` 来自
`--multicast-flow-buffer-quota`,0 表示"配额 = 整个 buffer"。配额的作用是防止一条
大流把共享 buffer 全部占满,使其它流永远无法准入。

### 3.2 Packet（包上下文）

```c++
struct PacketCtx {
    bool     valid;
    uint32_t flow;
    uint32_t length;      // 该包的 flit 数（来自 plan: traceExpectedFlits）
    uint32_t reserved;    // 已为该包预留但尚未落盘的 entry 数
    uint32_t arrived;     // 已落盘的 flit 数
    uint32_t branches;    // 分支数（= ref_count 初值）
    int      inport, vc;  // 来源端口 / 输入 VC（仅用于诊断）
};
```

`reserved` 与 `arrived` 分开计数,是为了让"整包预留"和"逐 flit 落盘"可以互相独立地
被检查:`reserved` 是还没来的那部分容量,`arrived` 是已经在 buffer 里的部分。

### 3.3 Branch（分支）——每个分支一个独立状态

```c++
struct McBranchState {
    int      pkt, branch_id;
    int      outport;           // -1 = 由 routing table 按 net_dest 解析
    int      resolved_outport;
    int      outvc;             // 本分支独占的出 VC,-1 = 尚未分配
    int      vnet, cls;
    NetDest  net_dest;
    int      dest_router, trace_id;
    uint32_t read_index;        // 本分支自己的读指针（绝不共享）
    bool     head_sent, tail_sent;
};
```

分支 0 是"主延续"（原始 packet 的 route）,分支 1..N 是拷贝 leg。
**每个分支一个 `read_index`**——这是整个设计的关键:慢分支慢在自己身上,
不会把别的分支的读指针一起拖住。一个共享读指针会直接退化成"最慢者决定全体",
规范里明确禁止。

### 3.4 Entry（fork buffer 的一项）

```c++
struct Entry {
    bool     valid;
    int      packet;
    uint32_t flit_index;
    int      ref_count;   // 还有几个分支需要发这一 flit
};
```

flit 本体存在 `MulticastUnit::m_slot_data[slot]`,`Entry` 只做记账。
**一个 entry 只被真正发送时才会减引用**:`ref_count` 从 `branches` 开始,每被一个分支
发出去一次减 1,减到 0 才释放 `flit*`。被仲裁器"看中"（grant）不算消费。

---

## 4. 一个 fan-out 包的完整生命周期

### 4.1 到达:先 peek,后决定

`InputUnit::wakeup()` 的第一步就是 `inNetPreConsume()`,它**在 `consumeLink()` 之前**
用 `m_in_link->peekLink()` 拿到队头 flit。原因很实在:

* 若先弹出再发现"buffer 不够 / 描述符不够",flit 已经离开链路、上游 credit 已经
  归还,这个包要么被丢弃要么被拆成半个——两者都违反"绝不部分准入";
* 所以准入必须在"消费"之前完成。被拒时 flit 仍留在链路里,不归还 credit
  （上游 VC 继续背压）,下一拍再看一次。

### 4.2 读取 fan-out 计划（hook 只跑一次）

fan-out 计划来自 `Router::traceHook()`,但 hook 有副作用（`TraceReplay::deliverLocalTap`
会打 `TAP_LOCAL` 事件、把本地 tap 拷贝推进 copybuf FIFO）。因此 hook 结果按
`(inport, vc)` 缓存在 `InputUnit::m_mc_plan[vc]` 里:

```c++
struct McPlan {
    bool      valid;
    int       trace_id;
    TraceReplay::HookResult hr;
    MulticastRoutePtr       route;   // 由 hr 构造一次,复用
};
```

* 首次看到某个 head:跑一次 hook,缓存 `hr`;若 `hr.action != HOOK_REWRITE` 或
  `hr.copies` 为空（无 fan-out）,直接交回原生的消费路径（原生路径也会复用这份缓存,
  所以 hook 仍然只跑一次）;
* 由 `hr` 构造 `MulticastRoute`:主分支来自 `hr` 自身的 `{outport, next, net_dest, cls, cont}`,
  每个 copy leg 一条 `{local = (next == 本路由器), outport = local ? -1 : traceOutportForNext(next),
  dest_router = next, net_dest, cls, trace_id = cont}`;
* **一致性检查**:`packet_flits = traceExpectedFlits(该 head 的 rec)`,每个 leg 的
  `traceExpectedFlits(cont)` 必须等于它,否则 panic。共享 buffer 只存一份 flit,
  所有分支按同一个 flit 序列发送,长度不同在语义上就不可表达（这是 plan 的错误,
  不是运行时可妥协的情况）。

### 4.3 整包准入（atomic）

`ForkBufferTable::admit(flow, flits, branches, inport, vc, &pkt)` 按顺序检查,
**任何一项失败都直接返回,且不改动任何状态**:

| 顺序 | 检查 | 失败码 |
|---|---|---|
| 1 | `0 < flits <= multicast_max_packet_flits` | `BadPacketLength` |
| 2 | `branches >= 1` | `NoBranch` |
| 3 | `max_outstanding_flits > 0` 时要求 `flits × branches <= max_outstanding_flits` | `TooManyOutstanding` |
| 4 | 本流配额:`used + flits <= quota`（且新流必须能装下自己的整包） | `FlowQuota` |
| 5 | 共享 buffer:`used + reserved + flits <= capacity` | `NoEntries` |
| 6 | packet 上下文槽 / branch 描述符槽 / flow 槽 | `NoPacketSlot` / `NoBranchSlot` / `NoFlowSlot` |

全部通过后一次性提交:`m_reserved += flits`、`flow.used += flits`、
`flow.packets++`、占用 packet 槽、分支计数写入。

要点:

* **容量检查按整包做**,不是按 flit 做。一个 8-flit 的包在 buffer 只剩 4 项时
  根本不会被接纳,绝不会出现"前 4 个 flit 在 buffer 里、后 4 个卡在链路里"的半包。
* **`max_packet_flits` 是硬上限**:超过它的包直接拒绝,不截断、不降级。
  （因此配置时必须保证 `multicast_max_packet_flits <= multicast_buffer_capacity`,
  否则所有超长包都必然被拒。这是配置约束,不是静默行为。）
* 被拒后 `InputUnit` 的动作:保持 head 在链路中、**不归还 credit**、`schedule_wakeup(1)`
  下一拍重试,复用缓存的 plan（hook 不再跑）。这就是规范允许的队头阻塞:
  这一个输入 VC 停住,但不影响其它 VC / 其它端口。

### 4.4 落盘:head + body/tail 逐 flit 进 buffer

准入成功后,head 被 `consumeLink()` 弹出并交给引擎;

```c++
mu->setRoute(pkt, *plan.route);   // 必须先装分支描述符
mu->storeFlit(pkt, head);         // 再存第一个 flit
```

**顺序不能反**:`storeFlit()` 里 entry 的 `ref_count` 取的是 `p.branches.size()`,
如果先存 flit 后 `setRoute`,第一个 entry 的 `ref_count` 会是 0,一发送就断言失败
（这正是第一次 `--enable-multicast` 跑崩的原因:
`ForkBufferTable.hh:242 Assertion 'e.ref_count > 0' failed`）。

此后每个 body/tail 到达时走 `inNetPreConsume()` 的第二条分支:

```c++
if (mu->enabled() && m_mc_packet[vc] >= 0) {
    consumeLink();
    mu->storeFlit(pkt, flit);          // 存一份,所有权转移给 buffer
    if (tail) { mu->noteTailStored(pkt); ... }
    increment_credit(vc, last, curTick());   // 立刻归还输入 VC credit
    ...
}
```

每个 flit 落盘后**立即**归还一个上游 credit:输入 VC 的释放与分支进度完全解耦。
tail 到达时检查实际 flit 数与 plan 一致（`Router[%d]: multicast burst of rec %d
delivered %d flits, plan expects %d`）,并打点 `traceArrival()`。

### 4.5 分支发送（每个分支自己的节拍）

分支调度在每个出端口的仲裁周期里发生（见第 5 节）。`MulticastUnit::collectRequests()`
挑选"当前可发"的分支:

```c++
if (!pkt.valid || br.tail_sent)          return false;
if (br.read_index >= pkt.arrived)        return false;   // flit 还没到
if (pkt.slot_of_flit[br.read_index] < 0) return false;
```

然后检查资源,并**区分两种等待并分别计数**:

* `br.outvc < 0` → 需要 `OutputUnit::has_free_vc(vnet, cls)`,没有就
  `branch_output_vc_wait_cycles++`（出 VC 不够）;
* `br.outvc >= 0` → 需要 `OutputUnit::has_credit(br.outvc)`,没有就
  `branch_credit_stall_cycles++`（下游 credit 不够）。

两条都是"本分支自己等",别的分支照常前进。

**出 VC 只在真正要发 head 时申请**,绝不在准入时给所有分支预占 VC:

```c++
if (outvc < 0) {
    outvc = out_unit->select_free_vc(vnet, cls);   // 现在就分配
    if (outvc < 0) return nullptr;                 // 失败:什么都不改
    br.outvc = outvc;
}
```

分配后这个 VC 归该分支独占,直到它的 TAIL 发出、由下游 free-VC 机制回收。
分支从不绕过 Garnet 的 VC 分配,也不自己维护 credit 计数:所有 credit 操作都通过
`OutputUnit::decrement_credit()` / `increment_credit()`。

### 4.6 提交:Grant ≠ Send ≠ Commit

`commit(req)` 会**重新校验**一次（因为 `collectRequests` 之后到真正发包之间可能
过了一个仲裁步骤）:

1. 分支仍然 ready（`branchReady`）;
2. 出 VC 仍可用（新分配成功,或已有 VC 仍有 credit）;
3. 全部满足才做真正的发送动作:
   ```c++
   flit* nf = src->clone(m ? m->clone() : MsgPtr());
   route.trace_id = br.trace_id;  route.dest_router = br.dest_router;
   route.net_dest = br.net_dest;
   nf->set_route(route); nf->set_outport(port); nf->set_vc(outvc);
   nf->advance_stage(ST_, m_router->curCycle());
   out_unit->decrement_credit(outvc);
   if (m_table.dropRef(slot)) { m_slot_data[slot] = nullptr; delete src; }
   br.read_index++;
   if (idx == 0)            br.head_sent = true;
   if (idx + 1 == length)   br.tail_sent = true;
   m_router->grant_internal_switch(InNetKind::Multicast, nf);
   ```

失败路径全部是 `return nullptr`,**不推进 `read_index`、不减 `ref_count`、不动
round-robin 指针、不消费 credit**。所以"仲裁器看中了但没发出去"不会造成任何
状态漂移。

每个分支拿到的是**独立的 `flit` 和独立的 `Message` 克隆**（`m->clone()`）:
`OutputUnit` 里存的是裸 flit 指针,而 gem5 的 enqueue/dequeue 记账是按 `Message`
对象做的,所以每个副本必须有自己的一份（与原有 tap-copy 逐副本 clone 的做法一致）。
主分支克隆自原始 `MsgPtr`,拷贝分支各有一份独立 `Message`。

### 4.7 引用计数与释放

* 存 flit 时 `ref_count = branches`;
* 每个分支成功发出一份 → `dropRef(slot)` 减 1,`buffer_refcount_updates++`;
* `ref_count == 0` → 释放 `flit*`（`delete`）,slot 回到池子;
* 某分支发出 TAIL（`idx + 1 == length`）→ `tail_sent = true`;
* **所有分支都 `tail_sent`** → `m_table.releasePacket(pkt)`（归还该包剩余预留下
  若有）、清空分支表、`packets_completed++`、`compactBranches()` 重排扁平分支
  列表并把每个端口的 RR 指针取模修正。

因此一个 flit 的死亡时机是"最后一个需要它的分支发完",而不是"任何一个分支发完"。

---

## 5. 统一出端口仲裁

引擎没有自己的出端口通路:所有 flit（normal / multicast branch / reduction result）
都经过 `SwitchAllocator::arbitrate_outports()` 的**同一个每端口仲裁**,
每端口每拍最多一个 grant。

### 5.1 三类轮转

```c++
int rot = m_internal_rr[outport] % 3;   // 0: normal 先,1: multicast 先,2: reduction 先
InNetKind first  = (rot == 1) ? Multicast : Reduction;
InNetKind second = (rot == 1) ? Reduction : Multicast;
internal_granted = grantInternal(outport, first) ||
                   grantInternal(outport, second);
```

* `rot != 0` 时先给出端口内部的 multicast / reduction 请求一次机会;
* 内部请求得到 grant 后,本拍不再走 normal 的 crossbar 请求循环
  （`while (!internal_granted && ...)`）;
* `rot == 0` 时先给 normal;若 normal 本拍一个都没发出去
  （`!internal_granted && sent == 0`）,再让内部请求补位——这样 normal 流量
  不会被组播/归约长期饿死;
* `m_internal_rr[outport]` 每拍轮转,三类轮流优先。

### 5.2 请求与提交

`grantInternal(outport, kind)`:

```c++
if (!unit->enabled()) return false;
if (unit->empty())    return false;
std::vector<InternalOutputRequest> reqs;
unit->collectRequests(outport, reqs, 1);   // 最多 1 个,保证端口一 flit/拍
if (reqs.empty()) return false;
m_internal_requests++;
flit *f = unit->commit(reqs[0]);
if (f == nullptr) { m_internal_stall_cycles++; return false; }
m_output_arbiter_activity++;
```

`collectRequests()` 里已经按"端口匹配 + 分支 ready + VC/credit 可用"筛选过,
`commit()` 再校验一次。这就是规范要求的 Grant / Send / Commit 三段:
在本实现里是同步调用链（grant 的那一拍就完成 send+commit）,但三者语义分开写,
失败路径不产生任何副作用。

### 5.3 internal switch buffer

`grant_internal_switch()` 不经过 `arbitrate_inports` 的正常输入端口请求,
而是直接把 flit 放进该出端口独立的 internal slot:

```c++
crossbarSwitch.update_sw_winner_internal(t_flit->get_outport(), t_flit);
schedule_wakeup(Cycles(1));
```

`CrossbarSwitch::init()` 把 `switchBuffers` 扩容为
`m_internal_base(=输入端口数) + 出端口数`,internal flit 落在
`switchBuffers[m_internal_base + outport]`,`wakeup()` 与 normal 的 switch buffer
同一套逻辑（等一拍 → `LT_` → `OutputUnit::insert_flit()`）,所以在出端口之后
的行为与普通 flit 完全一致,仍受下游 credit 与 free-VC 机制约束。

---

## 6. 配置参数（组播相关）

| 选项 | 默认 | 含义 |
|---|---|---|
| `--enable-multicast` | off | 打开组播引擎 |
| `--multicast-buffer-capacity` | 128 | 共享 fork buffer 的 entry 数 |
| `--multicast-max-packet-flits` | 32 | 单包 flit 上限（必须 ≤ capacity） |
| `--multicast-max-flows` | 16 | 并发流上限 |
| `--multicast-max-packets` | 32 | 并发 packet 上下文上限 |
| `--multicast-max-branches` | 32 | 全表驻留分支上限（不是每包上限） |
| `--multicast-flow-buffer-quota` | 0 | 每流配额（0 = 整个 buffer） |
| `--multicast-max-outstanding-flits` | 0 | `flits×branches` 上限（0 = 不限） |
| `--multicast-buffer-read-ports` | 1 | v1 保留（每分支每拍 1 flit） |
| `--multicast-admission-policy` | full_packet | v1 只支持 `full_packet`,其它值 fatal |

fan-out 实现选择:engine off → driver 默认 `--trace-fanout-reinject` on;
engine on → reinject 强制 off。tap 默认 `copybuf`(depth 32),`branch` 仅
engine on。

额外的硬性检查（`Router` 构造时）:

* `--enable-multicast` 要求 **`--vcs-per-vnet >= 2`**(已经没有任何 VC class 映射;
  分支取该 vnet 的一个空闲 out-VC,不能与主流的唯一 VC 共用)。`--allow-unsafe-vcs1`
  只为死锁分析保留。
* tap 形状只有 `--trace-tap-copy-mode=copybuf|branch`；`branch` 要求
  `--enable-multicast`，`copybuf` 两种 engine 状态都可用。旧的 serial/parallel
  复制以及 perflit/packet/`--trace-tap-bw` 已删除(见 §12)。
* `--enable-multicast` 与 `--trace-fanout-reinject` 互斥(engine on 会把
  reinject 强制关掉);带 fan-out 的 plan 只在两者都未设置时才在加载期 fatal。
  默认 engine off 且 reinject on，所以带 fan-out 的 plan 可直接回放。
* `--enable-reduction` 必须给 `--reduction-tree-config`,否则 driver fatal
  （没有树就没有任何端口能成为贡献者,打开等于静默无效）。

---

## 7. 统计

只有 `--enable-multicast` 打开时才会注册（关闭时 `stats.txt` 里没有任何新增行,
所以关闭态的数字与原生完全可比）:

`multicast_packets_received` / `_admitted` / `_completed`、
`multicast_admission_failures`、`multicast_admission_stall_cycles`、
`multicast_buffer_stall_cycles`、`multicast_buffer_high_watermark`、
`multicast_buffer_occupancy_avg`、`multicast_buffer_refcount_updates`、
`multicast_active_flows` / `_packets` / `_branches`、
`multicast_branch_stall_cycles`、`multicast_branch_flits_sent`、
`multicast_branch_output_vc_wait_cycles`、`multicast_branch_credit_stall_cycles`。

另加路由器级的统一仲裁计数:`out_arb_internal_requests`、
`out_arb_multicast_grants`、`out_arb_reduction_grants`、`out_arb_internal_stall_cycles`。

诊断含义:

* `admission_failures > 0` → buffer / 配额 / 描述符不足,包被整包拒绝(输入 VC 阻塞);
* `branch_output_vc_wait_cycles` 高 → 出 VC 是瓶颈（该端口 vnet/class 的 VC 太少）;
* `branch_credit_stall_cycles` 高 → 下游 input buffer 满（真正的下游背压）;
* `buffer_high_watermark` 贴近 capacity → 共享 buffer 是瓶颈;
* `out_arb_internal_stall_cycles` 高 = 内部请求拿到轮转机会却 commit 失败（VC/credit 缺失）。

---

## 8. 死锁分析（组播部分）

路由器内部新增的资源链:

```
输入 VC ──(存 flit, 立即还 credit)──▶ fork buffer entry ──▶ 分支 read pointer
                                                        └──▶ 分支出 VC ──▶ 下游输入 VC
```

* **输入 VC → fork buffer 是单向的**:flit 一落盘就归还上游 credit,输入 VC 的释放
  不等任何分支进度,因此这条边不可能与"分支等资源"形成环。
* **fork buffer 不是"持有等下游"的资源**:分支只在**还没拿到**出 VC 时等待,
  绝不会"拿着一个出 VC 等另一个出 VC";一个分支同时最多拥有一个出 VC。
* **出 VC 持有到 TAIL**:与普通 Garnet 包完全一样,由下游 free-VC credit 回收,
  没有引入新的持有期或新的 VC 依赖方向。
* **仲裁不产生"占用等待"**:每端口每拍至多一个 grant,候选请求本身不持有资源
  （请求只是候选,commit 才分配/消费）,失败的 grant 不推进任何指针。

系统级风险与应对:

* **准入失败造成的 HOL**:被拒的 head 占住一个输入 VC。这是规范接受的代价;
  v2 的 escape-VC / 专用 VNet 方案在实测的四个窗口里并不需要
  （admission 失败数为 0）。
* **单树 rank 序（`parent.rank < child.rank`）只是单树无环论证**,不是全网死锁证明;
  四个窗口 + 合成压测无死锁,这只是证据,不是证明（完整证明需要规范里列出的
  escape-VC / dedicated-VNet 构造）。

### 8.1 `vcs_per_vnet=1` —— 实测过一次,门禁保留

当前版本**没有 VC class**:分支用 `select_free_vc(vnet)` 取该 vnet 的空闲
out-VC,trace 注入也不再限制在偶数偏移(`calculateVC` 已去掉 class 限制)。
`vcs_per_vnet=1` 剩下的是一个纯粹的"持有并等待"结构:LOCAL tap 分支可能把
该 vnet 唯一的 Local 出 VC 一直持有到 TAIL,而同一 vnet 的普通 EJECT 正好
需要这个 VC。因此 `--enable-multicast` 要求 `vcs_per_vnet >= 2`;
`--allow-unsafe-vcs1` 只绕开 Router 构造函数的门禁(每个 run 打一条警告),
仅用于死锁分析。

下表是**删除 copy-leg 之前**测的(当时还有行/列 class,serial 给每条腿打
`cls=-1`),保留作为"这四组窗口在 vcs=1 下没有闭合成环"的证据,不是证明;
旧的 class 偏移串号论证随 class 一起作废。

| window | 引擎关闭 | copybuf + multicast | branch + multicast |
|---|---|---|---|
| s1-layer-a | 2 757 000 | 2 720 000 | 2 870 000 |
| s1-layer-b | 2 349 000 | 2 318 000 | 2 421 000 |
| s4-layer-a | 8 098 000 | 8 202 000 | 8 516 000 |
| s4-layer-b | 7 553 000 | 7 503 000 | 7 838 000 |

8 个 multicast run 全部"trace replay complete"跑完窗口,没有触发
`Possible network deadlock in vnet ...`(阈值 50 000 拍);
`reconcile_event_log.py` A–F 全 PASS、逐链路 flit 数 EXACT
(13 633 / 11 920 / 47 636 / 42 904)。竞争确实存在但从未闭合成环:所有 run 的
admission 失败数、被放弃的 tap 分支数都是 0;分支出 VC/credit 等待在 branch 模式下
是 1472 / 420(s1-layer-a)与 3057 / 3365(s4-layer-a),copybuf 模式下 s4-layer-a
只有 89 / 15。

结论:**没有观察到 `vcs_per_vnet=1` 下的死锁**;门禁保留的理由是 LOCAL 分支与
同 vnet EJECT 的持有等待环真实存在,这组窗口只是证据、不是证明。
`--allow-unsafe-vcs1` 只用于死锁分析与实验,不要用来出参考数据。

---

## 9. 验证结果

### 9.1 主机单测（不需要 gem5 二进制）

`tests/router_in_network/test_fork_buffer.cc`（M1 一进二、M4 buffer < packet 整包拒绝、
M5 buffer == packet 接纳、M6 流配额、M7 并发包/无部分准入/描述符耗尽、
outstanding 上限、refcount 生命周期）:

```
g++ -std=c++17 -O2 -I src -o /tmp/t_fork tests/router_in_network/test_fork_buffer.cc && /tmp/t_fork
# FORK BUFFER: all checks passed
```

### 9.2 trace replay（默认 trace `noc-trace-4x6-xy`,repeat=1）

fan-out 默认由 engine off 的 eject+tester reinject 实现(§1/§6);组播引擎
是 engine-on 的可选路径。下表两列均为 **engine on**(旧配置 vcs=2 /
router_latency=2),不是当前 driver 默认；当前默认的数字尚未重新测量。

| 窗口 | branch（engine on） | copybuf | reconcile | 逐链路 flit |
|---|---|---|---|---|
| s1-layer-a | 2 131 000 | 2 156 000 | A–F PASS | EXACT（13633） |
| s1-layer-b | 1 821 000 | 1 819 000 | A–F PASS | EXACT（11920） |
| s4-layer-a | 6 502 000 | 6 439 000 | A–F PASS | EXACT（47636） |
| s4-layer-b | 5 928 000 | 5 891 000 | A–F PASS | EXACT（42904） |

当前 driver 默认 tap 形状是 **`copybuf`**(engine off + reinject,depth 32);
上表两列均为 **engine on** 的参考:branch 拷贝是组播引擎的**一等包**
(fork buffer → Local out-VC → Local 口 → NI),因此它出现在网络统计和 Local
链路计数里;copybuf 仍作为“无因果开销”口径,用于复现无 tap 时序。

**流水线对齐**:fork buffer 的读出尊重 router 流水线——存入的 flit 在
`到达拍 + pipe_stages-1` 才对分支可读（`McPacketState::flit_ready_cycle`,
`branchReady()` 检查,InputUnit 在存入时预约 wakeup）,与 stock 输入 VC 的
`advance_stage(SA_, clockEdge(pipe_stages-1))` 完全一致,引擎不再每跳省 1 拍
（`router_latency=1` 时退化为无操作）。对齐前的旧表
（2 167k/1 822k/6 431k/5 888k 对 2 072k/1 779k/6 318k/5 780k、"branch 快
3.8–4.4%"）反映的正是那个每跳 −1 拍的调度相位效应,不是 tap 传输差异。

* 打开态 per-link flit 与 `records.csv` 推导的静态计划完全一致:组播引擎只是改变了
  **复制发生在哪里**,没有增减网络上的 flit 总数;reconcile A–F 全 PASS。
* s1-layer-a 的引擎计数(branch):56 包 received/admitted/completed、152 次
  分支发送、152 次 refcount 更新、峰值 buffer 占用 4、出 VC 等待 13 拍、
  **admission 失败 0**;s4-layer-a:184 包、552 分支 flit、68 拍 credit 停顿。
* 无引擎时(stock router)仍与改动前一致:合成流量两开关都关闭时注入 flit 数
  434 不变,stats.txt 里没有 `multicast_*`/`reduction_*`。

---

## 10. 已知限制

1. **必须等长**:共享 buffer 的语义要求一个包的所有分支 flit 数一致;
   不一致在 `InputUnit` 里直接 panic（plan 错误）。
2. **`buffer_read_ports` 保留**:v1 每拍每分支最多发 1 flit,端口仲裁已经保证
   每端口每拍 1 个 grant。
3. **仅 `full_packet` 准入**;流配额是静态的（规范允许 v1 这样做）。
4. **fan-out 计划来自 trace hook**:没有 trace plan（纯合成流量）时不会有
   `HookResult.copies`,组播引擎即使打开也不会被触发。要让合成流量产生 fan-out,
   需要在网络层协议/Tester 里显式构造 `MulticastRoute`。
5. **本地 tap 拷贝只有两种实现**:默认 `copybuf`(engine off 时的 driver
   默认;hook 时克隆进 input 端口自己的 FIFO,不占 Local 口/out-VC/credit)
   与可选的 `branch`(需 engine on;拷贝作为被 tap 包的额外 LOCAL 分支走
   组播引擎,共享 fork buffer,真正以多 flit 包从 Local 口发出,占用自己的
   out-VC/credit/统一仲裁)。旧的 perflit/packet/`--trace-tap-bw` 已删除
   (见 §12)。流水线对齐后两者相差在 ±1.2% 内(见 §9.2/§11),剩下的差异
   就是真实 tap 传输代价。
6. **只有 LOCAL 分支可被放弃**:`--multicast-tap-abandon-cycles`(默认 0
   = 永不放弃,即拷贝无损;N>0 才选择有损)到期后丢弃该 tap 分支尚未发出的引用;网络内分支永不丢弃,
   因此 trace 的 fan-out 永远完整。放弃是唯一的“有损”路径(有统计计数)。
7. 长时间高压压测不构成形式化死锁证明(见第 8 节)。

---

## 11. tap 拷贝作为组播分支(`--trace-tap-copy-mode=branch`)

`--enable-multicast` 打开后,tap 拷贝有第二种实现:不克隆进 input 端口 FIFO,
而是作为被 tap 包的**一条额外的 LOCAL 分支**进入 fork buffer,与网络内分支
共享同一份数据,然后以真正的多 flit 包从 **Local 输出端口**发出(自己的
out-VC、credit、统一输出仲裁)。数据通路**不需要新代码**:`deliverLocalTap`
在 copybuf 关闭时本来就会把一条 Local `CopyInfo` 放进 `HookResult.copies`,
branch 模式 = 显式的门禁 + 放弃(abandon)策略。

**门禁**(全部在 config 期 fatal):需要 `--trace-tap-real` 与
`--enable-multicast`;tap 形状只有 `copybuf` 与 `branch` 两种(perflit /
packet / `--trace-tap-bw` 已随 copy-leg 一起删除)。copybuf 的 `trace_tap_copy_buf_*` 统计在 branch
下为 nan/缺失,投递计数仍是 `trace_tap_local_delivered`(四窗口 1067/830/
2086/1849 个拷贝,259 056/222 176/794 304/646 784 字节,与 copybuf 完全一致)。

**放弃策略**(`--multicast-tap-abandon-cycles`,**默认 0 = 永不放弃**(拷贝
无损);N>0 才是有损选项):只有
**LOCAL** 分支、且**还没发出任何 flit**(`br.outvc < 0`,卡在申请 Local
out-VC)时才可放弃。阻塞超过阈值后,把这个分支对“尚未发出的每个 flit”的
引用统一 drop(引用归零即释放 entry,不影响其它分支),标记 `tail_sent`,
全部分支结束时释放包;计数 `multicast_tap_branch_abandoned` /
`multicast_tap_flits_dropped`。尚未到达的 flit 在 store 时按“还活着的分支数”
记 `ref_count`,自动排除已放弃分支。

**已经拿到 out-VC 的分支永不放弃**:Garnet 的 out-VC 只能由下游 TAIL 的
free-signal 释放,截断的包要么让 out-VC 永久泄漏(本侧停在 `ACTIVE_`),
要么(若本地强设 `IDLE_`)把下游 input VC 交给新包、而它其实还被占用。
这种分支就像普通 Garnet 包一样等 credit——NI 对非 TAIL flit 立即回 credit,
只有 TAIL 会卡,而两侧对称,不会比普通流量更糟。

s4-layer-a 用阈值 8 实测:12 个分支被放弃(全部是“未发首 flit”,
`abandonBranch()` 里的 `assert(br.outvc < 0 && br.read_index == 0)` 可证)、
丢弃 81 个 flit,793 个包全部完成,reconcile A–F PASS,makespan 6 829 000
(不放弃时 6 847 000)。

**slot 复用**(实测踩到的坑):entry 一旦 refcount 归零就会被**同一包的后续
flit**复用(全包预留只保证空间,不保证实体常驻),因此 `dropRef()` 必须同时
清掉包内 `flit → slot` 映射,单元侧的 `slot_of_flit[]` 也一样。否则分支的
`dropRef` 会命中被复用的 entry、改掉别的 flit 的引用计数——这是 branch 模式
最初的崩溃点(`ForkBufferTable::releasePacket` 的
`idx < 0 || !m_entries[idx].valid`)。

**性能对照**(两列都开 `--enable-multicast`,同一 plan / repeat / sim-cycles;
四窗口都过 reconcile A–F 与 per-link flits EXACT):

| window | copybuf | branch | branch 相对 copybuf |
|---|---|---|---|
| s1-layer-a | 2 156 000 | 2 131 000 | −1.2% |
| s1-layer-b | 1 819 000 | 1 821 000 | +0.1% |
| s4-layer-a | 6 439 000 | 6 502 000 | +1.0% |
| s4-layer-b | 5 891 000 | 5 927 000 | +0.6% |

流水线对齐后两种形状相差 ±1.2% 以内:剩下的只是 tap 传输本身——branch 的
拷贝持有 Local out-VC、在 Local 口串行;copybuf 的拷贝走并行 FIFO、不碰
Local 口。`branch` 是保真形状(拷贝是真实网络流量,NI 与全部统计可见),
`copybuf` 是更省的形状。组播引擎本身不是瓶颈:0 次 admission 失败、
默认 0(永不放弃)下无放弃、每 router 峰值占用 2/2/5/5。tap 拷贝在 branch
形状走 Local **ext** link,不改变 `int_links` 计数,per-link flits 仍 EXACT。

---

## 12. 旧复制方式的删除(serial/parallel、perflit、packet、tap-bw)

本分支保留两种互斥的 fan-out 实现:默认 eject + tester reinject,以及可选的
router 内组播引擎。删除的是旧 copy-leg 机制:

* `TraceReplay` 的 class 映射(`cls_row`/`cls_col`)以及 allocator 里所有
  `HookResult.copies` 的 copy-leg 消费者;`hr.copies` 现在只承载引擎分支
  (网络内 leg + 可选 LOCAL tap 分支)。
* `InputUnit::TraceVc` 的复制状态(`copies`/`copy_pos`/`primary_sent`/
  `replicating`/`nextLeg()`/`flitDone()`),TraceVc 只剩 `{rec, dest, flits}`。
* `SwitchAllocator`:`PortRequest.leg`、`legOutport()`/`legOutvc()`、
  `grantLeg(...)`、并行多 leg 请求、tap-bw 槽位逻辑、perflit/primary 重试计数;
  `arbitrate_outports()` 每端口每拍 1 个普通 flit + 统一仲裁的 1 个 internal
  请求,`grant()` 回到 stock 路径。
* `CrossbarSwitch` 的 `maxCopiesPerInport()` 多拷贝排空、`NetworkLink` 的
  tap bandwidth(`--trace-tap-bw`)、`NetworkInterface` 加宽的 tap door /
  `noteNiAdmits`、`flit::set_tap_copy()`、`GarnetNetwork` 的 tap-bw/note*
  钩子,以及 `perflit`/`packet` 两种 tap 形状。
* `NetworkInterface::calculateVC` 去掉"trace 必须从偶数偏移注入"的 class
  遗留限制(已无 class),这也是本版本参考 makespan 比 copy-leg 版快
  2.4%–6.5% 的原因之一。
