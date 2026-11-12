# trace 回放性能报告 —— `noc-trace-4x6-xy`(当前默认 trace)

> 报告配置:**当前默认**(2025-11-07 起):`vcs_per_vnet=2`、
> `router_latency=2`、`--trace-mcast-replication=serial`、
> `--trace-tap-real=true`(tap 副本真实穿越 Local 口)。与历史报告
> (`../noc-trace-4x6/trace-replay-perf-report.md`,vcs=1/latency=1/off/
> 虚拟 tap)不可直接对比,复现历史数字需显式传旧参数(见 AGENTS.md §6)。

## 1. 基线 makespan(repeat=1,cycles)

| 窗口 | makespan |
|---|---|
| s1-layer-a | 2 456 000 |
| s1-layer-b | 2 089 000 |
| s4-layer-a | 7 082 000 |
| s4-layer-b | 6 360 000 |

验收(每个配置):`trace replay complete`、逐链路 flit vs `links.csv`
**76 条零差异**、`reconcile_event_log.py` A–F **全 PASS**。

## 2. buffer-size-per-vc 与 vcs-per-vnet 扫描(baseline: buffers=4 / vcs=2)

makespan(cycles,repeat=1,serial + tap-real):

| 配置 | s1-a | s1-b | s4-a | s4-b | 相对 baseline |
|---|---|---|---|---|---|
| **baseline: buffers=4, vcs=2** | 2456 | 2089 | 7082 | 6360 | 1.00 |
| buffers-per-vc=1 | 4815 | 4232 | 16523 | 15173 | 1.96–2.39× |
| buffers-per-vc=2 | 3087 | 2655 | 9713 | 8898 | 1.26–1.40× |
| buffers-per-vc=8 | 2394 | 2036 | 6576 | 5971 | 0.93–0.97× |
| buffers-per-vc=16 | 2397 | 2039 | 6605 | 5985 | 0.93–0.98× |
| vcs-per-vnet=4 | 2206 | 1869 | 6514 | 5906 | 0.89–0.93× |
| vcs-per-vnet=8 | 2184 | 1881 | 6500 | 5896 | 0.89–0.93× |

### 2.1 为什么 baseline 比旧报告慢?(1895 → 2456,+30%)

**不可直比**——两份报告差了三件事。逐项归因(s1-a,实测):

| 配置 | s1-a (cyc) | 差异来源 |
|---|---|---|
| 旧报告 baseline(旧 trace + 规则 a/b + 分段引擎) | 1895 | 基准 |
| 新引擎 + 旧 trace,vcs=1 lat=1 off | **死锁**(11 条 rec 卡住) | 旧 trace 的 306 处 col→row 弯在无类机制下单类 CDG 有环(F17 门禁存在的原因);vcs=1 不可运行 |
| 新引擎 + 旧 trace,vcs=2 lat=1 off | 2103 | **引擎差 +11%**:规则 a/b(组串行纪律,占旧 makespan 的 40%+)被 after-only 取代、弯从 EJECT 变网内 REWRITE 等的**净效应** |
| 新引擎 + 新 trace,vcs=1 lat=1 off | 2333 | **trace 重生成 +11%**:XY 化消除了重复双流与 col-first 路径,链路总量下降但交付点分布改变(makespan 由关键路径决定,非总流量) |
| 新报告 baseline(vcs=2 lat=2 serial) | 2456 | **router_latency 1→2 +5.3%**:每跳 +1 拍 × 平均 3–4 跳 ≈ +3–4 cyc/流 |

结论:**不是性能回退**,是四个正交变化的叠加。旧数字只有在旧 trace
+ 旧参数(`--require-xy=off --vcs-per-vnet=1 --router-latency=1
--trace-mcast-replication=off`)下可复现(需 vcs≥2 才能完成,见上表
第二行);新 trace 的公平对比对象是新引擎下的旧 trace,而非旧报告。

### 2.2 扫描形状与历史的一致性

| 维度 | 旧报告(vcs=1/lat=1/off) | 本报告(vcs=2/lat=2/serial) |
|---|---|---|
| buffer=1 的代价 | 2.12–2.57× | **1.96–2.39×**(略缓——router 2 拍流水稀释了信用往返的空泡) |
| buffer=8/16 的收益 | 0.95–0.98×(几乎饱和) | **0.93–0.97×**,且 buffer=16 无进一步收益(同饱和点) |
| vcs=4/8 的收益 | 0.93–0.96× | **0.89–0.93×**(更陡——类模式下每类深度翻倍,行/列各自吸收 credit 往返) |
| 饱和点 | buffer=8 / vcs=4 附近 | buffer=8 / vcs=4 附近(形状一致) |

结论:扫描形状与历史一致(1 槽深缓冲是主要瓶颈,2 槽显著改善,
8 槽后饱和;VC 数量在 4 之后边际收益消失),绝对数值因配置不同
不可直比;若需同口径对比须传旧参数重跑。

### 2.2 口径说明

- local 口(tap 副本、merge/after-hold 的 EJECT、terminal eject)不进
  `links.csv` 口径,逐链路对账不受影响;
- 所有扫描配置的 inter-router 链路 flit 总量与 baseline 完全相同
  (13633/11920/47636/42904)——**扫描改变的是时序,不是流量**;
- `reconcile_event_log.py` A–F 对 28/28 个 (配置, 窗口) 组合全 PASS。
