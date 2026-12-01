#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 Reduce-scatter(op 5)流量模式 SVG 动图。

用法:
    python3 gen_reducescatter_anim_svg.py             # -> reducescatter_traffic_anim.svg
    python3 gen_reducescatter_anim_svg.py out.svg

文档依据(noc-communication-patterns-reply.md, One NoC / Qwen3.5-35B-A3B):
  Q1    Reduce-scatter: 10% 通信时间 / 14.5% 字节 / 160 次每步每参与者
  Q1注   "the input projections of the attention layers, each participant receiving
         its own heads' share"  → 全部 40 个 attention 层的输入投影
  Q2    组 = 列(4 节点);8 KB(6–8 KB,全表最大);时延 0.04 µs;吞吐 ~80 GB/s
  EP 部署表中此行空白 → 该操作是 one-NoC 头部放置专属

动图两相位(6 个列组并行):
  相位1 上行归约 #1–#18   每跳载全向量 V,逐跳合并
  相位2 下行回散 #19–#36  逐跳丢片: 3片/¾V → 2片/½V → 1片/¼V
                           每节点收到即持有自己那片 s{r}
  包半径编码片数 —— 看体积逐跳变小就是 reduce-scatter 的签名。
"""

import re
import sys
import xml.etree.ElementTree as ET

T = 12.0
COLS, ROWS = 6, 4
X0, Y0, DX, DY = 150, 120, 130, 112
R = 24
W, H = 920, 700

C_UP   = "#2563eb"          # 上行归约(蓝)
C_DN   = "#db2777"          # 下行回散(品红)
C_KEEP = "#16a34a"          # 本地持有某片(绿)
C_LAND = "#f59e0b"

def X(c): return X0 + DX * c
def Y(r): return Y0 + DY * r
def fr(t): return round(t / T, 5)

# ---- 时间轴 -------------------------------------------------------------
UP   = [(0.5, 1.4), (1.9, 2.8), (3.3, 4.2)]          # 3 跳上行,每跳全量
UMER = [(1.4, 1.9), (2.8, 3.3), (4.2, 4.8)]          # 每跳落地后的合并
DN   = [(6.0, 7.0), (7.4, 8.4), (8.8, 9.8)]          # 3 跳下行,逐跳变细
DN_KEEP = [(7.0, 7.35), (8.4, 8.75), (9.8, 10.3)]    # 收端持有自己那片
ROOT_KEEP = (4.8, 5.5)                                # 根持有 s0
ALL_HAVE  = (10.5, 11.2)

# 每跳承载片数: 上行只送节点以下的贡献, 下行只送节点以上的贡献
#  上行 3片(s0,s1,s2) → 2片(s0,s1) → 1片(s0);node 0 集齐 s0
#  下行 3片(s1,s2,s3) → 2片(s2,s3) → 1片(s3);node 1/2/3 依次集齐 s1/s2/s3
#  链路字节 1.5V + 1.5V = 3V
UP_SLICES = [3, 2, 1]
DN_SLICES = [3, 2, 1]

out = []; add = out.append
add(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" '
    f'width="{W}" height="{H}" preserveAspectRatio="xMidYMid meet" '
    f'font-family="Helvetica, Arial, sans-serif">')
add('  <desc>Reduce-scatter(op 5) animation: 6 column groups, full-vector reduce up, '
    'then thinning scatter down (4/3/2/1 slices)</desc>')
add(f'  <rect width="{W}" height="{H}" fill="#ffffff"/>')
add(f'  <text x="60" y="30" font-size="18" font-weight="bold" fill="#0f172a">'
    f'Reduce-scatter(op 5)流量动图 — 列组 4 节点 / 8 KB / 逐跳变细</text>')
add(f'  <text x="60" y="52" font-size="12" fill="#64748b">'
    f'蓝 #1–#18 上行: 节点的贡献上行、途经节点并入自己的贡献| 品红 #19–#36 下行: 上方贡献下传| '
    f'两相都逐跳变细(3→2→1 片)| 周期 {T:.0f}s 循环</text>')

# ---- 列组背景 -----------------------------------------------------------
add('  <g>')
for c in range(COLS):
    add(f'    <rect x="{X(c)-R-10}" y="{Y(0)-R-10}" width="{2*R+20}" '
        f'height="{DY*(ROWS-1)+2*R+20}" rx="14" fill="#f1f5f9" stroke="#e2e8f0"/>')
add('  </g>')

# ---- 链路 ---------------------------------------------------------------
add('  <g stroke="#cbd5e1" stroke-width="2">')
for r in range(ROWS):
    for c in range(COLS - 1):
        add(f'    <line x1="{X(c)}" y1="{Y(r)}" x2="{X(c+1)}" y2="{Y(r)}"/>')
for c in range(COLS):
    for r in range(ROWS - 1):
        add(f'    <line x1="{X(c)}" y1="{Y(r)}" x2="{X(c)}" y2="{Y(r+1)}"/>')
add('  </g>')

# ---- 行列标签 ----------------------------------------------------------
for c in range(COLS):
    add(f'  <text x="{X(c)}" y="74" font-size="11" fill="#94a3b8" text-anchor="middle">组 {c}</text>')
for r in range(ROWS):
    add(f'  <text x="{X0-50}" y="{Y(r)+4}" font-size="11" fill="#64748b" '
        f'text-anchor="end">row {r}</text>')

# ---- 节点(标注其持有的切片 s{r})--------------------------------------
for r in range(ROWS):
    for c in range(COLS):
        add(f'  <circle cx="{X(c)}" cy="{Y(r)}" r="{R}" fill="#ffffff" '
            f'stroke="#94a3b8" stroke-width="1.5"/>')
for r in range(ROWS):
    for c in range(COLS):
        add(f'  <text x="{X(c)}" y="{Y(r)-2}" font-size="10" fill="#475569" '
            f'text-anchor="middle">{r},{c}</text>')
        add(f'  <text x="{X(c)}" y="{Y(r)+11}" font-size="9" fill="#94a3b8" '
            f'text-anchor="middle">s{r}</text>')

# ---- 起点徽标 ----------------------------------------------------------
def badge(x, y, s, anchor, color="#64748b", size=9, bold="bold"):
    return (f'  <text x="{x}" y="{y}" font-size="{size}" font-weight="{bold}" '
            f'fill="{color}" text-anchor="{anchor}">{s}</text>')

for c in range(COLS):
    n = 6 * c
    add(badge(X(c) + 29, Y(3) + 4, f"#{n+1}", "start"))
    add(badge(X(c) + 29, Y(2) + 4, f"#{n+2}", "start"))
    add(badge(X(c) + 29, Y(1) + 4, f"#{n+3}", "start"))
    add(badge(X(c) - 29, Y(0) - 16, f"#{n+4}", "end", C_DN, 8))
    add(badge(X(c) - 29, Y(1) + 16, f"#{n+5}", "end", C_DN, 8))
    add(badge(X(c) - 29, Y(2) + 16, f"#{n+6}", "end", C_DN, 8))

# ---- 闪光 --------------------------------------------------------------
def ring(x, y, w, color=C_KEEP, r=17):
    a, b = w
    return (f'  <circle cx="{x}" cy="{y}" r="{r}" fill="none" stroke="{color}" '
            f'stroke-width="3" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;1;0;0" keyTimes="0;{fr(a)};{fr(a+(b-a)*0.35)};{fr(b)};1"/>\n'
            f'  </circle>')

def land(x, y, w, color=C_LAND, r=R):
    a, b = w
    return (f'  <circle cx="{x}" cy="{y}" r="{r}" fill="{color}" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;0.7;0;0" keyTimes="0;{fr(a)};{fr(a+(b-a)*0.4)};{fr(b)};1"/>\n'
            f'  </circle>')

for c in range(COLS):
    add(ring(X(c), Y(2), UMER[0]))
    add(ring(X(c), Y(1), UMER[1]))
    add(land(X(c), Y(0), ROOT_KEEP))          # 根持有 s0
    add(ring(X(c), Y(1), DN_KEEP[0]))         # s1 就位
    add(ring(X(c), Y(2), DN_KEEP[1]))         # s2 就位
    add(land(X(c), Y(3), DN_KEEP[2], C_KEEP)) # s3 就位
    add(land(X(c), Y(0), ALL_HAVE, C_KEEP, r=R))  # 全员持有(相位收尾)

# ---- 传输包(半径 ∝ 片数)----------------------------------------------
def radius(ns): return 7.0 + 1.1 * ns      # 1片→8.1  4片→11.4

def pkt(n, x1, y1, x2, y2, w, color, ns):
    a, b = w
    rad = radius(ns)
    fs = 7.5 if ns <= 2 else 8
    return (f'  <g opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;1;1;0;0" keyTimes="0;{fr(a)};{fr(a+0.02)};{fr(b-0.02)};{fr(b)};1"/>\n'
            f'    <animateMotion dur="{T}s" repeatCount="indefinite" calcMode="linear"\n'
            f'      path="M {x1},{y1} L {x2},{y2}" keyPoints="0;0;1;1" '
            f'keyTimes="0;{fr(a)};{fr(b)};1"/>\n'
            f'    <circle r="{rad:.1f}" fill="{color}" stroke="#ffffff" stroke-width="1.4"/>\n'
            f'    <text y="3" text-anchor="middle" font-size="{fs}" font-weight="bold" '
            f'fill="#ffffff">{n}</text>\n'
            f'  </g>')

for c in range(COLS):
    n = 6 * c
    for i, (a, b) in enumerate(UP):                       # 上行: (3,c)→(2,c)→(1,c)→(0,c)
        add(pkt(n + 1 + i, X(c), Y(3 - i), X(c), Y(2 - i), (a, b), C_UP, UP_SLICES[i]))
    for i, (a, b) in enumerate(DN):                       # 下行: (0,c)→(1,c)→(2,c)→(3,c)
        add(pkt(n + 4 + i, X(c), Y(i), X(c), Y(i + 1), (a, b), C_DN, DN_SLICES[i]))

# ---- 片数图例(半径标尺)------------------------------------------------
add('  <g font-size="11" fill="#475569">')
add(f'    <text x="60" y="470" font-size="12" font-weight="bold" fill="#0f172a">'
    f'包半径编码承载的片数(每片 = ¼V ≈ 2 KB) — 两相都逐跳丢一片</text>')
for i, ns in enumerate([4, 3, 2, 1]):
    cx = 90 + i * 150
    add(f'    <circle cx="{cx}" cy="498" r="{radius(ns):.1f}" fill="{C_DN}" '
        f'stroke="#ffffff" stroke-width="1.4"/>')
    bytes_s = {4: "全量 V ≈ 8 KB", 3: "¾V ≈ 6 KB", 2: "½V ≈ 4 KB", 1: "¼V ≈ 2 KB"}[ns]
    add(f'    <text x="{cx+22}" y="495" font-size="11" fill="#475569">{ns} 片</text>')
    add(f'    <text x="{cx+22}" y="510" font-size="10" fill="#94a3b8">{bytes_s}</text>')
add('  </g>')

# ---- 账本 --------------------------------------------------------------
add('  <g font-size="12" fill="#334155">')
led = [
    ("组", "列:4 个节点 → 每人留自己 heads 的那 1/4 片"),
    ("消息", "8 KB(6–8 KB)— 全表最大;吞吐模式 ×8 = 64 KB"),
    ("时延 / 吞吐", "0.04 µs(3 跳)/ 约 80 GB/s @ 8 KB"),
    ("占比", "10% 通信时间 / 14.5% 字节(带宽倾向)"),
    ("调用", "160 次每步每参与者;位置 = 每层入口(40 个 attention 层)"),
    ("EP 部署", "该行空白 —— one-NoC 头部放置专属,8 卡专家并行不需要"),
]
for i, (k, v) in enumerate(led):
    y = 552 + i * 21
    add(f'    <text x="60" y="{y}" fill="#94a3b8">{k}</text>')
    add(f'    <text x="190" y="{y}" fill="#334155">{v}</text>')
add('  </g>')

# ---- 相位说明 ----------------------------------------------------------
add(f'  <text x="60" y="682" font-size="12.5" fill="#334155" opacity="1">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="1;1;0;0" keyTimes="0;{fr(5.7)};{fr(5.9)};1"/>'
    f'<tspan font-weight="bold">相位 1 · 上行 #1–#18:</tspan>'
    f' 节点把「自己对上方各片的贡献」上传(#1 载 s0,s1,s2),途经节点并入自己的贡献后就只剩更少的片;'
    f' 节点 0 集齐 s0 即持有</text>')
add(f'  <text x="60" y="682" font-size="12.5" fill="#334155" opacity="0">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="0;0;1;1" keyTimes="0;{fr(5.9)};{fr(6.1)};1"/>'
    f'<tspan font-weight="bold">相位 2 · 下行 #19–#36:</tspan>'
    f' 上方各节点「对下方各片的贡献」沿列下传(#19 载 s1,s2,s3),节点收到自己那片就停、其余继续下;'
    f' 链路字节 ¾V+½V+¼V ×2 = 3V</text>')
add('</svg>')

def _selfcheck(lines):
    errs = []
    for ln in lines:
        if "<animate" not in ln:
            continue
        kt = re.search(r'keyTimes="([^"]*)"', ln)
        vs = re.search(r'values="([^"]*)"', ln)
        kp = re.search(r'keyPoints="([^"]*)"', ln)
        if not kt:
            continue
        times = [float(x) for x in kt.group(1).split(";")]
        cnt = len((vs or kp).group(1).split(";"))
        if len(times) != cnt:
            errs.append(f"len mismatch {len(times)} vs {cnt}: {ln.strip()[:70]}")
        elif times[0] != 0 or abs(times[-1] - 1) > 1e-9:
            errs.append(f"endpoints: {ln.strip()[:70]}")
        elif any(b < a for a, b in zip(times, times[1:])):
            errs.append(f"non-monotonic: {ln.strip()[:70]}")
    return errs

errs = _selfcheck(out)
if errs:
    raise SystemExit("SMIL 自检失败:\n" + "\n".join(errs[:10]))

svg = "\n".join(out)
ET.fromstring(svg)
path = sys.argv[1] if len(sys.argv) > 1 else \
    "traffic_tables/ai/reducescatter_traffic_anim.svg"
with open(path, "w", encoding="utf-8") as f:
    f.write(svg)
print(f"written: {path}  ({len(svg)} bytes)")
