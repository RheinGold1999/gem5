# 在 gem5 Garnet 3.0 上模拟三通道 NoC — 设计文档

> **状态:草稿,供评审;未入库。** 本文档规定如何在 gem5 Garnet 3.0 中模拟
> [tssv-noc](https://github.com/TypeScriptSystemVerilog/tssv-noc) 的三通道
> (three-channel) NoC 设计,作为现有 gem5 trace replay(`trace-replay-spec-en.md`,
> PR #273)的扩展。它是 #100 `CORR-015`(dedicated channels 还是 virtual
> channels)与 #108 的决策输入,与 Python model(`tssv-noc/study/trace_noc/`)及
> `tssv-noc/doc/ideas/trace-driven-channels-vs-vcs.md` 的结果并列。
>
> 约定:"3ch" 指三通道设计;"VC" 指单通道 + virtual channels 的设计;一条 "leg"
> 指 trace 里的一条 packet。除非特别说明,cycle 均按 NoC clock cycle 计。
> 本文档在 tssv-noc 仓库之外,供 gem5 侧工作使用;若日后要放进 `tssv-noc/doc/`,
> 须按仓库语言政策改写为英文并走 issue 流程。

## 1. 目的与范围

**目的。** 把 AI 团队的 hop 级 NoC trace(`noc-trace-4x6-xy`,row-first 集)在
3ch fabric 的 gem5 cycle-accurate 模型上跑通,以:

1. 用独立的 cycle-accurate 仿真器交叉验证 Python model(`study/trace_noc`,
   config `3ch`)——VC 设计已有同样的交叉验证(trace-driven-channels-vs-vcs.md
   §4,5% 内一致),3ch 设计补上同样的检验。
2. 让 3ch 与 VC 的对比(#100 `CORR-015`、#108)有 gem5 数字,而不只是 model 数字。
3. 复现并量化设计所依赖的行为:channel 隔离、wormhole 连续性、以及
   `WIDE_DATA` 上被接受的 head-of-line(HOL)效应(NOC_REQ_006.1)。

**范围内。** fabric:单个 Garnet network 内三条互不共享的 channel(平行 link)、
dimension-ordered X-Y routing、每 (input port × channel) 4-flit FIFO、wormhole
switching、round-robin switch 仲裁。network interface 只以 replay 端点的形式出现,
采用团队约定的时序常数。`trace-replay-spec-en.md` 的 replay driver 全部复用,
变化的只有网络本身。

**范围外。** NIU 的 AXI 逻辑(tssv-noc 尚未开始)、fabric 内的 multicast taps
(replay 保持 copies 为 virtual,与现在一致)、fault tolerance、DIA 对角维度
(trace 是 4×6 X-Y)、异步 edge,以及 §8 记录之外的 valid/ready 与 credit
flow-control 差异等 RTL 精度问题。

## 2. 被模拟的设计

事实来源是 `doc/architecture/requirements-correlation.md`(§6.1,`NOC_REQ_006`、
`NOC_REQ_006.1`、`NOC_REQ_078`、`NOC_REQ_009.1`)加上 trace study 已使用的参数。
仿真必须保持的事实:

| 属性 | 取值 | 来源 |
|---|---|---|
| channel | `WIDE_DATA` 1024 b,`RD_REQ` 67 b,`WR_RSP` 32 b | NOC_REQ_078 |
| 角色分配 | AW+W 与 R 走 `WIDE_DATA`;AR 走 `RD_REQ`;B 走 `WR_RSP` | NOC_REQ_006 |
| `WIDE_DATA` HOL | AW+W 与 R 共享 channel,内部不隔离;写 burst 造成 R 的暂时性 HOL,被接受(是 latency/fairness 问题,不是 deadlock) | NOC_REQ_006.1 |
| fabric 独立性 | 三条 channel 不共享任何 wire、buffer 或 arbiter | NOC_REQ_078 |
| topology | 4×6 mesh,dimension-ordered X-Y routing | CORR-003 |
| input 缓冲 | 每 (input port × channel) 一个 FIFO,4 flits(8 作敏感性) | Python model,`net.py` |
| switching | wormhole:head flit 建立路径,body/tail 跟随,同一 input 上不同 packet 的 flit 不交错 | noc-node-spec |
| 仲裁 | 每 output port round-robin | ControlUnit |
| router 延迟 | 每 hop 3 cycles | CORR-003.3 |
| edge 延迟 | 1 级 pipeline(2 作敏感性) | Python model |
| NI 穿越 | 每向 2 cycles | OP-009.1(#254 Q1) |
| packet 尺寸 | 每 packet 一个 header flit;gem5 只按 payload 计 flit 数(header 搭第一 flit)——model 的 `--hdr 1` 与 gem5 约定必须对齐后才能交叉比较 | §4 交叉验证注 |

## 3. 建模方案:单 network + 3 vnets + 平行 link

### 3.1 不能直接用 3 个 vnet

Garnet 的 vnet 是逻辑流量类别:**默认所有 vnet 共享全部 link、共享 switch
allocation**。vnet 之间的隔离只在 buffer 层(每个 VC 属于且仅属于一个 vnet)。
所以"一个标准 mesh、3 vnets、每 vnet 1 个 VC"建模出来的是**共享链路的 VC 设计**,
不是 3ch——那正是 C2 基线一族的变体,而不是被测设计。

要表达"每条 channel 独立的 link",必须给每个 vnet 铺自己的平行 link,见 §3.2。

### 3.2 结构

**一个 Garnet network,3 个 vnets,每 vnet 1 个 VC(vcs_per_vnet = 1),topology
中每对相邻 router 之间铺 3 条平行 IntLink(每个方向每个 channel 一条):**

```
对每个方向 d ∈ {E, W, N, S}、每个 channel c ∈ {0, 1, 2}:
    IntLink(A → B)      # 注册顺序固定,port 号 = port_base[d] + c
ExtLink:每个 node 一条 NI ↔ router(local port,初始选择,见 §8.3)
```

- **vnet ↔ channel 映射**:vnet 0 = `WIDE_DATA`(write legs 与 read data),
  vnet 1 = `RD_REQ`(AR),vnet 2 = `WR_RSP`(B)。
- **自定义 routing**:Garnet 的 routing 能拿到 flit 的 vnet。route 函数按
  `(dest 的 X-Y 方向, vnet)` 计算 output port:

  ```
  d    = xy_dir(cur_router, dest)     # 标准 X-Y DOR,与 trace 集一致
  port = port_base[d] + flit.get_vnet()
  ```

  head flit 算一次 route,body/tail 跟随已分配的 VC——wormhole 原生如此。
  不使用 TABLE_routing(表没有 vnet 维度);topology 里 link 的 weight 只影响
  默认表,不影响本方案。
- **SA 天然按 channel 分开**:Garnet 的 switch allocation 与 crossbar 传输
  (ST)都是 per output port 的;三个 channel 的 port 集合互不相交,所以每个
  channel 的仲裁、每 cycle 的传输互相看不见——与 RTL 里 SwitchLayer 按
  (output port × channel) 实例化、仲裁按 channel 独立完全对应。
- **input buffer 粒度正确**:每条 channel 专属 link 的 input unit 名义上有
  3 个 VC(每 vnet 一个),但 VCA 只会在本 vnet 的 VC 里分配,所以实际只有
  自己 channel 的那 1 个 VC 在用,深度 4 flits = 每 (input port × channel)
  一个 4-flit FIFO。local input(ExtLink 进 router 的那个 input)有 3 个 VC,
  每个 4 flits = local port 上每 channel 一个 FIFO,与 RTL 的 NoCPort(local
  port 承载三条 channel)对应。
- **"每 vnet 1 个 VC" 的 VC 保持语义**:head flit 要等同 input 上前一个
  packet 的 tail 释放 VC——正是 RTL 单 FIFO wormhole 的行为。

### 3.3 与 RTL 结构的对应

单 network + 平行 link 的结构与实际 RTL 同构:一个 NoCNode = 一个 Garnet
router;NoCNode 里 per (output port × channel) 的 SwitchLayer 与仲裁 = router
里 per channel 的平行 output port;per (input port × channel) 的 NoCFIFO =
channel 专属 input unit 上那一个活跃 VC。相比之下,"三个独立 network" 把一个
节点拆成三个 router,结构上反而更远。

### 3.4 被否决的备选:三个独立 Garnet network

也曾考虑建三个 network(各带自己的 topology 与 `ni_flit_size`)。优点:纯配置、
零自定义代码、每 network 独立 flit 宽度。缺点:gem5 的 RubySystem 对单进程多
network 的支持需要验证,而 **ack-gated 模式与 reads 模式在 endpoint 耦合**
(source 的下一个 send group 等 ack;AR 触发 R),必须三个 network 同场仿真,
没有多 network 支持就要 patch RubySystem 或写联合驱动。单 network 方案天然没有
这个问题,且结构更贴近 RTL,故选定 §3.2 的方案。若单 network 方案在 P0 遇到
不可逾越的障碍(见 §10),此备选连同其 fallback(F-A patch / F-B 联合驱动)
再启用。

## 4. 概念映射表:tssv-noc 概念 → Garnet 机制

| tssv-noc 概念 | Garnet 机制 | 参数 / 说明 |
|---|---|---|
| 三条 channel | 3 个 vnets + 平行 IntLink | vnet 0=WIDE_DATA,vnet 1=RD_REQ,vnet 2=WR_RSP;每方向 3 条 link(§3.2) |
| 无 virtual channel | 每 vnet 1 个 VC | `vcs_per_vnet = 1`;下一 packet 的 head 等前一 packet 的 tail,等价于单 FIFO |
| 每 (input port × channel) 4-flit FIFO | 每 VC input buffer | `buffers_per_data_vc = buffers_per_ctrl_vc = 4`(敏感性运行用 8);channel 专属 input 上只有本 vnet 的 VC 活跃 |
| wormhole | Garnet 原生 | head flit 做 routing + VCA;body/tail 跟随。无需新机制 |
| X-Y dimension order | 自定义 routing | 按 (XY 方向, vnet) 选 port(§3.2);对三个 channel 用同一套方向逻辑 |
| round-robin arbiter | Garnet switch allocation | Garnet 的 SA 是 round-robin,per output port;channel 间因 port 不相交而无竞争 |
| channel 宽度 1024/67/32 b | 单一 `ni_flit_size = 1024` + 驱动侧消息尺寸 | `ni_flit_size` 是整个 network 一个值。宽度差用 flit 数表达:write 按 1024 b 切成 N flit;AR 与 B 各记 1 flit(本就 ≤ 各自 channel 宽度)。**约束:窄 channel 上的消息必须永远单 flit**——AR/B 满足;若将来哪类消息要在窄 channel 上跨多 flit,此等价失效 |
| router 3 cycles + edge 1 stage | router pipeline + link latency | 配置成零负载每 hop 恰好 4 cycles(见 §7 E0);以 E0 探针钉死,不迷信参数名 |
| NI 每向 2 cycles | NI/credit 路径 | 作为 replay driver 里的 endpoint 延迟,与现有 replay 相同 |
| valid/ready 弹性握手 | Garnet credit flow control | **已知偏差**,见 §8.1;§4 交叉验证曾把 gem5 的 buffer-slot 复用拟合为 5 cycles(Rui 自己数是 4),Python model 取 5 |

上文参数名取自当前 gem5 Garnet(`GarnetNetwork.py`、`GarnetSyntheticTraffic.py`)。
**P0 任务:逐项对照实际 checkout 验证**(replay 用的那个 gem5 commit),
参数名与默认值在版本间会漂移。

## 5. Trace replay 集成

`trace-replay-spec-en.md` 的一切照旧复用:after-only 规则(F15)、每个 tester
同时只有一个 send group 在飞、bends/merges 处 eject-and-reinject、copies 虚拟、
payload-flit 计数。变化的是:

1. **channel 打 tag。** driver 注入的每条消息带上 vnet:write legs → vnet 0,
   acks → vnet 2,read requests → vnet 1,read data → vnet 0。注入路径按消息
   类别选 vnet 即可,不需要选 network(只有一个)。
2. **ack 与 read 模式**(与 Python model 相同):
   - *ack 不等待*:每条 leg 一条 B(vnet 2),source 忽略。channel 在 endpoint
     也不耦合。
   - *ack-gated*:source 的下一个 send group 等它的 legs 的 ack。单 network
     下自然支持,无需任何额外机制。
   - *reads 模式*:每条 leg 变成其接收方的一次读——数据就绪时发 AR(vnet 1),
     AR 到达后 R(vnet 0)跟出。同样自然支持。
3. **header-flit 约定。** model 的 `--hdr 1` 给每个 WIDE packet 计一个 header
   flit;gem5 只按 payload 计。每次 3ch-vs-model 交叉比较,都要让 model 采用
   与该 gem5 run 一致的约定(复现他的 replay 用 payload-only;我们的设计运行用
   `--hdr 1`,gem5 侧在 vnet 0 的消息尺寸里加上 header flit)。

## 6. 配置

| 配置 | 结构 | VC × flits | 目的 |
|---|---|---|---|
| C1 `3ch` | 单 network,3 vnets,平行 link | 每 vnet 1 VC × 4 flits | 被测设计 |
| C1s `3ch-shared` | 单 network,3 vnets,**标准 mesh 共享 link** | 每 vnet 1 VC × 4 flits | 中间形态:"一条宽链路、每类流量一个 VC"。C1 对 C1s 分离出"独立 wire"的效果;C1s 对 C2 分离出 VC 数与 buffer 结构的效果 |
| C2 `vc-1x4` … `vc-16x16` | 单 network,标准 mesh | 1×4(基线)、2×2、4×4、16×16 | VC 基线——他的 replay 已有,原样重跑出对比表 |
| C3 `3ch-8flit` / `vc-8flit` | C1 / C2 | 8-flit buffer | buffer 敏感性,两种设计都跑 |
| C4 `3ch-2stage` | C1,edge 2 级 | 4 flits | edge pipeline 敏感性 |

负载:`noc-trace-4x6-xy` 的窗口 s1-a、s1-b、s4-a、s4-b,加上 §5 的模式
(ack 不等待、ack-gated、reads)。可选加做:每个 vnet 的 uniform-random
synthetic 流量,出饱和曲线。

## 7. 实验

- **E0 零负载校准。** 每个 vnet 单独跑,每对源目距离 d = 1..5 各一条单 flit
  消息。期望:投递时间 = NI 2 + d·(router 3 + edge 1) + NI 2 cycles,**精确**,
  且三个 vnet 相同。此实验钉死 latency 配置;后文所有"±N cycles"均以它为准。
- **E1 3ch 跑四个窗口**,ack 不等待。对 `study/trace_noc` config `3ch` 的
  主交叉验证(§9 AC-6)。
- **E2 3ch 的 ack-gated 与 reads 模式。** 考验 endpoint 耦合路径。
- **E3 对比 sweep。** C1、C1s、C2、C3、C4 跑同样的窗口;按
  trace-driven-channels-vs-vcs.md §4 的格式出表(model / gem5,及各自对自身
  基线的比值)。
- **E4 HOL 测量。** 只在 vnet 0 上:等 Net-W 注入率的"write+read-data 混合"
  对"纯 read-data"两种负载,报告 read-data latency 的膨胀(均值与尾部)。
  这是把 NOC_REQ_006.1 的取舍变成数字。
- **E5 饱和(可选)。** 每 vnet uniform random,先各自单独、后三个同时;
  验证各 channel 的饱和点互不受影响。

## 8. 已知偏差与风险

1. **credit 对 valid/ready。** Garnet 要等 credit 往返才复用一个 buffer slot
   (model 侧拟合 5 cycles,Rui 数 4);RTL 的弹性握手在 flit 离开的当拍就能
   复用。4-flit 深度下 Garnet 会比 RTL 略多背压——与他 VC 交叉验证里已有的
   偏差同源,由 E0/E1 校准覆盖;C3 的 8-flit 运行显示这个差随深度消失的速度。
2. **router pipeline 内部结构。** Garnet 的内部 stage 划分(routing/VCA/SA/ST)
   不必对应 RTL 的组合 switch;被强制约束的只有 4-cycle 零负载 hop 与 wormhole
   数据通路。结论只许谈每 hop 时序,不许谈 router 内部 stage。
3. **local port 的注入/弹出带宽。**~~单 ExtLink 意味着 NI↔router 方向 1
   flit/cycle,三条 channel 共享。~~ **已修(option b,2025-12-01)**:
   `Mesh_XY_3ch` 现在为每控制器建 3 条 ExtLink(每通道一条,disjoint
   `supported_vnets`,同 router),NI 由此获得每通道一个 out port(各自独立
   1 flit/cycle 仲裁),router 获得每通道一个 Local 口。NI 仍是一控制器一个
   (`Network.py` 按 ext_node 去重,NI-id 与 ext-node id 对齐;`Network.cc`
   的 m_nodes 推导按控制器去重)。实测(§11.5):dg 下对 UR 仅 +1.0%、
   NB +5.5% —— 共享本地口在饱和合成负载里是二阶因素;真正的差距来自
   vnet0 深度(见 §11.5 的 bcv8 发现)。
   **测量后回退(2025-12-01 晚)**:鉴于贡献仅 +1~5.5%,且为与 NOC 严格同构
   (两端共享本地口,方案差异只剩 fabric 平行链与通道划分),**默认配置回退
   为每控制器一条共享 ExtLink**(64/64/312);option b 的实现保留在提交
   `67d3fdad8c`,两处共享代码去重(Network.py/Network.cc)保留(1:1 拓扑
   下 no-op,兼作潜在段错误的防御)。回退后 dg 复现 opt-a+深度等平数字
   (UR 124870 / NB 204183)、trace events 逐位一致 —— 纯 Python 改动,
   无需重编译。
4. **宽度在 message 粒度建模。** 全网单一 `ni_flit_size = 1024`;AR/B 记
   1 flit 的约定(§4)使 cycle 结果与三分支宽度等价,但 bits 类统计(如每
   link 的 bit 吞吐)会失真,不要引用。wire 级结论以
   `channel-separation-vs-virtual-channels.md` 为准,仿真不回答布线问题。
5. **channel 专属 input 上的闲置 VC。** 每 input unit 3 个 VC 中 2 个永远
   空着,只多占统计内存,无行为影响。
6. **local ports 归 replay 管。** copies 虚拟、receive space 在 driver 里。
   study 里的 local-port 死锁(其 §5.6)不在本仿真范围;本仿真的死锁结论
   (AC-8)只针对三条 channel 构成的 fabric 本身。
7. **per-vnet stats 的可用性。** 每 channel 指标(`packets_injected`、
   `avg_network_latency` 等)依赖 Garnet 按 vnet 分桶的 stats;P0 验证所用的
   gem5 版本确有这些桶,缺则补 stats。

## 9. 测试与验收标准

每项写明查什么、怎么跑、通过条件。"跑通"指:elaborate、仿真到 trace 结束、
写出 stats。

- **AC-1 构建与 elaborate。** 平行 link 的三 vnet 配置(C1)编译通过,并在
  s1-a 上跑通,无未连接 vnet 或空 network 的告警。通过:exit 0,三个 vnet
  注入 flit 数均 > 0。
- **AC-2 per-hop、per-channel 对账。** E1 的每个窗口里,每条 trace 记录的
  每一跳恰好过其 link 一次、flit 数与 trace 一致,且落在正确的 vnet/link 上;
  每条 IntLink 只承载自己 channel 的 flit。通过:现有 per-link reconciliation
  检查扩展 per-vnet 分桶后,100% 一致。
- **AC-3 channel 隔离。** 仅 vnet 0 加载时,vnet 1 与 vnet 2 的零负载 latency
  (E0 探针在运行中复测)不变。通过:与 E0 值相差 ≤ 1 cycle。此项同时验证
  平行 link 结构无泄漏——若 routing/topology 有错,flit 落到别人的 link 上,
  竞争会立刻抬高此值。
- **AC-4 wormhole 连续性。** 同一 packet 的 flit 在任何 input 上不被其他
  packet 插队,ejection 连续。通过:全部 E1 运行中 ejection-order 检查
  (debug trace 或基于 stats 的脚本)零违规。
- **AC-5 零负载时序。** E0 在三个 vnet 上、所有距离 d = 1..5,投递时间精确
  等于 2 + 4d + 2 cycles。通过:全部精确相等。
- **AC-6 与 Python model 交叉验证。** E1(ack 不等待、header 约定按 §5.3
  对齐)在 s1-a、s1-b、s4-a、s4-b 四窗口的完成 cycle,gem5 C1 对
  `study/trace_noc` `3ch` 在 5% 内(比值 0.95–1.05)——与 VC 交叉验证同一
  标准。通过:每窗口达标;若有窗口不达标,先解释偏差并修 model 或仿真器,
  再发布对比表。
- **AC-7 HOL 效应可复现。** E4 中,混合负载下 read-data 的平均 latency 严格
  高于等注入的纯 read-data 运行。通过:严格大于,并报告幅度(此 AC 验证机制
  复现,不设目标值)。
- **AC-8 无死锁。** E1–E3 的全部运行,含 ack-gated 模式,不触发 watchdog 而
  正常结束。通过:100% 完成,并记录完成时间分布。
- **AC-9 对比表。** E3 产出 3ch(C1)对 C1s 对 C2 各档的表(model / gem5,
  对各自基线的比值)。通过:四个窗口的表齐全,且 gem5 侧 3ch-vs-VC 的
  ranking 与 model 在每个窗口一致;任一窗口不一致,先调查并写明发现,该表
  才可用于 #100。
- **AC-10 可复现。** 每个结果记录 gem5 commit、config 文件、trace sha256、
  模式与 seed。通过:重跑任一记录的 run,cycle 数逐项完全一致(确定性重放)。

## 10. 实施阶段

- **P0 — 验证与校准(无新功能)。** 验证 per-vnet stats(§8.7)、router port
  分配顺序与自定义 routing 的挂接方式、`ni_flit_size` 等参数名;单 vnet 上
  跑 E0 直到 AC-5 成立。
- **P1 — 平行 link topology 与 routing。** 写 topology(每方向 3 条 IntLink)
  与 (方向, vnet) → port 的 routing;C1 在 s1-a 跑通;验收 AC-1、AC-2、AC-5。
- **P2 — channel 打 tag 与 E1。** driver 按消息类别选 vnet;四个窗口的
  ack-不等待运行;验收 AC-3、AC-4、AC-6;结束时对 §8.3 的 local-port 共享
  做出去留决定。
- **P3 — 耦合模式。** ack-gated 与 reads 模式;验收 AC-8。
- **P4 — 对比与报告。** C1s、C2、C3、C4 重跑,E3 与 E4;验收 AC-7、AC-9;
  为 #100 写结果。

## 参考

- `tssv-noc/doc/architecture/requirements-correlation.md` — NOC_REQ_006 /
  006.1 / 078 / 009.1,CORR-003.3,OP-009.1,#100 CORR-015 的开放点。
- `tssv-noc/doc/ideas/trace-driven-channels-vs-vcs.md` — 本工作扩展的
  Python model study;其 §4 是 VC 设计已有的 gem5 交叉验证。
- `tssv-noc/study/trace_noc/` — Python model(`run.py`、`net.py`)、trace
  文件与 sha256。
- `trace-replay-spec-en.md`(Rui 的 gem5 工作,PR #273)— 本设计复用的
  replay 规则。
- `tssv-noc/doc/ideas/channel-separation-vs-virtual-channels.md` — wire 侧
  分析;仿真不许回答的问题在那里。

## 11. 实施记录(分支 `aigcic_noc_3ch`,2025-12-01)

本节记录实际落地的实现与验证结果;与 §3-§10 计划的差异在此逐条说明。

### 11.1 已实现

| 组件 | 文件 | 说明 |
|---|---|---|
| 3ch 拓扑 | `configs/topologies/Mesh_XY_3ch.py` | 每方向 3 条平行 IntLink(同名 port,靠 `supported_vnets` 区分);通道→vnet 映射按 `number_of_virtual_networks` 自动选:4(AIGCIC_NOC)→ WIDE=[0]/RD_REQ=[1,3]/WR_RSP=[2],3(AIGCIC_3CH)→ WIDE=[1]/RD_REQ=[0]/WR_RSP=[2]。WIDE 先建(legacy 首匹配 fallback 落在数据通道)。无需自定义 routing:Topology.cc 的 per-vnet 权重表天然保持每通道内确定性 XY。 |
| 本地口分通道(option b) | `configs/topologies/Mesh_XY_3ch.py`(ext_links 循环)、`configs/network/Network.py`(netifs 按 ext_node 去重)、`src/mem/ruby/network/Network.cc`(m_nodes 推导按控制器去重,1:1 拓扑 no-op) | 每控制器 3 条 ExtLink(每通道一条),NI 每通道一个 out port(独立 1 flit/cycle),router 每通道一个 Local 口。实测仅 +1~5.5%(§11.5),**默认已回退为每控制器一条共享 ExtLink**(与 NOC 同构,64/64/312);实现保留在提交 `67d3fdad8c`。 |
| 通道感知 port 选择 | `Router::traceOutportForNext(next, vnet)`(Router.hh/cc)+ TraceReplay.cc 两处调用 | 引擎关的 REWRITE/EJECT 热路径按 flit 的 vnet 选平行 link;新增 per-outport vnet mask(`m_outport_vnet_mask`,从 routing table 空条目推导,常规 fabric 恒真不受影响)。 |
| driver | `configs/example/aigcic_noc_synth_traffic.py` | `--topology=Mesh_XY_3ch` 透传(Network.py 原生 `--topology` 选项,set_defaults 覆盖默认);3ch 门:cross-die fatal、in-router 引擎 fatal(fan-out 分支的 port 选择非通道感知)。 |
| 3ch 协议 | `src/mem/ruby/protocol/AIGCIC_3CH{,-msg.sm,-cache.sm,-dir.sm}.slicc*`、`configs/ruby/AIGCIC_3CH.py`、`build_opts/NULL_AIGCIC_3CH` | AIGCIC_NOC 的 3-vnet 分叉:GETX→vnet0(RD_REQ)、PUTX/RELAY_PUTX→vnet1(WIDE)、DATA→vnet1(WIDE,doc NOC_REQ_006:AW+W 与 R 共享 WIDE,拆自 vnet2 的 responseData 缓冲对)、WB_ACK/RELAY_ACK→vnet2(WR_RSP);无 XD 路径(协议级 cross-die fatal)。死锁序:0<1(读:GETX 等 DATA)、1<2(写:PUTX 等 WB_ACK)满足"只依赖更高 vnet"。dir 侧 TBE 分配按到达队列拆分(vg/vp)。【2025-12-01 修正:此前实现把 DATA 放 vnet2/WR_RSP(与 B 同组),与 §2 角色分配不符——type-split 权宜;已改为文档一致,R 走 WIDE。此改动只影响含读流量的合成模式;trace(纯写)四窗口逐位不变。80/20
重测(10k 周期窗,完成事务数):dg 列不变(UR +42% / NB −21%,门受限);
wormhole 列 NB 大幅变化——wh2 55642→70100、wh1 27996→35344(+26%),
3ch-vs-NOC 从 +2.2% 变 **+28~29%**:响应流拆到 vnet1+vnet2 两组 VC 池,
dir 出口门不再与 NOC 同陷 vnet2 的 2-VC wormhole 钉死。UR wh 列 +5~6%。
run 目录 log/aigcic_noc/3ch_wide/(新)对照 3ch_eval/(旧映射)。】【2025-12-01
再修正:vnet0(RD_REQ/GETX)的 vnet_type 从 "request"(CTRL 类,1-slot VC)
改为 "response"(DATA 类,8-slot)——与 AIGCIC_NOC 全 vnets response 的注解
对齐(深度等平)。ctrl 类在 flit-datagram 下把 GETX 流 credit 卡死
(NB dg 读完成 0.123/cyc vs 需求 0.198),再经 sequencer 256-outstanding
闭环把写也拖慢 —— 测得 NB dg −21% 的"3ch 劣势"全部来自这个注解,与 fabric
无关(§11.5)。trace 不含 GETX,四窗口 events 逐位不变;wh 深度不敏感,
逐位复现旧数。】 |
| 共享脚本 | `configs/ruby/Ruby.py` | mpu52 布局、理想 DRAM(SimpleMemory 覆盖)、dir 平凡表三处 AIGCIC 门扩展为 `in ("AIGCIC_NOC","AIGCIC_3CH")`。 |
| per-link 校验 | `tools/trace_plan/check_link_flits.py` | 3ch 感知:per-pair 聚合(不再 last-link-wins)+ 按通道拆分校验(forward/ack/空闲通道各自 EXACT),协议从 config.ini 的 controller type 推导。 |
| 批量跑 | `tools/run_3ch_matrix.sh` | 四窗口 3ch 矩阵默认参数跑批。 |

**与计划的差异**:计划 §3.2 预期需要自定义 routing(port_base[d]+vnet);实际
Topology.cc 的 per-vnet routing table + `supported_vnets` 零 C++ 即可(遗留的
HeteroGarnet 多链路机制)。计划 §5.3 的 `--hdr` 对齐问题已被
`--data-header-flit`(默认关,payload-only flit 计数)覆盖。计划 §8.7 的
per-vnet stats 早已存在(`GarnetNetwork.cc` per-vnet packets/latency 子统计)。
**注意**:W-only trace replay 下 RD_REQ 通道(vnet0/GETX)空闲——E1 语义
(W+B)本来就只占 WIDE+WR_RSP 两通道;AR/R 读写需要 reads 模式(P3)。
另外:C1(AIGCIC_NOC 协议跑 3ch fabric)的 DATA 仍在 vnet2(NOC 协议的
response 缓冲未拆)——doc-faithful 的 R→WIDE 只在 AIGCIC_3CH(方案B)
实现;reads 模式的 C1 若需一致,要么同样拆 NOC 的 response 缓冲,要么
reads 模式只跑方案B对方案A(共享 fabric,同样未拆,公平)。

### 11.2 C1 四窗口矩阵(默认参数:flit-datagram + vcs=1 + write-ack ON)

C1 = AIGCIC_NOC 协议 + Mesh_XY_3ch(forward vnet0→WIDE links,ack vnet2→WR_RSP
links;通道拆分靠 vnet,RD_REQ links 空闲)。对照列:同参数共享 fabric
(dgack_*,C2 现行默认列)。

| window | 3ch C1 exit | 共享 dg+ack | Δ | dgonly(零响应) |
|---|---|---|---|---|
| s1-layer-a | 2398000 | 2406000 | −0.33% | 2364000 |
| s1-layer-b | 2062000 | 2070000 | −0.39% | 2028000 |
| s4-layer-a | 6481000 | 6638000 | **−2.4%** | 6447000 |
| s4-layer-b | 5946000 | 6065000 | **−2.0%** | 5912000 |

全部:reconcile A–F+G1–G5 PASS;per-link 聚合 EXACT(17894/15402/57832/52321
flits,与共享 fabric 守恒)+ per-channel 拆分 EXACT(forward 全在 WIDE links、
ack 全在 WR_RSP links、RD_REQ links 0 flits);ack 数 1629/1403/4142/3916。

**读法**:3ch 消除了共享 fabric 上测得的 ack 干扰(dg 上 makespan
+1.8~3.0%),s4 两窗口的 −2.0~−2.4% 与之吻合;s1 窗口干扰本就小(链路余量
大),3ch 提升也小(−0.3~−0.4%)。相对 dgonly 零响应基线,3ch+ack 仍贵
+0.5~+1.7% —— 剩余是 ack drain 尾巴(退出以最后一个 ack 到达为条件)与
同 router 内 pipeline/wakeup 竞争,不是链路带宽。通道隔离的意义在 E4(HOL)
与饱和负载下才会放大。

### 11.3 V1 等价验证 + C1s 列(已完成)

V1:AIGCIC_3CH 协议(3 vnet)在 Mesh_XY_3ch 上回放,四窗口事件流与
C1(AIGCIC_NOC 在 Mesh_XY_3ch)**逐字节一致**(exit 同为
2398000/2062000/6481000/5946000),reconcile A–F+G1–G5 PASS,per-link +
per-channel EXACT(forward 全部落在 vnet1/WIDE links)。C1s:AIGCIC_3CH
在共享 Mesh_XY 上,事件流与 AIGCIC_NOC dg+ack(4-vnet 共享)**逐字节
一致**(2406000/2070000/6638000/6065000)。

**结论**:vnet 重标(4→3)对时序零影响 —— C1/C1s 两列交叉对照证明
3ch 的收益(−0.3%~−2.4%)纯来自并行链路 fabric,与协议分叉无关。
uniform_random 冒烟(200k cycles,读写各半):三通道全部有流量
(vnet0/vnet1/vnet2 注入 25%/25%/50%),GETX 读路径(vg/qf/d_sendData)
工作正常。运行目录:`log/aigcic_noc/trace/3chp_{s1-layer-a,s1-layer-b,
s4-layer-a,s4-layer-b}`(协议+3ch)、`3chps_*`(协议+共享)、`3ch_*`
(C1)、`3ch_p0_ur`(冒烟)。

### 11.4 待做(P2+ 按计划)

C3(8-flit buffer 敏感性)/C4(2-stage edge)→ E4 HOL 实验(WIDE 通道混
W+R vs 纯 R)→ reads 模式(P3,GETX 占 RD_REQ 通道)→ 报告。
(C2 的 dg/wh × UR/NB × 3ch-vs-NOC 列已在 §11.5 取齐。)


### 11.6 开环(默认)刷新:200k 周期 C2 矩阵(2025-12-02)

`--open-loop --l1d_assoc=256` 成为合成流量默认后(提交 `2ac42e71bf`)
重跑 200k 周期矩阵(`log/aigcic_noc/3ch_ol200k/`,inj=0.99,读写 20/80,
24 active 节点,完成事务数;closed = 之前 3ch_eval200k 闭环列):

| mode | pattern | NOC closed | NOC open | 3CH closed | 3CH open | 3CH vs NOC closed | open |
|---|---|---|---|---|---|---|---|
| dg | UR | 1279998 | 1288131 | 2512085 | 2403073 | +96.3% | +86.6% |
| dg | NB | 3769934 | 3792491 | 4092536 | 4094339 | +8.6% | +8.0% |
| wh2 | UR | 781545 | 796063 | 844463 | 816417 | +8.1% | +2.6% |
| wh2 | NB | 1063643 | 1091573 | 1344962 | **2043550** | +26.4% | **+87.2%** |
| wh1 | UR | 344203 | 349942 | 365244 | 356550 | +6.1% | +1.9% |
| wh1 | NB | 531999 | 550222 | 673026 | **1003376** | +26.5% | **+82.4%** |

读法:

- **wh NB 的 3CH 优势被闭环 256-outstanding 上限系统性低估**。Little
  定律:闭环吞吐 ≤ 256/RTT;3CH wh NB 的 WB_ACK 在 dir 出口门积压
  (wormhole VC 钉死,闭环实测 DirOutQ 峰值 779 msgs)拉高 RTT,把
  3CH 卡在 0.28 tx/cyc/node;开环去掉上限后 0.426(+87%)。NOC 两边
  都是 ~0.227 —— 它的单响应 vnet fabric/门已经在 256/RTT 之下,上限
  从来不是它的绑定约束。**结论:方案对比必须在两种注入模型下都报告**,
  闭环数字回答"给定 256 深流水线能拿到多少",开环数字回答"fabric 饱和
  接受率"。
- **dg UR 方向相反**:开环 3CH 0.501 < 闭环 0.523(-4.3%)。闭环的
  256 窗口对 dg 相当于窗口式流控,削峰降低了网内统计复用的自干扰;
  开环无节制倾倒使网内积压(百万级 flit)反而略降 goodput。NOC dg UR
  两边一致(0.267/0.268,fabric credit 环本来就是绑定约束)。
- 开环在途驻留:outstanding_max 每 sequencer 126k–187k(停在 mandQ,
  如设计);dir in-flight max 全场景 ≤ 4(理想 DRAM 下 dir 从不是
  瓶颈)。

### 11.7 AI 表负载:v2 canonical 载荷 200k 周期对比(2025-12-02)

表 v2(提交 `0f84c229a2`:每流 `bytes` 列,W 突发激励侧拆行、R 突发
单 GETX + DataLength=bytes 应答)落地后,用 9 张 canonical 表跑
NOC vs 3CH(`log/aigcic_noc/3ch_tbl/`,默认 open-loop + dg + vcs1,
200k 周期,完成数 = WB_Ack + Data::total):

| 场景 | NOC 完成 | 3CH 完成 | 3CH vs NOC | NOC 完成率 | NOC 平均 flit 延迟 | 3CH 平均 flit 延迟 |
|---|---|---|---|---|---|---|
| dp_ring_allreduce_24 (64KiB) | 2,642,194 | 2,671,888 | +1.1% | 98.9% | 591 cyc | 12 cyc |
| tp3_local_allreduce (64KiB) | 2,386,593 | 3,136,289 | **+31.4%** | 76.1% | 11,927 cyc | 13 cyc |
| pp4_1f1b_pipeline (128KiB) | 2,270,649 | 2,517,939 | **+10.9%** | 89.5% | 5,188 cyc | 1,086 cyc |
| moe_alltoall_uniform (16KiB) | 1,043,666 | 1,446,439 | **+38.6%** | 72.0% | 12,995 cyc | 202 cyc |
| moe_alltoall_hot_experts (16KiB) | 933,014 | 955,920 | +2.5% | 97.5% | 1,724 cyc | 93 cyc |
| dp_hierarchical_allreduce (64KiB) | 2,383,755 | 3,020,742 | **+26.7%** | 78.7% | 10,338 cyc | 202 cyc |
| llama3_4d_composite (64/128KiB) | 2,601,164 | 3,032,869 | **+16.6%** | 81.5% | 9,110 cyc | 2,740 cyc |
| pd_disagg_kv_push (256KiB) | 567,338 | 567,338 | 0.0% | 99.2% | 1,722 cyc | 1,722 cyc |
| pd_disagg_kv_pull (256KiB R) | 235 | 235 | 0.0% | 97.9% | 3,177 cyc | 3,177 cyc |

读法:

- **注入两侧完全相同**(req flits 逐位相等,如 tp3 3,134,888 vs
  3,136,813;pacing 主导),差异全部来自网络接受/排空能力。
- **fabric 受限的散布型负载(MoE all-to-all、TP 局部环、层次 AR、
  LLaMA-3 4D 混合):3CH +11~39%**,且 NOC 平均 flit 延迟爆炸
  (5k~13k cyc,窗口末积压 27~75 万行未应答),3CH 几乎零积压
  (13~202 cyc)。这是三通道 fabric 的设计收益区。
- **端点受限的负载(dp_ring 的环回绕热点、hot_experts 的集中接收):
  +1~2%**——瓶颈在热点控制器的单一共享 Local 口(option-a 常态
  配置),两方案该处结构相同,3ch 无从发挥。
- **低于饱和的负载(pd_push/pd_pull):逐位一致**——DMA pacing
  (1 行/拍/流)主导,网络延迟低于 pacing 粒度;pd_pull 的 2000:1
  请求/应答不对称在这个 pir 下两边都不构成压力(RD_REQ/WIDE 分工
  的压力测试需要更高 pir 或 --table-scale)。
- llama3 下 3CH 完成率降到 95%:WIDE 通道全网 15.96 flits/cyc,逼近
  3ch 自身容量——4D 混合把几乎全部载荷压在 WIDE 上(RD_REQ 只有
  读请求、WR_RSP 只有 1-flit ack),这是"请求/数据/响应三通道"
  在全写混合负载下的结构性上限。
- trace 8 运行(4 窗 × 2 fabric)events 与 uack 基线**逐位一致**
  (open-loop 对 trace 自动关闭,assoc 对纯写窗口无关)——trace 参考
  数字继续有效。

### 11.5 Option b(本地口分通道)+ 深度等平后的 C2 矩阵(2025-12-01)

**实现**:见 §11.1 表(option b 行)。结构验证:192 条 ext_links
(64 控制器 × 3,L1_0 三条依次 WIDE/RD_REQ/WR_RSP)、64 netifs(去重)、
312 int_links 不变;UR 冒烟 vnet 注入比与 80/20 读写精确吻合。

**验证**:trace 四窗口 events 与 option a(共享本地口)逐位一致
(makespan 2364000/2028000/6447000/5912000),reconcile A–F+G1–G5 PASS,
per-channel per-link EXACT —— trace 注入是调度器驱动,本地口本就不是
瓶颈,行为不变即正确。合成矩阵(10k 周期窗,完成事务数,24 active 节点,
0.99 注入,读写 20/80):

| mode | pattern | NOC(共享) | 3ch opt-a | 3ch opt-b | opt-b+深度等平 | 3ch vs NOC |
|---|---|---|---|---|---|---|
| dg | UR | 64144 | 91553 | 92416 | **126113** | **+96.6%** |
| dg | NB | 189071 | 147759 | 150119 | **215330** | **+13.9%** |
| wh2 | UR | 39424 | 41876 | 42186 | 42186* | +7.0% |
| wh2 | NB | 54423 | 70100 | 70798 | 70798* | **+30.1%** |
| wh1 | UR | 17270 | 18277 | 18185 | 18185* | +5.3% |
| wh1 | NB | 27383 | 35344 | 35581 | 35581* | **+29.9%** |

\* wh 模式对 vnet0 深度不敏感(bcv8 旗标运行逐位同数),深度等平由
协议注解(vnet0="response")默认达成,无需旗标。

**分解(dg 列)**:把 +96.6%/+13.9% 拆开 ——
- **深度等平**(vnet0 GETX 1-slot → 8-slot)贡献大头:opt-a+bcv8 对
  opt-a 为 UR +36%/NB +38%。机制:dg 的 credit 门下 1-slot CTRL vnet0 把
  GETX 流限到 0.123/cyc(需求 0.198),读排队塞满 sequencer
  256-outstanding,闭环反压把写完成也压到 0.494(NOC 0.59)——fabric
  各段利用率 <50%,纯延迟效应。NOC 的 GETX 走 DATA 类 vnet0(8 slot),
  无此约束(`--buffers-per-ctrl-vc=8` 对 NOC 逐位 no-op)。
- **本地口拆分**贡献小头:opt-b+bcv8 对 opt-a+bcv8 为 UR +1.0% / NB
  +5.5%。共享本地口(每控制器 1 flit/cycle)在饱和合成负载下是二阶因素。
- 修正前(opt-a,深度不等)的 NB dg "−21%" 是注解伪影,已在
  协议层修正(§11.1),不是 3ch fabric 的属性。

**运行目录**:`log/aigcic_noc/3ch_optb/`(option b 矩阵 + bcv8/分解列)、
`log/aigcic_noc/3ch_vnet0resp/`(协议级深度等平复现列,dg 逐位 = bcv8、
wh 逐位 = 旧行为、trace s1-a 逐位一致)。

**回退后(现行默认)**:本地口回到每控制器一条共享 ExtLink(64/64/312,
`log/aigcic_noc/3ch_sharedlocal/` 全套验证:dg/wh 六用例 + trace s1-a
events 逐位一致)。1 条 vs 3 条 ExtLink 全对比(两侧均带协议级深度等平):

| case | 1 extlink(现行) | 3 extlink(option b) | Δ |
|---|---|---|---|
| UR dg | 124870 | 126113 | +1.0% |
| NB dg | 204183 | 215330 | **+5.5%** |
| UR wh2 | 41876 | 42186 | +0.7% |
| NB wh2 | 70100 | 70798 | +1.0% |
| UR wh1 | 18277 | 18185 | −0.5% |
| NB wh1 | 35344 | 35581 | +0.7% |
| trace 四窗 | 逐位一致 | 逐位一致 | 0 |

唯一有感的差距在 NB dg(+5.5%):回退配置的共享请求口已跑到 ~90%
利用率(0.897 tx/cyc/node × 1 req flit),拆口兑现剩余 headroom;其余
场景 ≤1%(wh1 UR 甚至 −0.5%,时序噪声级)。现行(1 extlink)3ch-vs-NOC
对比数字:**dg UR +94.8% / dg NB +8.0% / wh2 UR +6.2% / wh2 NB +28.8% /
wh1 UR +5.8% / wh1 NB +29.1% / trace −0.13~0%**。需要 option b 列时,
恢复提交 `67d3fdad8c` 里的 ext_links 循环即可(共享代码去重仍在,
无需改 C++)。
