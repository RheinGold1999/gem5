# trace 回放性能报告 —— `noc-trace-4x6-xy`(当前默认 trace)

> 报告配置:**历史配置**(2025-11-07,copy-leg 时代):`vcs_per_vnet=2`、
> `router_latency=2`、`--trace-mcast-replication=serial`、
> `--trace-tap-real=true`(tap 副本真实穿越 Local 口)。该机制已删除,数字
> 不可用当前 build 复现;当前默认见 `trace-replay-spec.md` §11.9。与历史报告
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

**不可直比**——两份报告差了四件事。逐项归因(s1-a,实测;归因实验必须
固定 `--no-trace-tap-real`,否则 tap 真实化的代价会混入):

| 配置 | s1-a (cyc) | 差异来源 |
|---|---|---|
| 旧报告 baseline(旧 trace + 规则 a/b + 旧引擎) | 1895 | 基准 |
| 新引擎 + 旧 trace,vcs=2 lat=1 off,**虚拟 tap** | **1959** | **引擎净差 +3.4%**(注入纪律/调度器逐字相同;hook 行为差仅来自 XY 转弯 REWRITE、F16 衔接边等) |
| 新引擎 + 旧 trace,vcs=2 lat=1 off,真实 tap | 2103 | **tap 真实化 +7.5%**(相对上行):144 个 tap 副本真实穿越 local 口,与网内流量争用本地 NI 出口 |
| 新引擎 + 新 trace,vcs=2 lat=1 off,虚拟 tap | 2333 | **trace 重生成 +19%**:XY 化改变交付点分布与关键路径(makespan 由关键路径决定,非总流量) |
| 新报告 baseline(vcs=2 lat=2 serial) | 2456 | **latency 1→2 +5.3%** 与 serial 复制(−3.5%)的混合净效应 |

交叉验证:`final_s1-layer-a`(规则 a/b 时代引擎,**同旧 trace、同 vcs=2**)
rep1 makespan = 1911 cyc,与旧报告 1895 一致(±1%),锚定了归因基线。

初版归因曾把引擎差算成 +11%——那是把 tap 真实化的代价(当时默认已开)
误算进了引擎演进;固定 tap 口径后修正为 +3.4%。另发现:**旧 trace 在当前
引擎 vcs=1 下死锁**(306 处 col→row 弯在无类机制下单类 CDG 有环,F17 门禁
存在的原因),vcs≥2 才能运行。

结论:**不是性能回退**,是四个正交变化的叠加。tap 真实化是有意为之的
保真度提升,其代价(+7.5%)是"真实 dir 负载"的一部分——旧报告的 1895
建立在虚拟投递(少 17.6% 字节的 local 口流量)之上,本不可比。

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
