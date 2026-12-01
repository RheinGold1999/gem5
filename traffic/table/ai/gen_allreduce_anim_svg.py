#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 All-reduce(op 6)流量模式 SVG 动图。

用法:
    python3 gen_allreduce_anim_svg.py                 # -> allreduce_traffic_anim.svg
    python3 gen_allreduce_anim_svg.py out.svg

语义(按 noc-communication-patterns-reply.md):
  Q10.1 "all-reduce (a reduce, then a broadcast back to the same group)"
  Q2   All-reduce: 4 participants (a column), 16 B, latency-only, 0.06 us
  Q1   one NoC: 12% time (all at layer entries), <0.1% bytes, 13 /step/participant

画面: 6 个列组并行(4×6 阵列),每组 = 3 笔上行归约 + 3 笔下行广播
     reduce  #6c+1..#6c+3  (蓝) 逐跳合并,结果落顶行列根
     bcast   #6c+4..#6c+6  (青) 根注入 1 份,沿列下行,每节点转发
"""

import sys
import xml.etree.ElementTree as ET

T = 11.0
COLS, ROWS = 6, 4
X0, Y0, DX, DY = 150, 120, 130, 112
R = 24
W, H = 920, 660

C_RED  = "#2563eb"
C_BC   = "#0d9488"
C_COMB = "#16a34a"
C_LAND = "#f59e0b"

def X(c): return X0 + DX * c
def Y(r): return Y0 + DY * r
def fr(t): return round(t / T, 5)

# ---- 时间轴 -------------------------------------------------------------
HOP1 = (0.5, 1.5); COMB1 = (1.5, 2.2)
HOP2 = (2.2, 3.2); COMB2 = (3.2, 3.9)
HOP3 = (3.9, 4.9); ROOT = (4.9, 5.6)
BD1  = (6.2, 7.2); BD2 = (7.2, 8.2); BD3 = (8.2, 9.2); DONE = (9.2, 9.8)

out = []; add = out.append
add(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" '
    f'width="{W}" height="{H}" preserveAspectRatio="xMidYMid meet" '
    f'font-family="Helvetica, Arial, sans-serif">')
add(f'  <desc>All-reduce(op6) animation: 6 column groups, reduce then broadcast, 4x6 array</desc>')
add(f'  <rect width="{W}" height="{H}" fill="#ffffff"/>')
add(f'  <text x="60" y="30" font-size="18" font-weight="bold" fill="#0f172a">'
    f'All-reduce(op 6) 流量动图 — 列组 4 节点,16 B,延迟主导</text>')
add(f'  <text x="60" y="52" font-size="12" fill="#64748b">'
    f'蓝 #1–#18 上行归约(逐跳合并,落顶行列根)| 青 #19–#36 下行广播(网内组播,根注入 1 份)| '
    f'周期 {T:.0f}s 循环</text>')

# ---- 列组背景框 ---------------------------------------------------------
add('  <g>')
for c in range(COLS):
    x = X(c) - R - 10; y = Y(0) - R - 10
    w = 2 * R + 20; h = DY * (ROWS - 1) + 2 * R + 20
    add(f'    <rect x="{x}" y="{y}" width="{w}" height="{h}" rx="14" '
        f'fill="#f1f5f9" stroke="#e2e8f0" stroke-width="1"/>')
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

# ---- 标签 ---------------------------------------------------------------
for c in range(COLS):
    add(f'  <text x="{X(c)}" y="74" font-size="11" fill="#94a3b8" text-anchor="middle">组 {c}</text>')
note = {0: "row 0 · 根", 1: "row 1", 2: "row 2", 3: "row 3"}
for r in range(ROWS):
    add(f'  <text x="{X0-52}" y="{Y(r)+4}" font-size="11" fill="#64748b" '
        f'text-anchor="end">{note[r]}</text>')

# ---- 节点 ---------------------------------------------------------------
for r in range(ROWS):
    for c in range(COLS):
        root = (r == 0)
        add(f'  <circle cx="{X(c)}" cy="{Y(r)}" r="{R}" fill="{"#eff6ff" if root else "#ffffff"}" '
            f'stroke="{C_RED if root else "#94a3b8"}" stroke-width="{2.5 if root else 1.5}"/>')
for r in range(ROWS):
    for c in range(COLS):
        b = ' font-weight="bold"' if r == 0 else ''
        col = C_RED if r == 0 else "#475569"
        add(f'  <text x="{X(c)}" y="{Y(r)+4}" font-size="11" fill="{col}" '
            f'text-anchor="middle"{b}>{r},{c}</text>')

# ---- 编号徽标(起点)------------------------------------------------------
def badge(x, y, s, anchor):
    return (f'  <text x="{x}" y="{y}" font-size="9" font-weight="bold" '
            f'fill="#64748b" text-anchor="{anchor}">{s}</text>')

for c in range(COLS):
    n = 6 * c
    add(badge(X(c) + 29, Y(3) + 3, f"#{n+1}", "start"))   # 归约起点 (3,c)
    add(badge(X(c) + 29, Y(2) + 3, f"#{n+2}", "start"))   # 归约起点 (2,c)
    add(badge(X(c) + 29, Y(1) + 3, f"#{n+3}", "start"))   # 归约起点 (1,c)
    add(badge(X(c) - 29, Y(0) + 3, f"#{n+4}", "end"))     # 广播起点 (0,c) 根
    add(badge(X(c) - 29, Y(1) + 3, f"#{n+5}", "end"))     # 广播转发 (1,c)
    add(badge(X(c) - 29, Y(2) + 3, f"#{n+6}", "end"))     # 广播转发 (2,c)

# ---- 闪光 ---------------------------------------------------------------
def ring(x, y, w, color=C_COMB, r=17):
    a, b = w
    return (f'  <circle cx="{x}" cy="{y}" r="{r}" fill="none" stroke="{color}" '
            f'stroke-width="3" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;1;0;0" keyTimes="0;{fr(a)};{fr(a+(b-a)*0.35)};{fr(b)};1"/>\n'
            f'  </circle>')

def land(x, y, w, color=C_LAND):
    a, b = w
    return (f'  <circle cx="{x}" cy="{y}" r="{R}" fill="{color}" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;0.75;0;0" keyTimes="0;{fr(a)};{fr(a+(b-a)*0.4)};{fr(b)};1"/>\n'
            f'  </circle>')

for c in range(COLS):
    add(ring(X(c), Y(2), COMB1))
    add(ring(X(c), Y(1), COMB2))
    add(land(X(c), Y(0), ROOT))                 # 归约结果落根
    add(ring(X(c), Y(1), BD1, C_BC))            # 广播: 节点收到并转发
    add(ring(X(c), Y(2), BD2, C_BC))
    add(land(X(c), Y(3), DONE, C_BC))           # 全员持有结果

# ---- 传输包 -------------------------------------------------------------
def pkt(n, x1, y1, x2, y2, w, color, label_color="#ffffff", extra=""):
    a, b = w
    return (f'  <g opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;1;1;0;0" keyTimes="0;{fr(a)};{fr(a+0.02)};{fr(b-0.02)};{fr(b)};1"/>\n'
            f'    <animateMotion dur="{T}s" repeatCount="indefinite" calcMode="linear"\n'
            f'      path="M {x1},{y1} L {x2},{y2}" keyPoints="0;0;1;1" '
            f'keyTimes="0;{fr(a)};{fr(b)};1"/>\n'
            f'    <circle r="10" fill="{color}" stroke="#ffffff" stroke-width="1.5"/>\n'
            f'    <text y="3.5" text-anchor="middle" font-size="9" font-weight="bold" '
            f'fill="{label_color}">{n}</text>{extra}\n'
            f'  </g>')

# 相位 1: 上行归约
for c in range(COLS):
    n = 6 * c
    add(pkt(n+1, X(c), Y(3), X(c), Y(2), HOP1, C_RED))
    add(pkt(n+2, X(c), Y(2), X(c), Y(1), HOP2, C_RED))
    add(pkt(n+3, X(c), Y(1), X(c), Y(0), HOP3, C_RED))

# 相位 2: 下行广播(根注入 1 份,逐跳转发)
for c in range(COLS):
    n = 6 * c
    add(pkt(n+4, X(c), Y(0), X(c), Y(1), BD1, C_BC))
    add(pkt(n+5, X(c), Y(1), X(c), Y(2), BD2, C_BC))
    add(pkt(n+6, X(c), Y(2), X(c), Y(3), BD3, C_BC))

# ---- 图例 ---------------------------------------------------------------
add('  <g font-size="12" fill="#334155">')
add(f'    <circle cx="70" cy="520" r="9" fill="{C_RED}"/><text x="86" y="524">上行归约(逐跳合并)</text>')
add(f'    <circle cx="270" cy="520" r="9" fill="{C_BC}"/><text x="286" y="524">下行广播(组播,每条链路 1 份)</text>')
add(f'    <circle cx="530" cy="520" r="9" fill="none" stroke="{C_COMB}" stroke-width="3"/>'
    f'<text x="546" y="524">合并</text>')
add(f'    <circle cx="610" cy="520" r="9" fill="{C_LAND}"/><text x="626" y="524">根结果就绪</text>')
add(f'    <circle cx="720" cy="520" r="9" fill="{C_BC}"/><text x="736" y="524">全员持有</text>')
add('  </g>')

# ---- 时间条 -------------------------------------------------------------
spx = 800.0 / T
add(f'  <rect x="60" y="546" width="800" height="8" rx="4" fill="#eef1f5"/>')
add(f'  <rect x="{60+spx*0.5:.1f}" y="546" width="{spx*(5.6-0.5):.1f}" height="8" rx="4" fill="{C_RED}" opacity="0.35"/>')
add(f'  <rect x="{60+spx*6.2:.1f}" y="546" width="{spx*(9.8-6.2):.1f}" height="8" rx="4" fill="{C_BC}" opacity="0.35"/>')
add(f'  <text x="60" y="572" font-size="11" fill="{C_RED}">相位1 reduce 0.5–5.6s(6 组并行)</text>')
add(f'  <text x="420" y="572" font-size="11" fill="{C_BC}">相位2 broadcast 6.2–9.8s</text>')
add(f'  <text x="700" y="572" font-size="11" fill="#94a3b8">周期 {T:.0f}s 循环</text>')

# ---- 相位说明 -----------------------------------------------------------
add(f'  <text x="60" y="604" font-size="13" fill="#334155" opacity="1">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="1;1;0;0" keyTimes="0;{fr(6.0)};{fr(6.2)};1"/>'
    f'<tspan font-weight="bold">相位 1 · reduce #1–#18:</tspan>'
    f' 列内 4 个平方和逐跳相加(#1 到 (2,c) 并入本地 → #2 上行…),结果 16 B 落顶行根</text>')
add(f'  <text x="60" y="604" font-size="13" fill="#334155" opacity="0">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="0;0;1;1" keyTimes="0;{fr(6.2)};{fr(6.4)};1"/>'
    f'<tspan font-weight="bold">相位 2 · broadcast #19–#36:</tspan>'
    f' 根注入 1 份(非 4 份单播),沿列下行,每节点收到即转发 → 4 节点同时持有结果</text>')
add(f'  <text x="60" y="630" font-size="11" fill="#94a3b8">'
    f'注:Q1 中 all-reduce 占 12% 通信时间(全部在层入口)、字节 &lt;0.1%(16 B)、'
    f'13 次/步/participant;组 = 列(4 节点),时延目标 0.06 µs;每链路仅 1 份 → 无漏斗,热点全在根的注入/接收端口</text>')
add('</svg>')

svg = "\n".join(out)
ET.fromstring(svg)
path = sys.argv[1] if len(sys.argv) > 1 else "traffic_tables/ai/allreduce_traffic_anim.svg"
with open(path, "w", encoding="utf-8") as f:
    f.write(svg)
print(f"written: {path}  ({len(svg)} bytes)")
