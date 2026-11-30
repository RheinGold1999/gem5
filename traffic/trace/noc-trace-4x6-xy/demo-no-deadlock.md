# 演示记录:serial 复制 + tap 真实化下的多方向并发流动(供死锁讨论)

> **历史记录(不可复现)**:copy-leg `--trace-mcast-replication` 已删除。
> 配置(当时):`--vcs-per-vnet=2 --router-latency=1 --trace-mcast-replication=serial`
> `--trace-tap-real=true`(默认),窗口 s1-layer-a,repeat=1。
> 结果:正常完成(2 137 000 ticks),无死锁;逐链路 flit 与 `links.csv` 76 条
> 零差异;`reconcile_event_log.py` A–F 全 PASS。
> 日志:`log/aigcic_noc/trace/demo_final/`(events.txt 为逐事件记录)。

## 场景:m00180(A14,354 B = 3 flit)经过 r2c4

r2c4 在 ~381 000 tick 同时发生:

| 动作 | 方向/端口 | 证据(events.txt) |
|---|---|---|
| m00180 主流已到达并 tap 交付 | **Local → dir**(真实 eject) | `381000 TAP_LOCAL rec865 @r20`(实际事件时刻 377 000) |
| E 腿(t000907,r2c4→r2c5)由 tester 注入 | Local-in 注入 → East 出 | `381000 ISSUE rec907 leg` |
| N 腿(t000908,r2c4→r1c4)由 tester 注入 | Local-in 注入 → North 出 | `381000 ISSUE rec908 leg` |
| (S 腿 t000909 由 r2c4 的另一分叉承担) | South | 同组 |

随后数拍:rec907 在 r2c4 HOOK → TAP_LOCAL(r2c5 也是 dst)→ REWRITE 继续东行;
rec908 北行交付……即 **同一时刻同一 router 上,东向、北向的 multicast 腿
与向 dir 的 local 交付并行流动**,直至窗口结束无一卡死。

## 关键前提(为什么这里不死锁)

1. **vcs_per_vnet=2**:tap 副本(local 腿)与网内腿不共享同一个 VC
   —— vcs=1 时会死锁(实测:s1-layer-a serial + tap-real @722k 停滞,
   25 条 rec 卡住;正是"一个包同时等 local 口与网口"的两阶段保留)。
   因此 tap-real 已加门禁:要求 `--vcs-per-vnet>=2`,否则 driver fatal。
2. **serial 的逐拍授予**:每拍每 VC 只请求一条腿,跨维扇出(混轴)在
   serial 下不复制(回退 tester leg),不存在两维合取等待;
   parallel 档则必须靠偶/奇 VC 类分离(见 spec §11.3)。
3. **XY 单调**:所有网内腿方向满足 row→col 单向,F17 编译期把关。

## 给同事的复现/排查建议

若其环境发生死锁,请确认三件事(死锁的三个必要条件):
1. `vcs_per_vnet` 是否 ≥2(=1 时 tap-real 必死锁,driver 现在会拒绝);
2. 是否在同一 burst 上同时等待 local 口与网口(跨维扇出的 flit 级复制);
3. 其 trace 是否存在 col→row 转弯或同轴折返(等效于旧的 col-first trace,
   在无类机制下单类信道依赖图有环)。
