# 路由器内组播（fork / replication）引擎 —— 硬件实现规格

> 状态：v1 草案（与任何具体仿真器无关，可直接作为 RTL 实现的输入）
> 适用范围：包交换 NoC 路由器内的**单点扇出复制**（one packet in, N copies out）
> 相关文档：`docs/multicast-impl-zh.md`（软件参考实现的内部讲解）、
> `docs/multicast-reduction-router-spec.md`（含归约引擎的完整设计）、
> `traffic/trace/noc-trace-4x6-xy/trace-replay-spec.md`（流量与验证背景）、
> `docs/multicast-engine-overview-en.md`（**英文**概述：实现原理 + 设计基本流程，不含细节）

本文描述的是一个**与实现技术无关**的硬件规格：只用到“拍（cycle）”“flit”
“虚通道（VC）”“信用（credit）”这些通用 NoC 概念。文中出现的软件类名/参数名
仅出现在**附录 A**，那只是“参考实现如何映射到本规格”的说明，不是要求。

---

## 0. 定位

### 0.1 目标

在一个输出端口严格 **1 flit/拍** 的路由器里，为“一个多 flit 的包要同时送往
多个输出端口（或本地下游单元）”提供：

1. **载荷只存一份**：不论扇出多少，包在路由器内只占一份缓冲；
2. **上游早释放**：flit 一落盘就给上游回信用，上游不必等待任何分支发完；
3. **分支解耦**：每个分支有自己的读指针、自己的出口 VC、自己的发送节奏，
   快分支不被慢分支拖住（反之亦然）；
4. **可原子准入**：容量/长度/流配额不够时**整包拒绝**，不产生半包状态，
   上游信用不退回（结果就是链路被回压，而不是 flit 被丢弃）；
5. **不绕过路由器流水**：flit 落盘后仍要经过与普通路径相同的流水延迟才能
   被分支读出，因此复制不会变成“穿墙”。

### 0.2 非目标（本规格不规定）

- 归约（reduction）/ 合并（merge）引擎 —— 见 `multicast-reduction-router-spec.md`；
  本规格只要求两者能共享**同一个出端口仲裁器**（§9）。
- 目的端 fan-out 的“逐点单播”（multi-unicast）方案；
- 源端复制（source replication）、copy-leg 一类的多副本注入机制；
- 可靠传输 / 重传 / 端到端序号；
- 物理实现细节（工艺、时钟树、电源域）。

### 0.3 术语

| 术语 | 含义 |
|---|---|
| flit | 链路传输单位，宽度 `FLIT_W`（含头字段；本文只关心“一拍一个”） |
| packet | 一个多 flit 消息；`L` = 该包的 flit 数（`1 ≤ L ≤ L_MAX`） |
| 分支 branch | 该包的一个输出去向；`B` = 分支数（`1 ≤ B ≤ B_MAX`）；分支 0 = 主分支 |
| fork buffer | 路由器内共享的“一份载荷、多份引用”的缓冲 |
| owed_mask | 每个 buffer 项上的位向量：还欠该 flit 的分支集合 |
| 准入 admission | 头 flit 到达时对整包做一次性资源预留（成功/失败二值） |
| LOCAL 分支 | 出端口为本路由器本地端口的分支（典型用途：旁路采样/监控副本） |
| 统一仲裁 | 普通（crossbar）流量、组播分支、归约结果共享同一个出端口的授予逻辑 |

---

## 1. 功能需求（可测试条目）

| 编号 | 需求 | 验收方式 |
|---|---|---|
| FR-1 | 头 flit 到达时，若该包携带扇出描述（`B ≥ 2` 或 `B = 1` 且显式要求走引擎），引擎对整包做原子准入 | 准入失败后 `used/reserved/active_*` 与尝试前完全一致 |
| FR-2 | 准入成功后，包的每一个 flit（含头、尾）按到达顺序写入 fork buffer；每写入一个 flit 立即给上游回一个信用，尾 flit 回“空闲”信用 | 上游 VC 计数守恒；上游在 B 条分支都发完之前早已释放 |
| FR-3 | 每个分支按 flit 顺序发送，读指针单调递增；分支之间无锁步、无顺序要求 | 分支读指针可任意超前/滞后，但都 `≤ arrived` |
| FR-4 | 每个分支在自己的第一个 flit 发送时独占分配一个出口 VC（同 vnet），后续 flit 只在该 VC 有信用时发送 | 同一包的两个分支永不复用同一出口 VC |
| FR-5 | 一个 flit 被全部分支发送后，其 buffer 项才释放；一个包的全部分支都发完尾 flit（或被放弃）后，包上下文与流配额才释放 | 释放后 `used/reserved` 归零，无泄漏（§11 断言） |
| FR-6 | 只有真正占用了出端口的“授予→发送”才能推进读指针/清 owed 位/扣信用；任何被拒绝的授予不改变状态 | 注入“授予但无法发送”的故障激励，状态不变 |
| FR-7 | 每个输出端口每拍最多发送 1 个 flit（普通/组播/归约三类共享） | 端口计数器严格 ≤ 1/拍 |
| FR-8 | flit 落入 buffer 后须经过与普通输入流水相同的延迟 `PIPE_DELAY` 拍才可被分支读出 | 单包最短居留时间 ≥ `PIPE_DELAY + 1`（不含仲裁） |
| FR-9 | LOCAL 分支在**尚未发出任何 flit** 且阻塞超过 `LOCAL_ABANDON_CYCLES`（>0 时）可被放弃（丢弃其剩余引用并计数）；一旦该分支已占用出口 VC，**永不**放弃 | 放弃后包仍能正常完成；已占 VC 的分支等待不放弃 |
| FR-10 | 引擎可被完全裁剪（`ENABLE=0`）：此时端口行为与不含本引擎的路由器逐拍一致 | 关引擎与基线二进制的包级 trace 完全一致 |
| FR-11 | 引擎的所有内部状态必须能通过只读端口观测（§14），且不影响时序 | 计数器改动不改变 makespan |

---

## 2. 参数与容量

| 参数 | 含义 | 典型值 | 约束 |
|---|---|---|---|
| `FLIT_W` | 数据通路宽度（bit） | 256 / 512 / 1024 | 与路由器链路宽度相同 |
| `CAP` | fork buffer 项数（= 可驻留的 flit 总数） | 64 | `CAP ≥ 3 × L_MAX`（§12.2） |
| `L_MAX` | 单包最大 flit 数（含头/尾） | 16（硬上限可设 32） | `L_MAX ≤ CAP/3`（§12.2） |
| `B_MAX` | 分支槽**全局总数**（§5.3，所有驻留包共享；gem5 的
  `multicast_max_branches` 即此语义，不是每包上限） | 32 | `B_MAX ≥ (CAP/L_MAX) × (b_pkt + 1)`，见 §12.2 |
| `P_MAX` | 同时在引擎内的包上下文数 | 32 | ≥ 峰值并发扇出包数 |
| `F_MAX` | 同时活跃的流（flow）数 | 16 | — |
| `FLOW_QUOTA` | 单个流的 buffer 配额（项） | 0（= 不限制） | `≤ CAP` |
| `OUTSTANDING_MAX` | 单包预留上限（`L×B`） | 0（= 不限制） | 0 或 `≥ L_MAX×B_MAX` 才有意义 |
| `PIPE_DELAY` | 落盘到可读的拍数 | `router_pipe_stages − 1`（常 1~2） | ≥ 0 |
| `R_PORTS` | fork buffer 读端口数 | 见 §5.4（推荐 1~4） | ≥ 1 |
| `LOCAL_ABANDON_CYCLES` | LOCAL 分支放弃阈值 | 0（不放弃） | 0 或数百拍 |
| `ADMISSION` | 准入策略 | `full_packet`（本规格唯一实现） | — |

**容量语义（关键）**：包的预留量是 `L` 项，**与分支数 B 无关**——这正是“只存一份”。
`OUTSTANDING_MAX` 若启用，按 `L×B` 计（它约束的是“发送工作量”，不是缓冲占用）。

> 表中 `L_MAX=16` 是**推荐值**（`CAP=128` 时留 8× 余量）。gem5 参考实现的
> 默认参数现为 `CAP=128, B_MAX=32, L_MAX=32`（4 个满长包可驻留）；旧的
> `CAP=64, B_MAX=8` 在高密度扇出下会卡死输入端口，详见 §12.2。

参考算例（4 方向 + 1 本地端口，`FLIT_W=1024`，`CAP=64`，`L_MAX=16`）：
载荷阵列 64×1024 bit = 8 KiB；`owed_mask` 64×8 bit = 512 bit 触发器。

---

## 3. 外部接口

### 3.1 上游（输入链路）侧

| 信号 | 方向 | 宽度 | 说明 |
|---|---|---|---|
| `in_valid` | in | 1 | 链路头 flit 可用（其余 flit 按链路本身节奏到达） |
| `in_flit` | in | `FLIT_W` | flit 内容（含头字段，本规格不解释其语义） |
| `in_vc` | in | `log2(VCS)` | 所属输入 VC |
| `in_type` | in | 2 | `HEAD / BODY / TAIL / HEAD_TAIL` |
| `fork_valid` | in | 1 | 该头 flit 携带扇出描述（或由查找端口给出，见 §3.3） |
| `fork_desc` | in | — | `B` 条分支描述，见 §7.1 |
| `admit` | out | 1 | 本拍接受该头 flit（= 消耗 flit + 回一个上游信用） |
| `hold` | out | 1 | 本拍拒绝（flit 留在链路上，**不回信用**），下拍重试 |
| `credit_out` | out | 2 | 每消耗一个 flit：`BODY/HEAD`→+1；`TAIL/HEAD_TAIL`→+1 且置“VC 空闲” |

### 3.2 下游（输出端口）侧（每个输出端口一套）

| 信号 | 方向 | 宽度 | 说明 |
|---|---|---|---|
| `out_req_valid` | out | 1 | 引擎有可发的分支 flit，参与统一仲裁 |
| `out_req_ctx` | out | — | 分支句柄（packet 索引 + 分支索引）与 flit 索引 |
| `out_req_vc` | out/bidir | `log2(VCS)` | 尚未分配时为“无效”；仲裁可代分配 |
| `out_grant` | in | 1 | 仲裁器授予本拍该端口的发送权 |
| `out_flit` | out | `FLIT_W` | 被授予后送出的 flit（副本） |
| `out_vc_free` | in | 1 (每 VC) | 该 vnet 有可分配的出口 VC |
| `out_credit` | in | 1 (每 VC) | 该出口 VC 有下游缓冲空间 |
| `out_vc_alloc` | out | 1 | 本拍占用该出口 VC（HEAD） |
| `out_credit_dec` | out | 1 | 本拍消耗一个下游信用 |

时序约定：**授予、发送、提交在同一拍完成**（§10.2 给出流水化替代方案）。

### 3.3 扇出描述的来源（二选一，实现必须声明选哪种）

- **A：带内（推荐）**。头 flit 的头部字段携带分支集（`B`、每条分支的出口端口/
  目的端口标识/vnet/是否 LOCAL）。优点：与拓扑无关、无需集中配置；代价：
  头 flit 变宽（`B_MAX × DESC_W`，可分段跨拍传输）。
- **B：查表**。头 flit 只带一个 `flow_id`/`descriptor_id`，引擎查本地
  fan-out 表。适用于“扇出集合在路由器配置期已知”的部署；需要一致性维护
  （配置写 vs 在飞包）。

不论哪种来源，都要求：**同一包的所有分支长度相同**（共享一份载荷的必然结果），
长度不符是致命配置错误（§11 断言 A7）。

---

## 4. 微架构

```
                 ┌────────────────────────────── 路由器 ──────────────────────────────┐
  in_link[0] ──▶ │ 输入处理单元                                        │
                 │  · peek（不弹出）                                    │
                 │  · 每 VC 流上下文: {pkt_id, L, 已收 flit 数}          │
  in_link[P-1] ─▶│  · 头 flit 触发准入判定                              │
                 └───────────┬───────────────────────────┬──────────────┘
                             │ 准入请求(L,B,flow)          │ 落盘(1 flit/拍/端口)
                             ▼                           ▼
                   ┌──────────────────┐      ┌──────────────────────────────────────┐
                   │ 准入控制          │      │ 共享 fork buffer  CAP × FLIT_W       │
                   │ · 原子预留        │      │ owed_mask[CAP][B_MAX]                │
                   │ · 分配 pkt/branch │      │ ready_delta[CAP]（可读时刻）         │
                   │ · 失败码输出      │      └──────────────┬───────────────────────┘
                   └────────┬─────────┘                     │ 读（每分支独立读指针）
                            │ pkt 上下文                      ▼
                            ▼                     ┌─────────────────────────┐
                   ┌──────────────────┐           │ 分支表 B_MAX            │
                   │ Packet 表 P_MAX   │◀─────────▶│ · 读指针/状态/出口 VC    │
                   │ Flow 表 F_MAX     │           │ · 调度（每端口 RR）      │
                   └──────────────────┘           └───────────┬─────────────┘
                                                              │ 请求/授予/提交
                                              ┌───────────────▼──────────────┐
                                              │ 统一出端口仲裁（普通/组播/归约）│
                                              └───────────────┬──────────────┘
                                                              │ internal slot
                                                              ▼
                                                        输出单元 → out_link
```

模块划分（RTL 上建议保持这 6 个块边界，便于裁剪与验证）：

| 模块 | 职责 |
|---|---|
| `adm` | 头 flit 的准入判定：原子检查 + 预留 + 失败码 |
| `buf` | 载荷阵列、`owed_mask`、`ready_delta`、自由项管理 |
| `pkt` | 包上下文表、流配额记账 |
| `br` | 分支表、读指针、VC/信用资格判定、放弃计时 |
| `sched` | 每输出端口的候选枚举与轮转，向统一仲裁提交请求，执行 `commit` |
| `obs` | 只读计数器/水位（§14） |

---

## 5. 表结构

### 5.1 fork buffer 项（`CAP` 项）

| 字段 | 宽度 | 说明 |
|---|---|---|
| `valid` | 1 | 项被占用 |
| `data` | `FLIT_W` | 载荷（可放 SRAM） |
| `pkt` | `log2(P_MAX)` | 所属包 |
| `flit_idx` | `log2(L_MAX)` | 该 flit 在包内的序号 |
| `owed_mask` | `B_MAX` | 仍欠该 flit 的分支集合（0 ⇒ 可释放） |
| `ready_delta` | 4 | 还有几拍才可读（§7.3） |

### 5.2 Packet 上下文（`P_MAX` 项）

| 字段 | 宽度 | 说明 |
|---|---|---|
| `valid`, `flow` | 1, `log2(F_MAX)` | — |
| `len` | `log2(L_MAX+1)` | 包长 `L` |
| `arrived` | `log2(L_MAX+1)` | 已落盘 flit 数（= 写指针） |
| `reserved` | `log2(L_MAX+1)` | 已预留未落盘的项数 |
| `branches` | `log2(B_MAX+1)` | 分支数 |
| `inport`, `vc` | `log2(P)`, `log2(VCS)` | 来源（用于统计/诊断） |
| `live_branches` | `log2(B_MAX+1)` | 尚未发完尾且未放弃的分支数（写时算 owed） |

### 5.3 分支（全局 `B_MAX` 槽，不分包）

| 字段 | 宽度 | 说明 |
|---|---|---|
| `valid`, `pkt`, `branch_id` | 1 + `log2(P_MAX)` + `log2(B_MAX)` | — |
| `outport` | `log2(PORTS)` | 配置端口；`LOCAL` 时由路由查找解析 |
| `resolved_port` | `log2(PORTS)+1` | 解析结果缓存 |
| `vnet` | `log2(NUM_VNET)` | 与包一致 |
| `dest` | 拓扑相关 | 目的端口/目的路由器标识（转发时写入 flit 头） |
| `out_vc` | `log2(VCS)+1` | 已分配 VC，或“未分配” |
| `read_idx` | `log2(L_MAX+1)` | 本分支下一个要发的 flit |
| `state` | 3 | §6.2 |
| `is_local`, `head_sent`, `tail_sent` | 1×3 | — |
| `blocked` | `log2(LOCAL_ABANDON_CYCLES+1)` | 连续阻塞拍数（仅 LOCAL 分支使用） |

> **槽位分配**：用自由位图/自由链，不做“搬运压缩”。软件模型里会把分支表
> 压缩成连续数组（便于轮转），硬件上不要这么做：压缩会打乱正在进行的
> 索引。轮转指针遇到无效槽直接跳过即可。

### 5.4 读端口预算

一个包的所有分支**可能在同一拍一起读不同的 flit**（甚至读同一个 flit）。
每拍最大同时读请求数 = 本拍成功发送的分支数，上界为 `PORTS`。

三种实现取舍：

| 方案 | 读端口 | 代价 | 影响 |
|---|---|---|---|
| 单读端口 + 仲裁 | 1 | 最小 | 每拍全局只能发出 1 个分支 flit → 极端情况下吞吐降到 1 flit/拍（与普通路径竞争更激烈） |
| 每端口一个读端口 | `PORTS` | 中 | 每个输出端口可独立 1 flit/拍（推荐默认） |
| 每分支一个读端口 | `B_MAX` | 最大 | 只有同分支并行时才有意义，通常不必 |

同拍读同一 `pkt`+`flit_idx` 时，数据可广播，只有 `owed_mask` 位清零是每分支一位
（§8），不构成写冲突。

### 5.5 每输入 VC 的流上下文

| 字段 | 说明 |
|---|---|
| `pkt_id` | 已准入的包（`−1` = 无），用于后续 flit 落盘时寻址 |
| `tid` | 流/跟踪标识（若使用查表式描述） |
| `count` | 该包已落盘 flit 数（尾 flit 时用于一致性检查） |
| `pend_desc` | 仅“待准入”时有效：本端口缓存的分支描述（每输入端口 1 份即可，**不必**每 VC 一份——同一拍一个输入端口只有一个头 flit 候选） |

---

## 6. 状态机

### 6.1 包

```
FREE ──admit(ok)──▶ RESERVED ──first flit stored──▶ STREAMING
                                                      │ tail stored
                                                      ▼
                                                  DRAINING ──all branches done──▶ FREE
```

| 状态 | 允许的动作 |
|---|---|
| `RESERVED` | 只接受本包的 flit 落盘（写指针 = 0）；已有分支可开始发（若已可读） |
| `STREAMING` | 落盘 + 分支发送并行 |
| `DRAINING` | 不再落盘；只剩分支发送；尾分支完成即释放 |

### 6.2 分支

```
IDLE ──(pkt 有效)──▶ WAIT_FLIT ──read_idx < arrived 且 staging 结束──▶ READY
                        ▲                                              │
                        │                                   ┌──────────┴──────────┐
                        │                                   │ 无出口 VC            │ 有 VC 无信用
                        │                                   ▼                     ▼
                        │                               WAIT_VC              WAIT_CREDIT
                        │                                   │(LOCAL 且超时)        │
                        │                                   ▼                     │
                        │                              ABANDONED ◀───────────────┘
                        │                                                    信用就绪
                        │                                                       ▼
                        └──────── read_idx++ (未到尾) ◀────────────────────── SEND
                                                                              │ 尾 flit
                                                                              ▼
                                                                           DONE
```

- `WAIT_FLIT`/`READY` 每拍都可能转 `WAIT_VC`/`WAIT_CREDIT`（VC/信用是外部条件）。
- `SEND` 是**组合**的一步：仲裁授予 + 检查 VC/信用 + 输出 flit + 清 owed 位 +
  推进 `read_idx`；若检查失败则不发生（见 §10.2）。
- `ABANDONED` 只允许从 `WAIT_VC`（且 `read_idx == 0`、`out_vc` 未分配）进入。

### 6.3 放弃（ABANDON）排空子状态

放弃一个 LOCAL 分支时，要把该分支在**已落盘** flit 上的 owed 位全部清掉，
每拍清一个 flit（`abandon_idx` 计数器），最多 `L` 拍。这段时间分支槽保持占用、
`tail_sent` 已置位。若 `owed_mask` 因此归零，对应 buffer 项立即释放。
**未落盘**的 flit 用 `live_branches` 在写入时扣除（写入时该分支已不在 live 集合，
所以不会给它记 owed 位）。

---

## 7. 时序规则

### 7.1 头 flit 与扇出描述

```
on_head(in_vc, in_flit, fork_valid):
    desc = fork_valid ? parse(in_flit.fork) : lookup(in_flit.flow_id)
    if desc.branch_count < 1 or desc.len mismatch: raise A7
    res = adm.try(flow=in_flit.src_flow, L=desc.len, B=desc.branch_count, ...)
    if res != OK:
        hold(in_vc); retry_next_cycle()      # 不回信用，flit 留在链路
    else:
        br.install(desc)                     # B 条分支槽
        pkt.write_ptr = 0
        consume(in_flit); credit_out(+1)     # HEAD 也是一个 flit
        buf.store(pkt, flit_idx=0)
```

- 准入**每输入端口每拍最多 1 次**（一个端口一拍只有一个头候选）。
- `parse/lookup` 的结果在失败重试时可复用（放在 `pend_desc`），因此查找/解析
  每包只做一次；这不影响正确性，只是避免重复开销。

### 7.2 落盘

```
on_flit(in_vc, f):                       # 已准入包的后续 flit
    slot = buf.free_slot()
    buf.write(slot, data=f, pkt, flit_idx=pkt.arrived,
              owed_mask=live_branches(pkt),
              ready_delta=PIPE_DELAY)
    pkt.arrived++ ; pkt.reserved--
    consume(f); credit_out(type==TAIL ? free : +1)
```

- 每输入端口每拍最多写入 1 个 flit（链路本来就是这个节奏）。
- 多输入端口同拍写入 → `buf` 的写端口数 ≥ 活跃输入端口数（通常每个输入端口
  各有自己的入口寄存器，写入可串行化到 1/拍；否则需多写口 SRAM）。

### 7.3 可读时刻（不绕过流水）

`ready_delta` 每拍减 1（饱和到 0）；`ready_delta == 0` 且 `flit_idx < arrived`
且该项有效 ⇒ 可读。等价表述：写入拍 `T` 的 flit 最早在 `T + PIPE_DELAY` 拍可读。

> 这条规则的意义：在参考实现里，普通路径会把 flit 在输入 VC 里停放
> `pipe_stages−1` 拍后再进入交叉开关；若 fork buffer 立刻可读，引擎就成了
> “少走一级流水”的捷径，会把测量结果整体拉快（曾实测到 3~4% 的虚高）。

### 7.4 分支发送（每端口每拍最多 1 个）

```
for port in 0..PORTS-1:                        # 每拍、每端口
    if arb.grant(port, kind=mcast):
        ctx = rr_next_ready(port)               # 跳过无效/未就绪
        if ctx != none:
            br = ctx
            if br.out_vc == INVALID:
                if not out_vc_free(br.vnet): stall(VC_WAIT); continue
                br.out_vc = alloc_vc(br.vnet); vc_alloc(br.out_vc)   # HEAD
            elif not out_credit(br.out_vc):
                stall(CREDIT_WAIT); continue
            f = buf.read(slot_of(br.pkt, br.read_idx))                 # 数据
            nf = clone(f); nf.route = br.route; nf.vc = br.out_vc
            nf.state = ST; emit(nf, port)                              # 真正发送
            buf.clear_owed(slot, br.branch_id)                         # §8
            credit_dec(br.out_vc)
            br.read_idx++ ; br.blocked = 0
            if br.read_idx == L: br.tail_sent = 1
            if all_tail_sent(br.pkt): pkt.release(); flow_release()
```

- 分支的“就绪”完全由自身 `read_idx / out_vc / credit` 决定，不引用其它分支。
- 尾 flit 发出后该出口 VC 仍由**下游的空闲信号**回收（本端只把状态置为
  “已发尾”，不得自行释放 VC）。

### 7.5 释放

```
pkt.release():
    assert all buffer entries of pkt are invalid      # owed_mask 全清且已释放
    assert pkt.reserved == 0                          # 未落盘的预留已归还
    flow[pkt.flow].used -= pkt.len ; packets--
    if flow.packets == 0: flow.free_slot()
    pkt.valid = 0
```

---

## 8. 引用计数 / owed 位的实现

软件参考实现用整数 `ref_count`（写入时 = 尚存分支数，发送一次减一）。
RTL 推荐用**按分支一位**的 `owed_mask`：

- 写入：`owed_mask = live_mask(pkt)`（每个尚未发尾、未放弃的分支占一位）；
- 发送分支 `b` 的第 `i` 个 flit：`owed_mask[i] &= ~(1 << b)`；
- 项释放：`owed_mask == 0`；
- 放弃分支 `b`：对已落盘的每个 flit 清 `1<<b`。

优点：

1. **无读改写**：每个分支只写自己那一位，天然支持同拍多个分支（不同端口）
   同时对同一 flit 清零；整数计数器在同等条件下需要多写口 RMW 或额外
   串行化（软件参考实现依赖顺序求值，这在其语义上是“同拍多次递减”，
   硬件必须显式处理）。
2. 断言更直接：`owed_mask != 0` ⇒ 项必须有效；任意分支位在 `tail_sent`
   之后必须已清零（§11 A4/A5）。
3. 位宽 `B_MAX ≤ 32` 时成本可忽略（`CAP=64, B_MAX=8` → 512 bit）。

---

## 9. 与统一出端口仲裁的接口

引擎不是一个旁路通道：它和普通流量、归约结果**共用**同一个出端口的一拍。
仲裁器按类轮转，每端口每拍至多授予一次：

| 优先级顺序 | 说明 |
|---|---|
| `round = rr[port] % 3` | 0：普通类优先；1：组播优先；2：归约优先 |
| 内部类优先时 | 先试两个内部类（互相同轮转），成功则本拍普通类不得发送 |
| 普通类优先时 | 普通类最多 1 次授予尝试；若未真正发送，再给内部类一次机会 |

引擎侧接口只有三个动作：

1. `req(port)`：枚举**该端口的**就绪分支（跳过未就绪者），最多给 1 个候选；
2. `grant`：仲裁器本拍选它；
3. `commit`：真正发送（§7.4）。返回“无法发送”时仲裁器不得计为成功授予，
   且引擎状态不得有任何推进。

被授予后的 flit 先进入**每输出端口一个 internal slot**（与普通 flit 的
switch buffer 并列），下一拍再进输出单元；这保证内部类不会在一个端口上
“抢到两拍”。

**公平性要求（须显式核对，勿假设“1/(k+1)”）**：轮转指针必须每端口独立、每拍前进。
按上表的精确语义，若三类的轮转相位固定为 0/1/2，则当“归约类不存在、普通类与
组播类都满载”时：相位 0 普通类先手（普通类发）、相位 1 组播先手（组播发）、
相位 2 归约缺席→组播先手（组播发），实际份额是 **普通 1/3、组播 2/3**。

因此实现必须**明确**二选一：

- 接受上述非对称份额（简单、无额外状态），并在文档中写明（本规格的参考实现
  就是这种：缺席类会让“次优先类”多拿一拍）；或
- 改成**只在有请求的类之间轮转**（每拍先选出“有候选的类集合”，再在其间轮转），
  这样满载时各类份额才是真正的 1/k。

若某端口只有组播流量，它可以使用 100% 端口带宽。

**VC 约束**：同一包的两个分支不得共用出口 VC（否则两分支争同一 VC 的信用，
形成互相等待）。由此推论：若某 vnet 同时承载“fork”和“直行”流量，该 vnet
至少要有 2 个 VC（实测 1 个 VC 时，高密度扇出会死锁）。

---

## 10. 关键机制说明

### 10.1 为什么必须整包原子准入

若按 flit 逐级准入（先收几个 flit，发现容量不够再拒绝），会出现两种不可接受
的情况：上游已经交出了 flit（信用已回），但包无法完成 → 半包状态永远挂着；
或者为了拒绝对已在链路上的 body flit 做特殊丢弃 → 破坏“不丢 flit”的链路契约。
整包预留把问题前移到头 flit：一次判定，成功或“什么都没发生”。

### 10.2 授予 ≠ 发送 ≠ 提交（硬件两种实现）

- **方案 A（推荐，组合提交）**：授予当拍就检查 VC/信用并完成发送；
  失败则该拍没有发送，仲裁器换下一个候选。VC/信用检查与授予在同一拍，
  不存在“授予后失败但状态已改”的窗口。
- **方案 B（流水化）**：把候选枚举、授予、发送拆成两拍。此时必须保证：
  在授予拍**预留**出口 VC 与一个下游信用（reserve），发送拍只做“使用预留”。
  否则第二拍可能发现信用已被别的类用掉，造成“授予了却没发出去”，
  而公平性/超时逻辑又按“已授予”计，最终把端口饿死。

### 10.3 已占用出口 VC 的分支为什么永不放弃

出口 VC 在下游一侧只在收到尾 flit 的空闲信号后才会被释放。若本端中途放弃
并私自把 VC 标为可分配，下游仍认为该 VC 属于旧包：新包会拿到一个“对方
状态仍被占用”的 VC，导致错包/死锁；若本端干脆不释放，则 VC 泄漏。
因此放弃策略只允许作用于“尚未发出任何 flit、也未占用 VC”的 LOCAL 分支。
其代价由 `LOCAL_ABANDON_CYCLES` 控制，默认 0（永不放弃，即无损）。

### 10.4 为什么 LOCAL 分支要优先考虑

LOCAL 分支（旁路采样副本）去往本地端口，路径短但端口窄；若它被普通流量
长期压住，会占着分支槽（进而占 owed 位），把 fork buffer 的有效容量拖低。
推荐：同一包的 LOCAL 分支排在分支枚举的前面（或在同端口内给它更高轮转
优先级），让它在拥塞早期就发出去；同时保留放弃阈值作为最后的兜底。

---

## 11. 不变量与断言（建议 always-on，或至少验证期打开）

| 编号 | 断言 |
|---|---|
| A1 | `used + reserved ≤ CAP`（每拍） |
| A2 | 任一项 `valid=0` ⇒ `owed_mask=0` 且 `data` 可回收 |
| A3 | 任一项 `valid=1` ⇒ `0 ≤ flit_idx < len(pkt)` 且 `owed_mask ≠ 0` |
| A4 | 分支 `tail_sent=1` ⇒ 该分支在所有仍有效的项上的位已清零 |
| A5 | 对该分支 `b`：若 `tail_sent(b)=0`、未放弃，且 `flit_idx ≥ read_idx(b)` ⇒ 项上第 `b` 位必须为 1（已发过的 flit 位必须为 0） |
| A6 | 分支 `read_idx ≤ pkt.arrived`（永不超读） |
| A7 | 同包所有分支的 `len` 相同；`1 ≤ L ≤ L_MAX`；`1 ≤ B ≤ B_MAX` |
| A8 | 包释放时：该包所有项已无效、`reserved==0`、flow 配额已归还 |
| A9 | 每输出端口每拍至多 1 个 flit 离开（含普通/内部所有类） |
| A10 | 准入失败不改变任何状态（对 `adm` 的输入做“失败注入”检查） |
| A11 | 放弃只发生在 `out_vc == INVALID && read_idx == 0` |
| A12 | 流配额的 `used` 始终等于该流在 buffer 中的项的计数之和 |

---

## 12. 死锁 / 活锁 与参数尺寸

### 12.1 依赖方向

引擎本身不引入新的依赖环，但会放大“端口级”资源竞争。必须保持：

1. **分支只在出端口上排队**，不建立“分支 A 等分支 B 的 buffer”这种反向依赖；
2. **上游释放与分支进度解耦**（§7.2），所以 fork 不会把上游拖入下游的等待环；
3. **vnet 依赖单调**：请求 vnet 只能依赖响应 vnet，不允许反向（与是否有
   fork 无关）；
4. 若一个 vnet 内同时存在 fork 与直行流：`VC ≥ 2`（§9）。

### 12.2 容量与长度的尺寸规则（来自实测的教训）

整包原子预留下，一个长度 `L` 的包占用 `L` 项。因此一个输入端口上能同时
“卡住”的最大包数 ≈ `CAP / L`。

实测现象（高密度扇出流量，`CAP=64`，`L` 最大 32 即 23~30 flit 的组播包）：
只有 2 个这样的包能驻留（`2×30 = 60 ≤ 64`），当第三个同尺寸包的头到达时
准入被永久拒绝，而这个包的头又占着输入 VC → 该端口彻底 HOL 卡死，
任何 VC 数/超时策略都无法恢复（因为缓冲占用不会自己下降：它的三个
占用者都在等**别的**端口的下游信用）。

把组播包长上限降到 16 flit（`CAP/L = 4` 个驻留）后，同一流量、同一路由配置
不再卡死，且 makespan 与“不限制长度”的结果几乎一致（限制只在
`CAP/L < 3` 时才真正伤害性能）。

**尺寸规则**：

- `CAP ≥ 3 × L_MAX`（推荐 4×）；
- 或等价地，把扇出包的长度上限压到 `CAP/4` 以下；
- `L_MAX` 不要只按带宽取大：长度上限是**准入失败概率**的放大器；
- 若某个输入端口可能连续到达多个大包，`CAP` 还要覆盖“该端口的在飞包数 × L”；
- **分支槽也要按驻留包数定尺寸**：分支表是全表共享的（§5.3），必须满足
  `B_MAX ≥ (CAP/L_MAX) × (b_pkt + 1)`（`b_pkt` = 每包网络分支数,+1 为 LOCAL
  tap 分支）。gem5 参考实现曾默认 8,而 `CAP=64/L_MAX=16` 下 4 个驻留包
  × (3+1) = 16 分支需求,8 必然先于 CAP 成为 binder;高密度窗口
  (s32-layer-b)冻结点处单路由需求实测达 18。已把默认提高到
  `CAP=128, B_MAX=32`(2025-11-20,证据:trace-replay-spec §11.8)。

**注意（尺寸规则不是活锁证明）**：按 `CAP/L_MAX` 只解决 buffer 侧的驻留数；
出口 VC 数与下游信用是**另外两组**有限资源。实测中有一档配置（更极端的密度、
以及额外的 LOCAL 分支占着 owed 位）即使 `CAP/L_MAX = 4` 仍会在某一个输入端口上
卡死。因此上线前必须做两个压测：(a) 目标流量下 `multicast_admission_failures /
admission_stall_cycles` 是否单调回落（而不是线性增长）；(b) 在“出口 VC 全占、
下游信用枯竭”的最坏激励下，所有已准入包都能完成。若任一不满足，优先降低
`L_MAX`（或给“每输入端口同时驻留的扇出包数”加限），不要把 `CAP` 无限加大。

### 12.3 活锁

轮转（每端口每类）保证任何单一分支不会永久饿死；LOCAL 分支的放弃阈值
保证“慢端口上的旁路副本”不会永久占着 buffer 引用。这两条一起排除了
“分支永远轮不到”和“buffer 被永不发送的引用锁死”两种活锁。

### 12.4 无 join 的“每分支私有 FIFO”模式（gem5 `private`）

§8 的 owed 位/引用计数把“一个 flit 的缓冲项”的释放变成 **join**：一项要等
**所有**分支都发过它才回收。普通 NoC 缓冲没有 join，flit 的依赖是一条简单
路径，XY + dateline 的 CDG 无环证明足够；而 join 的释放依赖是**超边**，
超边能构出简单路径构不出的环——这正是 §3 的信道排序管不住 fork 驻留的原因。

**替代方案**：每个分支各持一个私有 FIFO（`McBranchState::fifo`，槽位来自
与 fork buffer 同一块物理存储），flit 到达时按活分支各复制一份。于是：

* 一个 flit 的存储只在**该分支自己**发送时回收，不再有任何跨分支的释放依赖；
* 新引入的等待边只有一条：分支 FIFO 满时到达 flit 停在输入 VC（不还信用）。
  当 `S ≥ L` 时这条边**不存在**（整包总能装进 FIFO），所有等待都退化为
  普通信道等待，直接由 CDG 覆盖；
* 准入退化为“记账”：一次性预留 `B × min(L, S)` 项（`ForkBufferTable::
  admitUnits`），此后不再做逐 flit 引用计数（`m_used` 恒为 0，整笔在
  `releasePacket` 归还）。

**代价**：缓冲占用 `L × B`（共享方案是 `L`），`B` 越大越贵；共享 buffer 的
`multicast_buffer_read_ports=1` 读口瓶颈随之消失。

**实测包线**（`vcs_per_vnet=1`、`CAP=128`、`B_MAX=32`、8 个 dense 窗口）：

| 分支 FIFO `S` | 结果 |
|---|---|
| `S=8 < L` | 1/8 完成（s4-layer-a 8 268 000），其余 7 个在 1.17M–10.9M tick 冻死 |
| `S=16 ≥ L_MAX` | 8/8 完成，A–F 全 PASS、逐链路 EXACT、无丢弃 |
| `S=0`（auto = `max_packet_flits`） | 8/8 完成，与上表逐位一致 |

（`vcs_per_vnet=2` 的对照：`S=0, CAP=128` 在 s32-layer-b 上冻死，见下段
容量标定；`CAP=384` 时 8 个窗口里 s32-layer-b 为 40 721 000。）

`S < L` 的冻死**不是**准入容量造成的：`CAP` 提到 512/4096 仍在同一 tick 冻死；
而 `--trace-tap-copy-mode=copybuf`（LOCAL 副本不再走 fork 分支）下 `S=8` 能完成，
说明该环与 LOCAL 分支有关。机制是：流式 FIFO 让“到达 flit 等**所有**分支 FIFO
都有空位”重新变成一个**跨分支的合取等待**（只是从“整包”缩到“单 flit”），
在有 LOCAL 分支、单出口 VC 时闭合。**因此 `S ≥ max_packet_flits` 是私有模式的
正确性条件，不是性能调优项**（gem5 在 `S < max_packet_flits` 时告警）。

**尚未覆盖的剩余环**：准入本身仍是“整包预留、失败即拒绝”，拒绝时头 flit
留在链路上、不还信用。私有模式**没有**改变这条路径：在旧默认
（`B_MAX=8, CAP=64`）下 s32-layer-b 仍然冻死（私有 4 153 000 tick vs 共享
4 997 000，私有因预留更大而更早）。也就是说 join 的消除只解决了“**释放**
侧”的环，§12.2 的尺寸规则（以及未来获批的 drop/NACK/retry 这类**非阻塞
拒绝**）仍然必须满足。

**而且 `CAP` 必须按扇出重新标定**：私有模式每包预留 `L × B` 项，而共享
模式只占 `L`（引用计数按 flit 算）。沿用共享模式的 `CAP=128` 时，s32-layer-b
在 `vcs_per_vnet=2` 下直接冻死（4 997 000 tick，与 §12.2 描述的旧环同一点），
把 `CAP` 提到 256 后完成（42 318 000），`CAP=384` 完成在 40 721 000
（共享模式同窗口 40 975 000）；`CAP=192` 仍冻死（5 347 000）。即
`CAP_private ≈ CAP_shared × b_pkt`。

**结论**：① 消除了 join（释放侧的合取），但只要准入还会**阻塞式拒绝**，
环就能从“预留容量”这一侧重新闭合；真正构造性无死锁需要（a）`S ≥ L`、
（b）`CAP` 按 `L×B` 标定、且最好（c）把拒绝改成非阻塞（源端 NACK/重发，
属未批准类别 ③）。在此之前，私有模式只是“把环从 join 推到容量”，
不是无死锁证明。默认仍是 `shared`。

**gem5 映射**：`--multicast-fork-mode={shared,private}`、
`--multicast-branch-fifo-size=S`（0 = auto）、每路由计数
`multicast_fifo_full_stall_cycles`。`shared` 仍是默认，基线数字不变。

---

## 13. 性能模型

设某路由器一次扇出：包长 `L`，分支 `B`，各分支落在不同出端口上的个数为
`p_distinct`（`≤ min(B, PORTS)`）。

- **缓冲占用**：`L` 项（与 `B` 无关）——这是共享 fork buffer 的核心收益；
- **发送工作量**：`B × L` 个 flit；设 `B` 条分支按出端口分组，第 `i` 个端口分到
  `b_i` 条（`Σ b_i = B`），端口互不抢占时 makespan ≈ `L × max_i b_i`
  （同一端口上的多条分支只能串行，跨端口并行）；
- **端口竞争**：普通类与内部类满载时，组播单端口最多获得约 `1/(k+1)` 的
  端口带宽（k = 参与的类数）；
- **上游解耦**：上游释放时刻 ≈ `L × 上游 flit 到达间隔`，与 `B` 和下游
  信用无关；
- **LOCAL 分支**：额外 `L` 个 flit 走本地端口（若与普通注入共享端口，则
  直接竞争注入带宽）。

对比“逐 flit 复制”（每个分支各存一份、各占一份缓冲）：
缓冲占用 `L×B`、上游释放受最慢分支约束。共享 buffer 在 `B ≥ 2` 时
至少省 `L×(B−1)` 项缓冲，且把上游从“最慢分支”解耦。

---

## 14. 可观测性（只读，不影响时序）

| 计数器 | 含义 |
|---|---|
| `pkt_received / pkt_admitted / pkt_completed` | 准入侧计数（含失败尝试） |
| `admission_failures`（按失败码分桶） | 各资源的拒绝次数 |
| `admission_stall_cycles` | 候选端口因准入失败被回压的拍数 |
| `buf_stall_cycles` | `used+reserved ≥ CAP` 的拍数 |
| `buffer_high_watermark / buffer_occupancy_avg` | 水位统计 |
| `active_flows / active_packets / active_branches` | 快照 |
| `branch_flits_sent` | 分支实际发出的 flit 数 |
| `branch_vc_wait_cycles / branch_credit_stall_cycles` | 分支阻塞归因 |
| `local_branch_abandoned / local_flits_dropped` | 放弃路径 |
| `owed_clear_ops` | 位清零次数（用于核对 flit 计数 × 分支数） |
| `grant_without_send` | 授予后未发送的次数（应恒为 0，或仅出现在方案 B 的预留失败） |

---

## 15. 验证计划

| 层 | 用例 | 判据 |
|---|---|---|
| 单元（无时钟） | 准入失败矩阵（每个失败码各一次） | 失败码正确且状态不变 |
| 单元 | owed 位模型 vs 整数计数模型（随机序列） | 每项释放时刻完全一致 |
| 单元 | 放弃路径的“未落盘 flit”边界 | 无 owed 泄漏、无悬挂引用 |
| 集成（随机） | 随机拓扑/随机 `L,B`/随机信用延迟 10⁶ 包 | 无死锁、flit 守恒（进=出）、顺序保持 |
| 边界 | `L=1`（HEAD_TAIL）、`L=L_MAX`、`B=1`、`B=B_MAX`、`CAP` 满/空 | 行为与规格一致 |
| 压力 | `CAP` 长期接近饱和、下游信用枯竭、出口 VC 全占 | 只回压，不丢 flit |
| 压力 | 多输入端口同拍准入/落盘 | 无写冲突、无重复项 |
| 回归 | 与“逐 flit 复制”参考模型对照（同激励） | 每端口 flit 序列一致；makespan 差异只能来自仲裁策略 |
| 关引擎 | `ENABLE=0` | 与基线逐拍一致（包级 trace 二进制相同） |

---

## 16. 裁剪与推荐配置

| 场景 | 建议 |
|---|---|
| 只做单播，不需要扇出 | `ENABLE=0`，引擎不实例化（面积 0） |
| 小扇出（`B ≤ 4`）、包短 | `CAP=48, L_MAX=16, B_MAX=16, P_MAX=8, R_PORTS=PORT`（注意：`CAP/L_MAX` 仍需 ≥ 3） |
| 一般（推荐起点） | `CAP=128, L_MAX=16, B_MAX=32, P_MAX=32, F_MAX=16, R_PORTS=PORT` |
| 大包 + 大扇出 | `CAP=128~256, L_MAX=32, B_MAX=32`，并核对 `CAP ≥ 4×L_MAX` |
| 面积紧张 | `R_PORTS=1`（吞吐换面积），并接受全局每拍 1 分支 flit |
| 需要旁路采样 | 打开 LOCAL 分支；`LOCAL_ABANDON_CYCLES=0` 表示无损（推荐先测无损，再评估放弃） |

裁剪时保持接口不变（§3）：扇出描述来源、统一仲裁接口、只读计数器都保留，
只改参数与是否存在 LOCAL 分支。

---

## 附录 A：与软件参考实现（gem5 / Garnet）的对应关系（仅供参考）

| 本规格 | 参考实现中的名字 |
|---|---|
| `adm` + `CAP/L_MAX/B_MAX/P_MAX/F_MAX` | `ForkBufferTable` + `multicast_buffer_capacity / multicast_max_packet_flits / multicast_max_branches / multicast_max_packets / multicast_max_flows / multicast_flow_buffer_quota / multicast_max_outstanding_flits` |
| 失败码 | `McAdmitResult`（`BadPacketLength / NoBranch / NoEntries / NoPacketSlot / NoBranchSlot / NoFlowSlot / FlowQuota / TooManyOutstanding`） |
| `buf` + `owed_mask` | `MulticastUnit::m_slot_data` + `ForkBufferTable::Entry::ref_count`（整数，非位向量） |
| `ready_delta` | `McPacketState::flit_ready_cycle`（绝对拍号；软硬件等价写法为 delta 计数器） |
| `pkt` / `br` 表 | `McPacketState` / `McBranchState` / `m_branches`（软件会把分支压缩成连续数组） |
| `sched` | `MulticastUnit::collectRequests / commit` + `branchReady` |
| 统一仲裁 | `SwitchAllocator::grantInternal` + `InternalOutputRequest` + `CrossbarSwitch::update_sw_winner_internal`（每输出端口一个 internal slot） |
| 扇出描述来源 | 参考实现用 trace plan 查表（`TraceReplay::hook` → `MulticastRoute`），对应 §3.3 的“查表式” |
| `LOCAL` 分支 | `MulticastBranch::local`（tap 拷贝走 `deliverLocalTap`） |
| 计数器 | `multicast_*` 统计（`MulticastUnit::MCStats`） |
| 纯软件单测 | `tests/router_in_network/test_fork_buffer.cc` |

参考实现的已知硬件不友好之处（本规格已改）：

1. `ref_count` 为整数，同拍多个分支发同一 flit 时依赖顺序求值；RTL 用位掩码；
2. 分支表做“压缩（compact）”，会移动索引；RTL 用自由位图 + 跳过无效槽；
3. 准入查询/路由来自运行期计划表（`trace plan`），RTL 应改为带内描述或配置表（§3.3）；
4. `multicast_buffer_read_ports` 参数在软件里只是占位（v1 实际不限读端口），
   RTL 必须显式设定读端口数（§5.4）。

## 附录 B：为什么选“共享一份 + 多分支读指针”

| 方案 | 缓冲 | 上游释放 | 复制时机 | 主要缺点 |
|---|---|---|---|---|
| 源端多副本（multi-unicast） | 源端 `L×B` | 受最慢分支 | 源 | 源端注入带宽被放大 B 倍 |
| 逐 flit 复制（每个分支各存一份、共享引用计数的释放） | `L×B` | 受最慢分支（join） | 入口 | 缓冲放大 B 倍；多副本争同一输入带宽 |
| **每分支私有 FIFO（§12.4，gem5 `private`）** | `L×B` | 无 join：每分支自负盈亏 | 入口 | 缓冲放大 B 倍；要求 `S ≥ L`（否则流式等待重新变成合取） |
| **共享 fork buffer（本规格）** | `L` | 落盘即释放 | 出口 | 需多读端口 + owed 位；分支必须等长 |

共享方案把“复制”推迟到出端口，因此复制成本体现为**端口带宽 × 拍数**，
而不是**缓冲容量**；这正是“上游早释放、下游按分支节奏走”能够同时成立的
原因，也是需要把 `CAP` 与 `L_MAX` 按 §12.2 一起设计的根本原因。
