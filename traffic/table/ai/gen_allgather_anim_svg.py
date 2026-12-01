#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""生成 All-gather(op 8)流量模式 SVG 动图(v1)。

用法:
    python3 gen_allgather_anim_svg.py                # -> allgather_traffic_anim.svg
    python3 gen_allgather_anim_svg.py out.svg

文档依据(noc-communication-patterns-reply.md, One NoC / Qwen3.5-35B-A3B):
  Q1    All-gather: 15% 通信时间 / 46.7% 字节(全表第一) / 3,493 次每步每参与者
  Q1注  每个专家的中间激活发给全部 24 个节点(占这些字节的 73%);query heads 发给 24;
        linear-attention 层的注意力输出沿行 all-gather
  Q2    组:24(专家激活/query heads);6(一行,注意力输出);
        553 B(92 B–2.1 KB);时延 0.06 µs;吞吐 ~30 GB/s @ 2.1 KB
  Q9c   一次操作里一个接收者完成最多 28 条消息(每参与者一条),典型 4×6 为 24 条
  Q10.1 网内 broadcast 是需求

动图两相位:
  相位 A(2.2–5.6s)  收端视角: 23 条编号传输(#1–#23)汇入接收者 (2,2)
                    —— 非同行/列的走 XY 折线;右侧计数器逐条累加
  相位 B(6.2–9.6s)  全域对称: 24 个节点各自将分片沿本行广播,编号 #24–#47
                    —— 人人既是源又是汇,24×23 = 552 笔/次操作
"""

import re
import sys
import xml.etree.ElementTree as ET

T = 12.0
COLS, ROWS = 6, 4
X0, Y0, DX, DY = 150, 120, 130, 112
R = 24
W, H = 920, 700
RX, RY = 2, 2                     # 相位 A 的接收者

C_AG   = "#7c3aed"                # all-gather 包(紫)
C_LAND = "#f59e0b"                # 落地闪
C_DIM  = "#cbd5e1"

def X(c): return X0 + DX * c
def Y(r): return Y0 + DY * r
def fr(t): return round(t / T, 5)

# ---- 时间轴 -------------------------------------------------------------
A0, A_STEP = 2.2, 0.10            # 相位 A: 起始 / 每笔错峰
B0, B_STEP = 6.2, 0.04            # 相位 B

out = []; add = out.append
add(f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" '
    f'width="{W}" height="{H}" preserveAspectRatio="xMidYMid meet" '
    f'font-family="Helvetica, Arial, sans-serif">')
add('  <desc>All-gather(op 8) animation: 23-message incast at one receiver, '
    'then symmetric 24-source row multicast</desc>')
add(f'  <rect width="{W}" height="{H}" fill="#ffffff"/>')
add(f'  <text x="60" y="30" font-size="18" font-weight="bold" fill="#0f172a">'
    f'All-gather(op 8)流量动图 — 24 参与者 / 553 B / 字节占比 46.7%</text>')
add(f'  <text x="60" y="52" font-size="12" fill="#64748b">'
    f'相位A: 收端视角,23 条消息汇入 (2,2)(Q9c)| 相位B: 24 个源各自沿行广播,'
    f'人人既发又收| 周期 {T:.0f}s 循环</text>')

# ---- 链路(淡) ----------------------------------------------------------
add(f'  <g stroke="{C_DIM}" stroke-width="1.5" opacity="0.75">')
for r in range(ROWS):
    for c in range(COLS - 1):
        add(f'    <line x1="{X(c)}" y1="{Y(r)}" x2="{X(c+1)}" y2="{Y(r)}"/>')
for c in range(COLS):
    for r in range(ROWS - 1):
        add(f'    <line x1="{X(c)}" y1="{Y(r)}" x2="{X(c)}" y2="{Y(r+1)}"/>')
add('  </g>')

# ---- 行列标签 ----------------------------------------------------------
for c in range(COLS):
    add(f'  <text x="{X(c)}" y="72" font-size="11" fill="#94a3b8" text-anchor="middle">col {c}</text>')
for r in range(ROWS):
    add(f'  <text x="{X0-34}" y="{Y(r)+4}" font-size="11" fill="#64748b" '
        f'text-anchor="end">row {r}</text>')

# ---- 节点 --------------------------------------------------------------
for r in range(ROWS):
    for c in range(COLS):
        rx = (r == RX and c == RY)
        add(f'  <circle cx="{X(c)}" cy="{Y(r)}" r="{R}" '
            f'fill="{"#faf5ff" if rx else "#ffffff"}" '
            f'stroke="{C_AG if rx else "#94a3b8"}" stroke-width="{3 if rx else 1.5}"/>')
for r in range(ROWS):
    for c in range(COLS):
        rx = (r == RX and c == RY)
        add(f'  <text x="{X(c)}" y="{Y(r)+4}" font-size="11" '
            f'fill="{C_AG if rx else "#475569"}" text-anchor="middle"'
            f'{" font-weight=\"bold\"" if rx else ""}>{r},{c}</text>')

add(f'  <text x="{X(RY)}" y="{Y(RX)-R-8}" font-size="11" font-weight="bold" '
    f'fill="{C_AG}" text-anchor="middle">接收者</text>')

# ---- 相位 A: 23 条汇入 --------------------------------------------------
srcs = [(r, c) for r in range(ROWS) for c in range(COLS) if not (r == RX and c == RY)]
srcs.sort(key=lambda rc: -(abs(rc[0] - RX) + abs(rc[1] - RY)))   # 远的先发,近的后发

def hops(rc): return abs(rc[0] - RX) + abs(rc[1] - RY)

transfers = []                    # (num, rc, start, end)
for i, rc in enumerate(srcs):
    h = hops(rc)
    st = A0 + A_STEP * i
    du = 0.40 + 0.11 * h
    transfers.append((i + 1, rc, st, st + du))

def pkt(n, path, w, color=C_AG, rad=10, fs=9):
    a, b = w
    return (f'  <g opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;1;1;0;0" keyTimes="0;{fr(a)};{fr(a+0.02)};{fr(b-0.02)};{fr(b)};1"/>\n'
            f'    <animateMotion dur="{T}s" repeatCount="indefinite" calcMode="linear"\n'
            f'      path="{path}" keyPoints="0;0;1;1" keyTimes="0;{fr(a)};{fr(b)};1"/>\n'
            f'    <circle r="{rad}" fill="{color}" stroke="#ffffff" stroke-width="1.5"/>\n'
            f'    <text y="{fs*0.4:.1f}" text-anchor="middle" font-size="{fs}" '
            f'font-weight="bold" fill="#ffffff">{n}</text>\n'
            f'  </g>')

for n, (r, c), a, b in transfers:
    x1, y1, x2, y2 = X(c), Y(r), X(RY), Y(RX)
    # XY 路由: 先水平到目标列,再垂直
    if r == RX:
        path = f"M {x1},{y1} L {x2},{y2}"
    else:
        path = f"M {x1},{y1} L {x2},{y1} L {x2},{y2}"
    add(pkt(n, path, (a, b)))

# 接收者: 落地环 + 计数器
for n, (r, c), a, b in transfers:
    add(f'  <circle cx="{X(RY)}" cy="{Y(RX)}" r="{R+4}" fill="none" stroke="{C_LAND}" '
        f'stroke-width="3" opacity="0">\n'
        f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
        f'      values="0;0;1;0;0" keyTimes="0;{fr(b)};{fr(b+0.06)};{fr(b+0.35)};1"/>\n'
        f'  </circle>')

arrivals = sorted(b for _, _, _, b in transfers)
for k in range(len(arrivals) + 1):
    lo = 2.0 if k == 0 else arrivals[k - 1]
    hi = arrivals[k] if k < len(arrivals) else 9.9
    add(f'  <text x="{X(RY)-R-14}" y="{Y(RX)-R-26}" font-size="13" font-weight="bold" '
        f'fill="{C_LAND}" text-anchor="end" opacity="0">'
        f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
        f'values="0;1;1;1;0;0" keyTimes="0;{fr(lo)};{fr(lo+0.0002)};{fr(hi-0.0002)};{fr(hi)};1"/>'
        f'已收到 {k}/23</text>')

# ---- 相位 B: 24 个源沿行广播 -------------------------------------------
bidx = 0
for r in range(ROWS):
    for c in range(COLS):
        n = len(srcs) + 1 + bidx
        bidx += 1
        dst_c = COLS - 1 if c < COLS // 2 else 0
        h = abs(dst_c - c)
        st = B0 + B_STEP * bidx
        du = 0.35 + 0.12 * h
        yoff = ((c % 3) - 1) * 9                     # 同行 6 笔按微小偏移错开显示
        path = f"M {X(c)},{Y(r)+yoff} L {X(dst_c)},{Y(r)+yoff}"
        add(pkt(n, path, (st, st + du), rad=9, fs=8))

# 相位 B: 行末节点"收齐"闪
for r in range(ROWS):
    for c in (0, COLS - 1):
        st = B0 + B_STEP * (ROWS * COLS) + 0.5
        add(f'  <circle cx="{X(c)}" cy="{Y(r)}" r="{R}" fill="{C_AG}" opacity="0">\n'
            f'    <animate attributeName="opacity" dur="{T}s" repeatCount="indefinite"\n'
            f'      values="0;0;0.55;0;0" keyTimes="0;{fr(st)};{fr(st+0.25)};{fr(st+0.6)};1"/>\n'
            f'  </circle>')

# ---- 账本 --------------------------------------------------------------
add('  <g font-size="12" fill="#334155">')
led = [
    ("组", "24(专家激活 / query heads);行 6(linear-attn 注意力输出)"),
    ("每次每参与者贡献", "553 B(92 B – 2.1 KB)"),
    ("接收侧", "23 条消息(Q9c;4×7 全阵列时 27 条)"),
    ("时延目标", "0.06 µs(24 节点 / 6 行组)"),
    ("字节占比", "46.7% — 全表第一,其中 73% 来自专家中间激活"),
    ("时间 / 调用", "15% 通信时间;3,493 次每步每参与者"),
    ("吞吐目标", "约 30 GB/s @ 2.1 KB,每参与者"),
]
for i, (k, v) in enumerate(led):
    y = 520 + i * 19
    add(f'    <text x="60" y="{y}" fill="#94a3b8">{k}</text>')
    add(f'    <text x="220" y="{y}" fill="#334155">{v}</text>')
add('  </g>')

# ---- 相位说明 ----------------------------------------------------------
add(f'  <text x="60" y="672" font-size="13" fill="#334155" opacity="1">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="1;1;0;0" keyTimes="0;{fr(5.9)};{fr(6.1)};1"/>'
    f'<tspan font-weight="bold">相位 A · 收端视角 #1–#23:</tspan>'
    f' 每个其他参与者各送来一条(553 B),XY 折线绕行;接收者逐条落地,'
    f'一次操作收满 23 条 → 这就是 all-gather 在接收端的签名</text>')
add(f'  <text x="60" y="672" font-size="13" fill="#334155" opacity="0">'
    f'<animate attributeName="opacity" dur="{T}s" repeatCount="indefinite" '
    f'values="0;0;1;1" keyTimes="0;{fr(6.1)};{fr(6.3)};1"/>'
    f'<tspan font-weight="bold">相位 B · 全域对称 #24–#47:</tspan>'
    f' 24 个节点同时把分片沿本行广播(网内组播,每条链路 1 份)→ '
    f'每人 1 个源 × 23 个目的 = 552 笔/次操作;字节 = 24×23×553 B ≈ 305 KB</text>')
add('</svg>')

def _selfcheck(lines):
    """SMIL 硬约束: 每个 animate 的 values/keyPoints 数量 == keyTimes 数量,
    keyTimes 单调不减、首 0 尾 1。违反则浏览器静默丢弃整个动画。"""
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
path = sys.argv[1] if len(sys.argv) > 1 else "traffic_tables/ai/allgather_traffic_anim.svg"
with open(path, "w", encoding="utf-8") as f:
    f.write(svg)
print(f"written: {path}  ({len(svg)} bytes)")
