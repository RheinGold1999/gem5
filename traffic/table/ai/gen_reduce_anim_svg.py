#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 Reduce(op 4)流量模式 SVG 动图(v1)。

用法:
    python3 gen_reduce_anim_svg.py            # 写出 reduce_traffic_anim.svg
    python3 gen_reduce_anim_svg.py out.svg    # 指定输出路径

观看: 用浏览器打开 SVG(纯 SMIL 动画,Chrome/Edge/Firefox 均支持,无需 JS)。

画面内容(noc-communication-patterns-reply.md, One NoC / Qwen3.5-35B-A3B):
  相位 1  列归约族: 部分和沿列上行,逐跳网内合并,结果落顶行列根
          —— 6 个列组并行(4×6 阵列 → 6 列),每列 3 笔传输,编号 #1–#18
  相位 2  合并树族: 行内小树(full-attn,每 token 一棵、512 B)
          —— 示例 2 棵(row1 / row3),每棵 5 笔,编号 #19–#28
  每笔传输: 彩色编号小圆沿链路移动;起点处有灰色徽标,落点处有"落点"标签;
  中间节点到达时闪绿环 = 与本地部分和合并,下一编号从该节点继续上行。
"""

import sys
import xml.etree.ElementTree as ET

T = 11.0                      # 动画周期(秒),循环播放
COLS, ROWS = 6, 4             # 4×6 逻辑阵列: 6 个列组(每列 4 节点)
X0, Y0, DX, DY = 150, 120, 130, 112
R = 24                        # 节点半径
W, H = 920, 650

C_COL  = "#2563eb"            # 列归约包(蓝)
C_TREE = "#ea580c"            # 合并树包(橙)
C_COMB = "#16a34a"            # 逐跳合并闪光(绿)
C_LAND = "#f59e0b"            # 落点闪光(琥珀)

def X(c): return X0 + DX * c
def Y(r): return Y0 + DY * r
def fr(t): return round(t / T, 5)   # 秒 → 周期分数

# ---- 时间轴(秒)-------------------------------------------------------
HOP1 = (0.5, 1.6); COMB1 = (1.6, 2.3)     # 相位 1: 第 1 跳 / 在 (2,c) 合并
HOP2 = (2.3, 3.4); COMB2 = (3.4, 4.1)     #        第 2 跳 / 在 (1,c) 合并
HOP3 = (4.1, 5.2); LAND = (5.2, 5.9)      #        第 3 跳 / 顶行落点
TL1  = (6.3, 7.3); CT   = (7.3, 7.9)      # 相位 2: 树第 1 层 / 中间合并
TL2  = (7.9, 8.9); MRG  = (8.9, 9.5)      #        树第 2 层 / 树根落点

out = []
add = out.append

add(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" '
    f'width="{W}" height="{H}" preserveAspectRatio="xMidYMid meet" '
    f'font-family="Helvetica, Arial, sans-serif">')
add(f'  <desc>Reduce(op4) traffic animation: column reduces #1-#18 + sample merge trees #19-#28, 4x6 array</desc>')
add(f'  <rect width="{W}" height="{H}" fill="#ffffff"/>')

# ---- 标题 ---------------------------------------------------------------
add(f'  <text x="60" y="30" font-size="18" font-weight="bold" fill="#0f172a">'
    f'Reduce(op 4) 流量动图 · v1 — 4×6 逻辑阵列,逐跳合并</text>')
add(f'  <text x="60" y="52" font-size="12" fill="#64748b">'
    f'蓝色 #1–#18 列归约(6 列并行,每列 3 笔)| 橙色 #19–#28 合并树(示例 2 棵)| '
    f'周期 {T:.0f}s 循环;编号 = 传输顺序,灰徽标 = 起点</text>')

# ---- 链路 ---------------------------------------------------------------
add('  <g stroke="#d7dee8" stroke-width="2">')
for r in range(ROWS):
    for c in range(COLS - 1):
        add(f'    <line x1="{X(c)}" y1="{Y(r)}" x2="{X(c+1)}" y2="{Y(r)}"/>')
for c in range(COLS):
    for r in range(ROWS - 1):
        add(f'    <line x1="{X(c)}" y1="{Y(r)}" x2="{X(c)}" y2="{Y(r+1)}"/>')
add('  </g>')

# ---- 行/列标签 ----------------------------------------------------------
for c in range(COLS):
    add(f'  <text x="{X(c)}" y="76" font-size="11" fill="#94a3b8" text-anchor="middle">col {c}</text>')
row_note = {0: "row 0 · 顶行=列归约根", 1: "row 1", 2: "row 2", 3: "row 3"}
for r in range(ROWS):
    add(f'  <text x="{X0-34}" y="{Y(r)+4}" font-size="11" fill="#64748b" '
        f'text-anchor="end">{row_note[r]}</text>')

# ---- 节点 ---------------------------------------------------------------
add('  <g>')
for r in range(ROWS):
    for c in range(COLS):
        root = (r == 0)
        fill = "#eff6ff" if root else "#f8fafc"
        stroke = C_COL if root else "#94a3b8"
        sw = "2.5" if root else "1.5"
        add(f'    <circle cx="{X(c)}" cy="{Y(r)}" r="{R}" fill="{fill}" '
            f'stroke="{stroke}" stroke-width="{sw}"/>')
for r in range(ROWS):
    for c in range(COLS):
        bold = ' font-weight="bold"' if r == 0 else ''
        color = C_COL if r == 0 else "#475569"
        add(f'    <text x="{X(c)}" y="{Y(r)+4}" font-size="11" fill="{color}" '
            f'text-anchor="middle"{bold}>{r},{c}</text>')
add('  </g>')

# ---- 起点徽标(灰字)/ 落点标签 -------------------------------------------
def badge(x, y, s, anchor="start"):
    return (f'  <text x="{x}" y="{y}" font-size="10" font-weight="bold" '
            f'fill="#64748b" text-anchor="{anchor}">{s}</text>')

for c in range(COLS):                                   # 列归约: 每列 3 笔的起点
    add(badge(X(c) + 30, Y(3) + 4, f"#{3*c+1}"))
    add(badge(X(c) + 30, Y(2) + 4, f"#{3*c+2}"))
    add(badge(X(c) + 30, Y(1) + 4, f"#{3*c+3}"))
for c in range(COLS):                                   # 列归约落点: 顶行
    add(badge(X(c), Y(0) - 14, "落点", "middle"))
tree_rows = {1: [("#19", 0), ("#20", 5), ("#21", 3), ("#22", 1), ("#23", 4)],
             3: [("#24", 0), ("#25", 5), ("#26", 3), ("#27", 1), ("#28", 4)]}
for r, items in tree_rows.items():                      # 合并树起点(节点左侧)
    for s, c in items:
        add(badge(X(c) - 30, Y(r) + 4, s, "end"))
for r in (1, 3):                                        # 合并树落点(右上斜标)
    add(badge(X(2) + 32, Y(r) - 16, "落点", "start"))

# ---- 落点/合并闪光 -------------------------------------------------------
def land(x, y, w):
    a, b = w
    return (f'  <circle cx="{x}" cy="{y}" r="{R}" fill="{C_LAND}" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;0.8;0;0" keyTimes="0;{fr(a)};{fr(a+(b-a)*0.4)};{fr(b)};1"/>\n'
            f'  </circle>')

def ring(x, y, w):
    a, b = w
    return (f'  <circle cx="{x}" cy="{y}" r="17" fill="none" stroke="{C_COMB}" '
            f'stroke-width="3" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;1;0;0" keyTimes="0;{fr(a)};{fr(a+(b-a)*0.35)};{fr(b)};1"/>\n'
            f'  </circle>')

for c in range(COLS):
    add(ring(X(c), Y(2), COMB1))    # (2,c) 合并
    add(ring(X(c), Y(1), COMB2))    # (1,c) 合并
    add(land(X(c), Y(0), LAND))     # 顶行落点
for r in (1, 3):
    add(ring(X(1), Y(r), CT))       # (r,1) 中间合并
    add(ring(X(4), Y(r), CT))       # (r,4) 中间合并
    add(land(X(2), Y(r), MRG))      # (r,2) 树根落点

# ---- 编号传输包 -----------------------------------------------------------
def pkt(n, x1, y1, x2, y2, w, color):
    a, b = w
    return (f'  <g opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
            f'calcMode="linear"\n'
            f'      values="0;0;1;1;0;0" '
            f'keyTimes="0;{fr(a)};{fr(a+0.02)};{fr(b-0.02)};{fr(b)};1"/>\n'
            f'    <animateMotion dur="{T}s" repeatCount="indefinite" calcMode="linear"\n'
            f'      path="M {x1},{y1} L {x2},{y2}" keyPoints="0;0;1;1" '
            f'keyTimes="0;{fr(a)};{fr(b)};1"/>\n'
            f'    <circle r="11" fill="{color}" stroke="#ffffff" stroke-width="1.5"/>\n'
            f'    <text y="4" text-anchor="middle" font-size="11" font-weight="bold" '
            f'fill="#ffffff">{n}</text>\n'
            f'  </g>')

# 相位 1: 列归约,每列 3 笔(#3c+1 … #3c+3),6 列并行
for c in range(COLS):
    n = 3 * c
    add(pkt(n + 1, X(c), Y(3), X(c), Y(2), HOP1, C_COL))   # (3,c)→(2,c)
    add(pkt(n + 2, X(c), Y(2), X(c), Y(1), HOP2, C_COL))   # (2,c)→(1,c)
    add(pkt(n + 3, X(c), Y(1), X(c), Y(0), HOP3, C_COL))   # (1,c)→(0,c)

# 相位 2: 合并树 2 棵(树根 (1,2) / (3,2));叶→中间→根
tree_edges = {1: [("#19", 0, 1), ("#20", 5, 4), ("#21", 3, 4),
                  ("#22", 1, 2), ("#23", 4, 2)],
              3: [("#24", 0, 1), ("#25", 5, 4), ("#26", 3, 4),
                  ("#27", 1, 2), ("#28", 4, 2)]}
for r in (1, 3):
    for i, (s, src, dst) in enumerate(tree_edges[r]):
        win = TL1 if i < 3 else TL2
        n = int(s[1:])
        add(pkt(n, X(src), Y(r), X(dst), Y(r), win, C_TREE))

# ---- 图例 ----------------------------------------------------------------
add('  <g font-size="12" fill="#334155">')
add(f'    <circle cx="70"  cy="518" r="9" fill="{C_COL}"/>'
    f'<text x="86"  y="522">列归约传输(部分和 512 B–5.5 KB)</text>')
add(f'    <circle cx="380" cy="518" r="9" fill="{C_TREE}"/>'
    f'<text x="396" y="522">合并树传输(512 B/棵)</text>')
add(f'    <circle cx="580" cy="518" r="9" fill="none" stroke="{C_COMB}" stroke-width="3"/>'
    f'<text x="596" y="522">逐跳合并</text>')
add(f'    <circle cx="690" cy="518" r="9" fill="{C_LAND}"/>'
    f'<text x="706" y="522">结果就绪(落点)</text>')
add('  </g>')

# ---- 时间条(静态分段)----------------------------------------------------
spx = 800.0 / T                                  # 每秒像素
add(f'  <rect x="60" y="546" width="800" height="8" rx="4" fill="#eef1f5"/>')
add(f'  <rect x="{60+spx*0.5:.1f}" y="546" width="{spx*(5.2-0.5):.1f}" height="8" '
    f'rx="4" fill="{C_COL}" opacity="0.35"/>')
add(f'  <rect x="{60+spx*6.3:.1f}" y="546" width="{spx*(9.5-6.3):.1f}" height="8" '
    f'rx="4" fill="{C_TREE}" opacity="0.35"/>')
add(f'  <text x="60" y="572" font-size="11" fill="{C_COL}">'
    f'相位1 列归约 0.5–5.9s(6 列并行)</text>')
add(f'  <text x="480" y="572" font-size="11" fill="{C_TREE}">'
    f'相位2 合并树 6.3–9.5s</text>')
add(f'  <text x="700" y="572" font-size="11" fill="#94a3b8">周期 {T:.0f}s 循环</text>')

# ---- 相位说明(随相位切换)-------------------------------------------------
add(f'  <text x="60" y="604" font-size="13" fill="#334155" opacity="1">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="1;1;0;0" keyTimes="0;{fr(6.1)};{fr(6.3)};1"/>'
    f'<tspan font-weight="bold">相位 1 · 列归约 #1–#18:</tspan>'
    f' 部分和沿列上行,逐跳合并(#1 抵达 (2,c) 与本地相加 → #2 再上行),'
    f'最终在顶行 (0,c) 与本地相加,结果就绪</text>')
add(f'  <text x="60" y="604" font-size="13" fill="#334155" opacity="0">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="0;0;1;1" keyTimes="0;{fr(6.3)};{fr(6.5)};1"/>'
    f'<tspan font-weight="bold">相位 2 · 合并树 #19–#28:</tspan>'
    f' 行内小树(示例 2 棵;真实部署每层数百棵、每 token 一棵、512 B):'
    f'叶 → 中间合并 → 树根</text>')
add(f'  <text x="60" y="628" font-size="11" fill="#94a3b8">'
    f'注:4×6 阵列 → 6 个列组并行(非 4);网内合并使每条链路只承载 1 条消息'
    f'(对比单播到根,根邻跳省 3×);徽标 = 起点,落点 = 归约结果持有者</text>')
add('</svg>')

svg = "\n".join(out)
ET.fromstring(svg)                               # XML 合法性校验
path = sys.argv[1] if len(sys.argv) > 1 else "traffic_tables/ai/reduce_traffic_anim.svg"
with open(path, "w", encoding="utf-8") as f:
    f.write(svg)
print(f"written: {path}  ({len(svg)} bytes)")
