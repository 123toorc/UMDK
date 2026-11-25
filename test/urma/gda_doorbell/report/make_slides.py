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


# 用法：make_slides.py out.pptx [--one]；--one 只出第 1 页（不带页码）
ONE = "--one" in sys.argv[2:]

# ---------------- Slide 1 ----------------
s = prs.slides.add_slide(BLANK)
header(s, "GPU 直发 UB 门铃挂死：入站地址探测", "" if ONE else "1 / 2")

rect(s, 0.5, 1.05, 12.33, 0.62, BLUE_BG)
text(s, 0.65, 1.08, 12.1, 0.58, [[
    ("结论  ", True, BLUE, 13),
    ("GPU 发出的 48 位地址完整、正确，确实上了线，挂不挂与 bit 47 无关。门铃请求其实到了 UB 侧 BA，"
     "被 BA 判为“不支持的 CHI 请求”直接 Fatal：路由是通的，卡在 RN-I 发出的请求类型/属性。", False, DARK, 12.5),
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
    ("UB BA（CPU0 UDIE）", "FDM 证实已到达"),
    ("未命中 / 默认路由？", "上半区 · 去向待 FDM"),
]
downs = [
    ("DDR 控制器", "落空可回错误"),
    ("RC · Bus 20", "socket 0 · 保证有完成包"),
    ("BA 的 LSA 拒收", "unsupport_chi_req · Fatal"),
    ("无人应答", "≈8.39 ms 超时兜底"),
]
tgts = [
    ("0x0a0… DRAM ／ 0x7000… 空洞", "正常 ／ 快速报错，活", GREEN, GREEN_BG),
    ("0x8000_2080_0000  CX-6 BAR", "跨 socket，快速返回，活", GREEN, GREEN_BG),
    ("0xb000_0045_4000  UDMA 门铃", "GPU：BA Fatal 挂死 ／ CPU：正常", RED, RED_BG),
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
          color=edge_tone[i], dashed=(i == 3))
    arrow(s, cols["home"][0] + cols["home"][1], mid, cols["down"][0], mid,
          color=edge_tone[i], dashed=(i == 3))
    arrow(s, cols["down"][0] + cols["down"][1], mid, cols["tgt"][0], mid,
          color=GRAY if i == 2 else edge_tone[i], dashed=(i == 2))

arrow(s, cols["gpu"][0] + cols["gpu"][1], rni_y + BH / 2, cols["rp"][0], rni_y + BH / 2)
arrow(s, cols["rp"][0] + cols["rp"][1], rni_y + BH / 2, cols["rni"][0], rni_y + BH / 2)

cpu_y = 4.15
box(s, cols["rni"][0], cpu_y, cols["rni"][1], BH, "CPU 核 RN-F", "Device · NoSnp", border=BLUE, fill=BLUE_BG, sub_color=BLUE)
c = s.shapes.add_connector(MSO_CONNECTOR.ELBOW, Inches(cols["rni"][0] + cols["rni"][1]), Inches(cpu_y + BH / 2),
                           Inches(cols["home"][0]), Inches(ROW[2] + BH * 0.8))
c.line.color.rgb = BLUE
c.line.width = Pt(2)
no_shadow(c)
tail = etree.SubElement(c.line._get_or_add_ln(), qn("a:tailEnd"))
tail.set("type", "triangle")

text(s, 5.12, 4.12, 0.3, 0.3, [[("?", True, RED, 14)]], align=PP_ALIGN.CENTER)
text(s, 0.5, 4.78, 12.3, 0.3, [[
    ("实线：已验证；GPU→门铃：已到达 BA、被拒收（BMC FDM #991），门铃本身从未收到；红色虚线：上半区空洞去向未确认；"
     "蓝线：CPU 访问同一门铃，正常。", False, GRAY, 10),
]])

rows = [
    ["目标地址", "bit47", "归属", "结果", "证据"],
    ["0x0a0…", "0", "System RAM（填充页）", ("正常", GREEN, True), "数百万条 MWr64，地址与 pagemap 一致"],
    ["0x7000_0000_0000", "0", "空洞", ("活（读回错误）", GREEN, True), "190 条 MRd64 + 190 条写回"],
    ["0x8000_2080_0000", "1", "CX-6 BAR，PCI Bus 20（另一 socket）", ("活，快", GREEN, True), "197 条 MRd64；200 次读 2112 ms；读回 0xffffffff"],
    ["0xb000_0045_4000", "1", "UDMA 门铃（UB_BUS_CTL1）", ("死（BA Fatal）", RED, True), "FDM：CPU0 UDIE BA Fatal，lsa_resv_unsupport_chi_req；读写都挂"],
    ["0xc000_2080_0000", "1", "空洞（UB_BUS_CTL1 之上）", ("超时累积后死", RED, True), "55 条 MRd64、98 条写回；每次读 ≈8.39 ms；约 55 次后 MRd 消失"],
    ["0xc000_0000_0000", "1", "空洞（同上）", ("死", RED, True), "trace 待解析"],
]
table(s, 0.5, 5.1, 12.33, [1.75, 0.6, 3.1, 1.45, 5.43], rows, size=10, row_h=0.3)

# ---------------- Slide 2 ----------------
s = prs.slides.add_slide(BLANK)
header(s, "门铃：请求到了 UB 的 BA，被拒收的是 CHI 请求本身", "2 / 2")

text(s, 0.5, 1.05, 6.3, 0.3, [[("假设逐一检验", True, DARK, 13)]])
hyp = [
    ["假设", "判断", "依据"],
    ["GPU/驱动把地址截断成 47 位", ("排除", GRAY, True), "PTT 线上看到完整 bit 47"],
    ["bit 47 以上 PCIe 入站一律不通", ("排除", GRAY, True), "0x8000… 跨 socket BAR 快速返回"],
    ["RN-I 的 DAW 缺 UB 窗口（门铃）", ("排除", GRAY, True), "FDM：请求已到 CPU0 的 UB BA 才报错"],
    ["RN-I 发出的 CHI 请求类型/属性 BA 不支持", ("最可能", AMBER, True), "位名 lsa_resv_unsupport_chi_req；CPU 的 Device NoSnp 能过"],
    ["地址非法 / 鉴权 / 超时", ("排除", GRAY, True), "MAR_AUTH、TIMEOUT、ILLEGAL_ADDR、POISON 全 0"],
    ["上半区空洞与门铃同一机制", ("待查", BLUE, True), "死法不同：逐次 8.39 ms 超时 vs 一次 Fatal"],
    ["credit 超时是起因", ("后果", MID, True), "Corrected，18 s 与 2.5 min 后，在 GPU 所在 CPU1"],
]
table(s, 0.5, 1.4, 6.3, [2.55, 0.75, 3.0], hyp, size=9.5, row_h=0.42,
      tones=[None, None, None, AMBER_BG, None, None, None])

text(s, 7.15, 1.05, 5.7, 0.3, [[("推理链", True, DARK, 13)]])
reasons = [
    ("地址对，也发出去了。", "root port 上看到完整 48 位地址，GPU 和驱动没问题。"),
    ("请求到了 UB 侧，路由是通的。", "FDM #991 由 CPU0 UDIE 的 BA 报出，GPU 在 CPU1：RN-I 的 SAM/DAW 把它跨 socket 送到了 UB。"),
    ("BA 拒收的是请求本身。", "位名为“保留/不支持的 CHI 请求”，地址、鉴权、超时、毒化类寄存器全 0。"),
    ("CPU 与 GPU 发的不是同一种 CHI 请求。", "CPU 门铃映射 pgprot_noncached = Device-nGnRnE → ReadNoSnp/WriteNoSnpPtl；RN-I 按 TLP 属性转换，读写都被拒，指向两者共有的属性（可监听性 / MemAttr）。"),
    ("写什么值与挂死无关。", "第一笔就 Fatal，读也挂，载荷到不了门铃。"),
    ("空洞不能再拿来反证门铃。", "0xc000… 逐次 8.39 ms 超时、累积后挂，可能真无人认领，需该次 FDM。"),
]
for i, (h, b) in enumerate(reasons):
    y = 1.42 + i * 0.58
    text(s, 7.15, y, 0.35, 0.3, [[(str(i + 1), True, BLUE, 13)]])
    text(s, 7.5, y, 5.35, 0.6, [[(h, True, DARK, 11.5)], [(b, False, MID, 9.5)]])

rect(s, 0.5, 4.95, 6.05, 1.85, LIGHT)
text(s, 0.65, 5.0, 5.8, 1.8, [
    [("下一步（不需要再挂机）", True, DARK, 12.5)],
    [("1  查已有 PTT 里 GPU 请求的 TLP 属性：", True, DARK, 10.5),
     ("TLP DW0 的 bit 12（No Snoop）、bit 13（Relaxed Ordering）。NS=0 时 RN-I 多半发可监听请求。", False, MID, 10.5)],
    [("2  调另外两次的 FDM：", True, DARK, 10.5),
     ("0xc000_2080_0000（也是 BA 位 2 = 同一机制；无 BA 记录 = 真未命中）和 0x8000_2080_0000（应无 Fatal）。", False, MID, 10.5)],
])

rect(s, 6.78, 4.95, 6.05, 1.85, AMBER_BG)
text(s, 6.93, 5.0, 5.8, 1.8, [
    [("要问固件的问题", True, DARK, 12.5)],
    [("1  ", True, AMBER, 10.5), ("BA 的 LSA 接受哪些 CHI 请求（opcode、MemAttr、SnpAttr、Order、size）？lsa_resv_unsupport_chi_req 指的是哪个字段？", False, DARK, 10.5)],
    [("2  ", True, AMBER, 10.5), ("a0 RC 的 RN-I 把入站 MRd/MWr（NS=0 与 NS=1）转成什么 CHI 请求？能否对 UB 窗口强制 Device/NoSnp？", False, DARK, 10.5)],
    [("3  ", True, AMBER, 10.5), ("BA 收到不支持的请求为什么直接 Fatal，而不是回 NDERR 让 RC 报 UR？", False, DARK, 10.5)],
])

text(s, 0.5, 6.9, 12.33, 0.5, [[
    ("注：FDM 只覆盖 2026-11-17 14:16 那次门铃挂死（读/写未知）；位名语义来自固件寄存器名，ubus 驱动不解码此位"
     "（memory.c 只解码 STATUS_3 的 18–31 位）；8.39 ms 基于“DW7 为 ns 增量”的假设；仅测一张卡、一个 root port。", False, GRAY, 9),
]])

out = sys.argv[1]
if ONE:
    sldIdLst = prs.slides._sldIdLst
    for sid in list(sldIdLst)[1:]:
        prs.part.drop_rel(sid.rId)
        sldIdLst.remove(sid)
prs.save(out)
print("saved", out)
