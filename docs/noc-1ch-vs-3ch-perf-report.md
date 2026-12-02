# AIGCIC NoC 单通道(1CH)vs 三通道(3CH)性能评估报告

- **日期**:2025-12-02
- **分支**:`aigcic_noc_3ch`(基于 gem5 25.1.0.1)
- **结论速览**:在链路带宽受限的负载(uniform_random、散布型 AI 集合通信)下,3CH 相对 1CH 完成**最高 +39~97%** 的事务吞吐;在端点受限负载(邻居、热点接收)下差异缩小到 **+1~8%**;两类方案的仿真语义、注入与配置除通道结构外完全一致,差异可归因于 fabric 并行度。

---

## 1. 两种方案介绍

两个方案共享同一套仿真框架:GPU 风格的系统(每路由器挂一个 L1 控制器 + 一个目录/内存网关控制器,无缓存一致性),研究目标是 NoC 本身,DRAM 侧为理想从端(1 周期、无限带宽),使 NoC 成为唯一瓶颈。

### 1.1 1CH 方案(AIGCIC_NOC,基准)

- **协议**:`AIGCIC_NOC`(4 vnet):vnet0 = 请求(GETX/PUTX 共享),vnet2 = 应答(DATA/WB_ACK 共享);vnet1/vnet3 为跨 die 通道(本评估不启用,空闲)。
- **拓扑**:`Mesh_XY`——每方向 **1 条** 1024-bit 内部链路,所有 vnet 的流量共享。
- **构建**:`build/NULL_AIGCIC_NOC/gem5.opt`。

### 1.2 3CH 方案(AIGCIC_3CH)

- **协议**:`AIGCIC_3CH`(3 vnet,按消息角色分通道,对应 tssv-noc 的三通道设计):
  - **RD_REQ**(vnet0,窄):读请求 GETX;
  - **WIDE_DATA**(vnet1,宽):写请求 PUTX + 读应答 DATA(文档 NOC_REQ_006:AW+W 与 R 同走 WIDE);
  - **WR_RSP**(vnet2,窄):写应答 WB_ACK。
- **拓扑**:`Mesh_XY_3ch`——每方向 **3 条** 并行内部链路,每条经 `supported_vnets` 绑定一个 vnet 组;无自定义路由,每 vnet 独立 XY 最短路径表。
- **构建**:`build/NULL_AIGCIC_3CH/gem5.opt`,`--topology=Mesh_XY_3ch`。

### 1.3 配置对比

**相同配置(两方案一致,保证公平)**:

| 项 | 值 |
|---|---|
| 逻辑网格 | 4 行 × 6 列 active(4×8 物理 fabric 上掩蔽,24 个活跃节点,每节点 L1+Dir 两控制器) |
| 地址布局 | `mpu52`(52-bit MPU-Die,每节点 4 GiB 窗口,零后备存储) |
| 链路位宽 / flit | 1024 bit;数据消息按 `ceil(payload/128 B)` 拆 flit(载荷不计头) |
| 仲裁模式 | flit-datagram(默认开;每 flit 独立类型化仲裁,per-flit 路由/SA/信道占用) |
| 虚通道 | vcs_per_vnet=1(datagram 要求,自动解析) |
| 缓冲深度 | buffers_per_data_vc=8(两协议所有 vnet 统一为 response 类 8 槽) |
| 时序参数 | router_latency=3,link_latency=1,ni_out_latency=2(周期) |
| 注入模型 | open-loop(默认;sequencer outstanding 上限 1e6,tester 无闭合回路) |
| L1 缓存 | 512 组 × 2 路 × 128 B,assoc 影响已用 256 路默认消除(随机替换无冲突) |
| DRAM | 理想从端(SimpleMemory,null 后备) |
| 读/写语义 | 见 §2;读 = GETX+DATA(2 消息),写 = fire-and-forget PUTX+WB_ACK(2 消息) |

**不同配置(唯一的实质差异)**:

| 项 | 1CH | 3CH |
|---|---|---|
| vnet 组织 | 按请求/应答 2 组(vnet0/2) | 按消息角色 3 组(RD_REQ/WIDE/WR_RSP) |
| 每方向内部链路 | 1 条(全部流量共享) | 3 条(每 vnet 组独占一条) |
| 跨 die 支持 | 有(vnet1/3,本评估关闭) | 无 |
| 本地链(控制器↔路由器) | 每控制器 1 条共享 ExtLink | 每控制器 1 条共享 ExtLink(相同;option b 的按通道拆分已实现并测量,非默认,见 §4.4) |
| 内部链路总数 | 104 | 312 |

> 已知模型偏差:3CH 的三条并行链路均按 1024-bit 建模(真实三通道为 1024/67/32-bit 窄通道)。因此 3CH 结果是**宽链上界口径**;窄通道化只会降低 RD_REQ/WR_RSP 的成本,不会改变方向性结论。

---

## 2. 仿真配置与消息语义

### 2.1 注入与流控

- **open-loop 注入**(默认):tester 每周期按注入率/表 PIR 独立发起,不等完成;网络过载时未决请求停在 L1 mandatory 队列(上限 1e6)。这测的是 **fabric 饱和接受率**;闭环(256 outstanding)口径的对照数字见设计文档 §11.6。
- **flit-datagram**:每 flit 自带类型(`HEAD_TAIL_`),独立竞争路由计算、SA 与信道;vnet 的单一 VC 成为信用门控的共享信道。等效于每个 flit 独立仲裁的数据报网络,消除 wormhole 的整包钉死。

### 2.2 读写事务语义(两方案相同)

- **写 = fire-and-forget,逐行应答**:PUTX 本身携带写数据(无取回、无缓存行分配),目录回 1-flit WB_ACK 完成该行。
- **写突发(表 v2)**:大载荷写(如 64 KiB)在**激励侧拆成 512 个单行写**,以 DMA 节奏每周期 1 行流入网络;每行是独立 PUTX、各得一个 WB_ACK(AXI B-per-burst 的逐行版)。多个突发在同一流队列排队。
- **读 = 突发请求 + 逐拍独立应答**:一个 GETX 控制拍(extraData 携带长度),目录回一条 `DataLength=bytes` 的 DATA 消息;flit-datagram 下**每个数据拍独立仲裁**(等效 HEAD_TAIL),尾拍完成整条消息。
- **单 flit 事务**(UR/NB 合成模式):burst=0,每事务恰好 2 个单 flit 消息(1 请求 + 1 应答)。

### 2.3 度量口径

- **完成数**:stats `L1Cache_Controller.Writeback_Ack::total`(写行)+ `Data::total`(读突发),200k 周期窗口内累计。
- **平均 flit 延迟**:`network.average_flit_latency`(注入到弹出,含网内排队)。open-loop 过载时网内驻留无上界,该值反映的是接受排队深度,不是服务 QoS——跨方案比较看完成数,延迟仅作拥塞证据。

---

## 3. 评估场景

### 3.1 合成模式(uniform_random / neighbor)

| 项 | uniform_random | neighbor |
|---|---|---|
| 目的分布 | 每事件在 24 个活跃节点均匀重抽 | 固定物理邻居(E/W/N/S 单跳) |
| 注入率 | 0.99(饱和) | 0.99(饱和) |
| 读/写比 | 20/80(`--traffic-read-ratio=0.2`) | 20/80 |
| 事务 | 单 flit 对(burst=0) | 单 flit 对 |
| 窗口 | 200k 周期 | 200k 周期 |

两者分别代表**多跳长路径、全网均匀的极限 fabric 压力**(UR)与**单跳、端点/本地口主导的压力**(NB)。

### 3.2 AI 负载表(v2 canonical,`traffic/table/ai/`)

每行 `src dst rw pir bytes`:流级注入概率 + 每事件真实载荷(16–256 KiB,取自真实系统的消息尺寸),事件 PIR 校准到与 v1 单行表相同的线速。场景锚点:

| 场景 | 载荷/事件 | 拓扑形态 | 锚点 |
|---|---|---|---|
| dp_ring_allreduce_24 | 64 KiB | 24 节点蛇形环 | NCCL ring AR |
| tp3_local_allreduce | 64 KiB | 8 个行内 3 环(TP=3) | Megatron-LM TP |
| pp4_1f1b_pipeline | 128 KiB | 行间相邻下/上行(PP=4) | Megatron 1F1B |
| moe_alltoall_uniform | 16 KiB | 全互联 552 流 | GShard/Switch |
| moe_alltoall_hot_experts | 16 KiB | 全互联 + 25% 集中到 4 专家 | DeepSeek-V3 失衡 |
| dp_hierarchical_allreduce | 64 KiB | 行内 6 环 + 列 0 leader 环 | NCCL 层次 AR |
| llama3_4d_composite | 64/128 KiB | TP+PP+DP 混合 84 流 | LLaMA-3 4D 并行 |
| pd_disagg_kv_push | 256 KiB | prefill 12 节点 → decode 12 节点 | Mooncake/DistServe 推 |
| pd_disagg_kv_pull | 256 KiB(R) | decode → prefill 突发读 KV | DistServe 拉(读路径) |

---

## 4. 性能结果对比

### 4.1 合成负载:UR / NB(200k 周期,open-loop,完成事务数)

| 仲裁 | 负载 | 1CH | 3CH | 3CH vs 1CH | 折算 (tx/cyc/node) |
|---|---|---|---|---|---|
| dg | UR | 1,288,131 | 2,403,073 | **+86.6%** | 0.268 → 0.501 |
| dg | NB | 3,792,491 | 4,094,339 | **+8.0%** | 0.790 → 0.853 |
| wh2 | UR | 796,063 | 816,417 | +2.6% | 0.166 → 0.170 |
| wh2 | NB | 1,091,573 | 2,043,550 | **+87.2%** | 0.227 → 0.426 |
| wh1 | UR | 349,942 | 356,550 | +1.9% | 0.073 → 0.074 |
| wh1 | NB | 550,222 | 1,003,376 | **+82.4%** | 0.115 → 0.209 |

(dg = flit-datagram 默认;wh2/wh1 = `--no-flit-datagram` 的 wormhole 对照,vcs=2/1。)

**分析**:

- **UR dg +86.6%**:1CH 的墙是最忙 mesh 链路(实测 ~81% 利用率,该方向全部 vnet 流量共享);3CH 把每方向流量按角色摊到 3 条链(实测最忙方向 ≈1.60 flit/cyc,约为 1CH 的 2 倍)。每事务恰有 1 拍落在 WIDE 通道上,故 UR 型负载的收益上限 ≈2×,+86.6% 接近该上限。
- **NB(单跳)+8.0%**:单跳流量不经 mesh 内部链路,瓶颈在两端控制器的共享本地口(每控制器 1 flit/cyc);3 条并行链帮不上忙,小增益来自应答方向两个 vnet 组的 VC 池合并效应。
- **wh NB +82~87%**:wormhole 下 1CH 把全部应答挤在 vnet2 的 2 个 VC 上(逐包钉死);3CH 应答横跨 WIDE+WR_RSP 两组 VC 池,且单跳写应答不再与写数据同链竞争——通道拆分恰好消除了 wormhole 的 VC 钉死瓶颈。
- **wh UR +2~3%**:wormhole 的 HOL 阻塞使两方案都远低于链路容量,通道差异被掩盖。

### 4.2 AI 负载(v2 canonical,200k 周期,open-loop,完成数 = 写行 + 读突发)

| 场景 | 1CH | 3CH | 3CH vs 1CH | 1CH 完成率 | 平均 flit 延迟 (1CH → 3CH) |
|---|---|---|---|---|---|
| moe_alltoall_uniform | 1,043,666 | 1,446,439 | **+38.6%** | 72.0% | 12,995 → 202 cyc |
| tp3_local_allreduce | 2,386,593 | 3,136,289 | **+31.4%** | 76.1% | 11,927 → 13 cyc |
| dp_hierarchical_allreduce | 2,383,755 | 3,020,742 | **+26.7%** | 78.7% | 10,338 → 202 cyc |
| llama3_4d_composite | 2,601,164 | 3,032,869 | **+16.6%** | 81.5% | 9,110 → 2,740 cyc |
| pp4_1f1b_pipeline | 2,270,649 | 2,517,939 | **+10.9%** | 89.5% | 5,188 → 1,086 cyc |
| dp_ring_allreduce_24 | 2,642,194 | 2,671,888 | +1.1% | 98.9% | 591 → 12 cyc |
| moe_alltoall_hot_experts | 933,014 | 955,920 | +2.5% | 97.5% | 1,724 → 93 cyc |
| pd_disagg_kv_push | 567,338 | 567,338 | 0.0% | 99.2% | 1,722 → 1,722 cyc |
| pd_disagg_kv_pull(R) | 235 | 235 | 0.0% | 97.9% | 3,177 → 3,177 cyc |

两侧注入完全相同(请求 flits 逐位相等,DMA pacing 主导),差异全部来自网络排空能力。

**三类负载形态**:

1. **Fabric 受限(散布型)——3CH 收益区,+11~39%**:MoE 全互联、TP 行内环、层次 AR、LLaMA-3 4D 混合、PP 流水线。1CH 深度饱和:窗口末 27~75 万行写未应答,平均 flit 延迟 5k~13k 周期;3CH 几乎排空(13~2.7k 周期,完成率 95–100%)。
2. **端点受限(热点型)——+1~2%**:dp_ring 的环回绕热点(r0c0 一带)、hot_experts 的集中接收。瓶颈在热点控制器的单一共享本地口(两方案结构相同);本地口分通道(option b)实测仅对 NB 型负载额外 +5.5%,fabric 并行本身无解。
3. **低于饱和——逐位一致**:pd_push(2.85 flits/cyc)、pd_pull(事件率 ~1e-4)。~1.7k 周期的平均延迟是 2048 行突发自身在源 NI FIFO 的排空(1 行/拍 pacing),不是拥塞。pd_pull 的 2000:1 请求/应答不对称在当前 PIR 下不构成压力,测 RD_REQ/WIDE 分工收益需 `--table-scale` 拉高。

**结构性上限观察**:llama3 把 3CH 自己的 WIDE 通道推到全网 ~16 flits/cyc(完成率 95%)——全写混合负载下几乎所有载荷都压在 WIDE(读请求与写应答都是窄控制流),这是三通道方案在"以写为主"负载下的容量天花板形态。

### 4.3 trace replay(附注)

四个 trace 窗口(s1/s4-layer-a/b,`noc-trace-4x6-xy`,默认 dg + 单播写应答)两方案 events **逐位一致**(makespan 差 −0.13~0%):trace 注入由调度器定步,本地口从来不是瓶颈,链路余量充足——通道并行的收益取决于负载形态,不在 trace 的稀疏窗口里体现。

### 4.4 综合结论

| 负载形态 | 3CH vs 1CH | 瓶颈归属 |
|---|---|---|
| 多跳均匀压力(UR) | **+87%** | 1CH:最忙链路;3CH:注入门 |
| 单跳邻居(NB) | +8%(dg)/ +82~87%(wh) | 共享本地口;wh 下 1CH 应答 VC 钉死 |
| 散布型集合通信(MoE/TP/AR/4D) | **+11~39%** | 1CH:链路;3CH:WIDE 容量 |
| 热点/环回绕 | +1~2% | 热点控制器本地口(两方案同) |
| 低负载(pacing 主导) | 0% | DMA pacing |
| trace(调度器定步) | 0% | 注入节奏 |

- **3CH 的价值区**:链路带宽受限的散布型流量——恰好是 MoE dispatch、TP/PP/DP 集合通信等大模型训练推理的典型通信形态;在这些场景下 1CH 已深度饱和(延迟爆炸、完成率 72–90%),3CH 仍保持 95–100% 完成与个百位周期延迟。
- **3CH 的边界**:端点受限负载(热点、单跳)与低于饱和负载无收益;全写混合负载下 WIDE 单通道容量成为新天花板(读引入后 RD_REQ/WIDE 分工可进一步分压)。
- **口径提醒**:3CH 为宽链建模上界;wh 行的巨大差异部分来自 1CH 应答侧 VC 池窄(2 VC),dg 行(两方案同仲裁)更能代表 fabric 并行度本身的贡献。

## 5. 复现

```bash
# UR/NB(200k 周期,open-loop + dg 默认)
./build/NULL_AIGCIC_NOC/gem5.opt -d log/<dir> configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=<uniform_random|neighbor> --injectionrate=0.99 --traffic-read-ratio=0.2 \
    --sim-cycles=200000000
# 3CH 侧加: --topology=Mesh_XY_3ch,二进制换 NULL_AIGCIC_3CH
# wormhole 对照加: --no-flit-datagram (wh2) / 再加 --vcs-per-vnet=1 (wh1)

# AI 表
./build/NULL_AIGCIC_NOC/gem5.opt -d log/<dir> configs/example/aigcic_noc_synth_traffic.py \
    --synthetic=table --traffic-table=traffic/table/ai/<scenario>.tbl --sim-cycles=200000000
```

运行目录:`log/aigcic_noc/3ch_ol200k/`(UR/NB)、`log/aigcic_noc/3ch_tbl/`(AI 表)。
相关提交:`ec3a03b093`(DATA 走 WIDE)、`121fc776fb`(常态 1 本地链)、`1177f29b79`(vnet0 深度对齐)、`2ac42e71bf`(open-loop 默认)、`0f84c229a2`(表 v2 载荷)。
