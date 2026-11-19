import sys
from pptx import Presentation
from pptx.util import Inches, Pt
from pptx.dml.color import RGBColor
from pptx.enum.shapes import MSO_SHAPE, MSO_CONNECTOR
from pptx.enum.text import PP_ALIGN, MSO_ANCHOR
from pptx.enum.dml import MSO_LINE
from pptx.oxml.ns import qn
from lxml import etree

FONT = "Microsoft YaHei"
GREEN = RGBColor(0x2E, 0x7D, 0x32)
RED = RGBColor(0xC6, 0x28, 0x28)
BLUE = RGBColor(0x15, 0x65, 0xC0)
AMBER = RGBColor(0xB2, 0x6A, 0x00)
GRAY = RGBColor(0x75, 0x75, 0x75)
DARK = RGBColor(0x21, 0x21, 0x21)
MID = RGBColor(0x55, 0x55, 0x55)
LIGHT = RGBColor(0xF4, 0xF5, 0xF7)
WHITE = RGBColor(0xFF, 0xFF, 0xFF)
GREEN_BG = RGBColor(0xE8, 0xF5, 0xE9)
RED_BG = RGBColor(0xFD, 0xEC, 0xEA)
BLUE_BG = RGBColor(0xE8, 0xF0, 0xFB)
AMBER_BG = RGBColor(0xFF, 0xF4, 0xE0)

prs = Presentation()
prs.slide_width = Inches(13.333)
prs.slide_height = Inches(7.5)
BLANK = prs.slide_layouts[6]


def no_shadow(shp):
    st = shp._element.find(qn("p:style"))
    if st is not None:
        shp._element.remove(st)
    sppr = shp._element.spPr
    if sppr.find(qn("a:effectLst")) is None:
        etree.SubElement(sppr, qn("a:effectLst"))


def set_font(run, size, bold=False, color=DARK):
    run.font.name = FONT
    run.font.size = Pt(size)
    run.font.bold = bold
    run.font.color.rgb = color
    rpr = run._r.get_or_add_rPr()
    ea = rpr.find(qn("a:ea"))
    if ea is None:
        ea = etree.SubElement(rpr, qn("a:ea"))
    ea.set("typeface", FONT)


def text(slide, x, y, w, h, parts, size=12, align=PP_ALIGN.LEFT, anchor=MSO_ANCHOR.TOP):
    """parts: list of paragraphs; each paragraph is list of (text, bold, color[, size])."""
    tb = slide.shapes.add_textbox(Inches(x), Inches(y), Inches(w), Inches(h))
    tf = tb.text_frame
    tf.word_wrap = True
    tf.vertical_anchor = anchor
    tf.margin_left = tf.margin_right = Inches(0.04)
    tf.margin_top = tf.margin_bottom = Inches(0.02)
    for i, para in enumerate(parts):
        p = tf.paragraphs[0] if i == 0 else tf.add_paragraph()
        p.alignment = align
        p.space_after = Pt(3)
        for seg in para:
            t, b, c = seg[0], seg[1], seg[2]
            s = seg[3] if len(seg) > 3 else size
            r = p.add_run()
            r.text = t
            set_font(r, s, b, c)
    return tb


def box(slide, x, y, w, h, title, sub=None, border=GRAY, fill=WHITE, sub_color=MID, title_size=11, sub_size=9.5):
    shp = slide.shapes.add_shape(MSO_SHAPE.ROUNDED_RECTANGLE, Inches(x), Inches(y), Inches(w), Inches(h))
    shp.adjustments[0] = 0.12
    shp.fill.solid()
    shp.fill.fore_color.rgb = fill
    shp.line.color.rgb = border
    shp.line.width = Pt(1.25)
    no_shadow(shp)
    tf = shp.text_frame
    tf.word_wrap = True
    tf.vertical_anchor = MSO_ANCHOR.MIDDLE
    tf.margin_left = tf.margin_right = Inches(0.06)
    tf.margin_top = tf.margin_bottom = Inches(0.02)
    p = tf.paragraphs[0]
    p.alignment = PP_ALIGN.CENTER
    r = p.add_run()
    r.text = title
    set_font(r, title_size, True, DARK)
    if sub:
        p2 = tf.add_paragraph()
        p2.alignment = PP_ALIGN.CENTER
        r2 = p2.add_run()
        r2.text = sub
        set_font(r2, sub_size, False, sub_color)
    return shp


def arrow(slide, x1, y1, x2, y2, color=GRAY, dashed=False, width=1.5, elbow=True):
    kind = MSO_CONNECTOR.ELBOW if elbow and abs(y1 - y2) > 0.01 else MSO_CONNECTOR.STRAIGHT
    c = slide.shapes.add_connector(kind, Inches(x1), Inches(y1), Inches(x2), Inches(y2))
    c.line.color.rgb = color
    c.line.width = Pt(width)
    if dashed:
        c.line.dash_style = MSO_LINE.DASH
    no_shadow(c)
    ln = c.line._get_or_add_ln()
    tail = etree.SubElement(ln, qn("a:tailEnd"))
    tail.set("type", "triangle")
    tail.set("w", "med")
    tail.set("h", "med")
    return c


def rect(slide, x, y, w, h, fill, line=None):
    shp = slide.shapes.add_shape(MSO_SHAPE.RECTANGLE, Inches(x), Inches(y), Inches(w), Inches(h))
    shp.fill.solid()
    shp.fill.fore_color.rgb = fill
    if line is None:
        shp.line.fill.background()
    else:
        shp.line.color.rgb = line
        shp.line.width = Pt(0.75)
    no_shadow(shp)
    return shp


def header(slide, title, page):
    text(slide, 0.5, 0.28, 11.3, 0.6, [[(title, True, DARK, 22)]])
    text(slide, 11.8, 0.36, 1.05, 0.4, [[(page, False, GRAY, 11)]], align=PP_ALIGN.RIGHT)
    line = slide.shapes.add_connector(MSO_CONNECTOR.STRAIGHT, Inches(0.5), Inches(0.92), Inches(12.83), Inches(0.92))
    line.line.color.rgb = RGBColor(0xDD, 0xDD, 0xDD)
    line.line.width = Pt(1)
    no_shadow(line)


def table(slide, x, y, w, col_w, rows, size=10, row_h=0.3, tones=None):
    nrows, ncols = len(rows), len(rows[0])
    gt = slide.shapes.add_table(nrows, ncols, Inches(x), Inches(y), Inches(w), Inches(row_h * nrows)).table
    for j, cw in enumerate(col_w):
        gt.columns[j].width = Inches(cw)
    for i in range(nrows):
        gt.rows[i].height = Inches(row_h)
        for j in range(ncols):
            cell = gt.cell(i, j)
            val = rows[i][j]
            color = DARK
            bold = i == 0
            if isinstance(val, tuple):
                val, color, bold = val
            cell.text = ""
            tf = cell.text_frame
            tf.word_wrap = True
            cell.margin_left = cell.margin_right = Inches(0.06)
            cell.margin_top = cell.margin_bottom = Inches(0.02)
            cell.vertical_anchor = MSO_ANCHOR.MIDDLE
            r = tf.paragraphs[0].add_run()
            r.text = val
            set_font(r, size, bold, WHITE if i == 0 else color)
            cell.fill.solid()
            if i == 0:
                cell.fill.fore_color.rgb = RGBColor(0x37, 0x47, 0x4F)
            else:
                tone = tones[i - 1] if tones else None
                cell.fill.fore_color.rgb = tone if tone is not None else (WHITE if i % 2 else LIGHT)
    tbl_pr = gt._tbl.tblPr
    style = tbl_pr.find(qn("a:tableStyleId"))
    if style is None:
        style = etree.SubElement(tbl_pr, qn("a:tableStyleId"))
    style.text = "{5940675A-B579-460E-94D1-54222C63F5DA}"
    return gt


# ---------------- Slide 1 ----------------
s = prs.slides.add_slide(BLANK)
header(s, "GPU 直发 UB 门铃挂死：入站地址探测", "1 / 2")

rect(s, 0.5, 1.05, 12.33, 0.62, BLUE_BG)
text(s, 0.65, 1.08, 12.1, 0.58, [[
    ("结论  ", True, BLUE, 13),
    ("GPU 发出的 48 位地址完整、正确，确实上了线。挂不挂与 bit 47 无关，取决于地址落到谁手里："
     "落到 DDR / PCIe RC 的都活，落到 UB 侧或上半区空洞的都死。", False, DARK, 12.5),
]], anchor=MSO_ANCHOR.MIDDLE)

text(s, 0.5, 1.78, 6, 0.3, [[("访问路径：每个地址最终落到哪里", True, DARK, 13)]])

ROW = [2.2, 2.85, 3.5, 4.15]
BH = 0.52
cols = dict(gpu=(0.5, 1.15), rp=(1.85, 1.45), rni=(3.55, 1.6), home=(5.45, 1.75), down=(7.5, 1.85), tgt=(9.65, 3.18))


def cx(c):
    return cols[c][0], cols[c][1]


rni_y = (ROW[1] + ROW[2]) / 2
g = box(s, *[cols["gpu"][0], rni_y], cols["gpu"][1], BH, "MetaX GPU", "a1:00.0")
rp = box(s, cols["rp"][0], rni_y, cols["rp"][1], BH, "Root Port", "a0:08.0 · PTT 抓包点")
rni = box(s, cols["rni"][0], rni_y, cols["rni"][1], BH, "RN-I（PCIe 入口）", "查自己的 DAW/SAM", border=DARK)

homes = [
    ("HN-F（内存 Home）", "一致性 · 带 SLC"),
    ("HN-I（PCIe）", "经片间链路"),
    ("HN-I（UB 侧）", "GPU 能否到达？"),
    ("未命中 / 默认路由", "上半区"),
]
downs = [
    ("DDR 控制器", "落空可回错误"),
    ("RC · Bus 20", "socket 0 · 保证有完成包"),
    ("UB decoder", "MATT 表 · 只按 PA 查"),
    ("无人应答", "≈8.39 ms 超时兜底"),
]
tgts = [
    ("0x0a0… DRAM ／ 0x7000… 空洞", "正常 ／ 快速报错，活", GREEN, GREEN_BG),
    ("0x8000_2080_0000  CX-6 BAR", "跨 socket，快速返回，活", GREEN, GREEN_BG),
    ("0xb000_0045_4000  UDMA 门铃", "GPU：挂死 ／ CPU：正常", RED, RED_BG),
    ("0xc000…  空洞", "读每次超时，累积后挂死", RED, RED_BG),
]
edge_tone = [GREEN, GREEN, RED, RED]

for i in range(4):
    y = ROW[i]
    box(s, cols["home"][0], y, cols["home"][1], BH, *homes[i])
    box(s, cols["down"][0], y, cols["down"][1], BH, *downs[i])
    t, sub, c, bg = tgts[i]
    box(s, cols["tgt"][0], y, cols["tgt"][1], BH, t, sub, border=c, fill=bg, sub_color=c)
    mid = y + BH / 2
    arrow(s, cols["rni"][0] + cols["rni"][1], rni_y + BH / 2, cols["home"][0], mid,
          color=edge_tone[i], dashed=(i == 2))
    arrow(s, cols["home"][0] + cols["home"][1], mid, cols["down"][0], mid,
          color=GRAY if i == 2 else edge_tone[i])
    arrow(s, cols["down"][0] + cols["down"][1], mid, cols["tgt"][0], mid,
          color=GRAY if i == 2 else edge_tone[i])

arrow(s, cols["gpu"][0] + cols["gpu"][1], rni_y + BH / 2, cols["rp"][0], rni_y + BH / 2)
arrow(s, cols["rp"][0] + cols["rp"][1], rni_y + BH / 2, cols["rni"][0], rni_y + BH / 2)

cpu_y = 4.15
box(s, cols["rni"][0], cpu_y, cols["rni"][1], BH, "CPU 核 RN-F", "查 CPU 侧 DAW/SAM", border=BLUE, fill=BLUE_BG, sub_color=BLUE)
c = s.shapes.add_connector(MSO_CONNECTOR.ELBOW, Inches(cols["rni"][0] + cols["rni"][1]), Inches(cpu_y + BH / 2),
                           Inches(cols["home"][0]), Inches(ROW[2] + BH * 0.8))
c.line.color.rgb = BLUE
c.line.width = Pt(2)
no_shadow(c)
tail = etree.SubElement(c.line._get_or_add_ln(), qn("a:tailEnd"))
tail.set("type", "triangle")

text(s, 5.2, 3.18, 0.3, 0.3, [[("?", True, RED, 14)]], align=PP_ALIGN.CENTER)
text(s, 0.5, 4.78, 12.3, 0.3, [[
    ("实线：已验证；红色虚线：GPU 去 UB 门铃的路径（推断没打通）；蓝线：CPU 访问同一门铃，正常。", False, GRAY, 10),
]])

rows = [
    ["目标地址", "bit47", "归属", "结果", "证据"],
    ["0x0a0…", "0", "System RAM（填充页）", ("正常", GREEN, True), "数百万条 MWr64，地址与 pagemap 一致"],
    ["0x7000_0000_0000", "0", "空洞", ("活（读回错误）", GREEN, True), "190 条 MRd64 + 190 条写回"],
    ["0x8000_2080_0000", "1", "CX-6 BAR，PCI Bus 20（另一 socket）", ("活，快", GREEN, True), "197 条 MRd64；200 次读 2112 ms；读回 0xffffffff"],
    ["0xb000_0045_4000", "1", "UDMA 门铃（UB_BUS_CTL1）", ("死", RED, True), "读：先超时后挂；写：立刻挂"],
    ["0xc000_2080_0000", "1", "空洞（UB_BUS_CTL1 之上）", ("超时累积后死", RED, True), "55 条 MRd64、98 条写回；每次读 ≈8.39 ms；约 55 次后 MRd 消失"],
    ["0xc000_0000_0000", "1", "空洞（同上）", ("死", RED, True), "trace 待解析"],
]
table(s, 0.5, 5.1, 12.33, [1.75, 0.6, 3.1, 1.45, 5.43], rows, size=10, row_h=0.3)

# ---------------- Slide 2 ----------------
s = prs.slides.add_slide(BLANK)
header(s, "为什么最可能是 PCIe 入口的 DAW 缺 UB 窗口", "2 / 2")

text(s, 0.5, 1.05, 6.3, 0.3, [[("假设逐一检验", True, DARK, 13)]])
hyp = [
    ["假设", "判断", "依据"],
    ["GPU/驱动把地址截断成 47 位", ("排除", GRAY, True), "PTT 线上看到完整 bit 47"],
    ["bit 47 以上 PCIe 入站一律不通", ("排除", GRAY, True), "0x8000… 跨 socket BAR 快速返回"],
    ["RN-I 的 DAW 缺 UB 窗口", ("最可能", AMBER, True), "唯一能解释全部 6 个现象（右侧）"],
    ["请求形状/内存属性 UB 不收", ("较低", MID, True), "128B 读、Normal-NC 解释不了空洞同样挂死"],
    ["UB 按来源/安全属性拒绝", ("低", MID, True), "decoder 只按 PA 查表；GPU 与 CPU 同为 NS"],
    ["超时后 RAS/错误处理累积致死", ("待查", BLUE, True), "解释“怎么死”，与 DAW 不冲突"],
]
table(s, 0.5, 1.4, 6.3, [2.45, 0.8, 3.05], hyp, size=10, row_h=0.42,
      tones=[None, None, AMBER_BG, None, None, None])

text(s, 7.15, 1.05, 5.7, 0.3, [[("推理链", True, DARK, 13)]])
reasons = [
    ("地址对，也发出去了。", "root port 上看到完整 48 位地址，GPU 和驱动没问题。"),
    ("RN-I 与 CHI 机制是好的。", "0x8000… 一路经 CHI、片间链路到 RC 全程正常，RN-I 表里有 RC 窗口。"),
    ("同一门铃 CPU 能写、GPU 不能。", "UB decoder 只按 PA 查 MATT、不看来源，GPU 请求若到达会被同样翻译。"),
    ("门铃与上半区空洞死法完全相同。", "都是读等约 8.39 ms 超时、累积后挂；在 RN-I 看来两者都是“未命中”。"),
    ("下半区空洞活，上半区空洞死。", "未命中走内存侧默认路由：2^47 以下能解码回错，以上无人回话。"),
    ("其他假设都解释不全。", "属性解释不了空洞；按来源拒绝与 decoder 只按 PA 查表矛盾。"),
]
for i, (h, b) in enumerate(reasons):
    y = 1.42 + i * 0.58
    text(s, 7.15, y, 0.35, 0.3, [[(str(i + 1), True, BLUE, 13)]])
    text(s, 7.5, y, 5.35, 0.6, [[(h, True, DARK, 11.5)], [(b, False, MID, 10)]])

rect(s, 0.5, 4.95, 6.05, 1.85, LIGHT)
text(s, 0.65, 5.0, 5.8, 1.8, [
    [("下一步：坐实 DAW", True, DARK, 12.5)],
    [("1  UB decoder 探针：", True, DARK, 10.5),
     ("挑一个会触发 “decoder event, input addr out of range” 的 UB 窗口地址，CPU 先读确认有事件，再让 GPU 读。有事件 = GPU 到了 UB；无事件且超时 = DAW 缺窗口。", False, MID, 10.5)],
    [("2  CPU 读 0xc000_2080_0000：", True, DARK, 10.5),
     ("CPU 立刻报错而 GPU 要等超时，说明两侧表不同。", False, MID, 10.5)],
    [("3  核对 0x8000… 那次 MRd 的 len：", True, DARK, 10.5),
     ("也是 128B 则请求形状不是问题。", False, MID, 10.5)],
])

rect(s, 6.78, 4.95, 6.05, 1.85, AMBER_BG)
text(s, 6.93, 5.0, 5.8, 1.8, [
    [("要问固件的问题", True, DARK, 12.5)],
    [("1  ", True, AMBER, 10.5), ("CPU 侧 DAW 有 0xb000_0000_0000 起的 UB 窗口，PCIe 入口（RN-I）的 DAW 里有没有？", False, DARK, 10.5)],
    [("2  ", True, AMBER, 10.5), ("RN-I 未命中且地址 ≥ 2^47 时默认送到哪个 Home？≈8.39 ms 超时由哪个部件给出？", False, DARK, 10.5)],
    [("3  ", True, AMBER, 10.5), ("补上 UB 窗口后，GPU 的写进 UB 时内存属性是 Device 还是 Normal-NC？", False, DARK, 10.5)],
])

text(s, 0.5, 6.9, 12.33, 0.5, [[
    ("注：8.39 ms 基于“PTT 8DW 包 DW7 为距上一包的 ns 增量”的假设，尚未用正常 trace 对照；仅测一张卡、一个 root port；"
     "0x8000… 未证明真正跨片（也可能本地回 UR），但都属快速应答，不影响结论。", False, GRAY, 9),
]])

out = sys.argv[1]
prs.save(out)
print("saved", out)
