from pptx import Presentation
from pptx.util import Inches, Pt, Emu
from pptx.dml.color import RGBColor
from pptx.enum.shapes import MSO_SHAPE
from pptx.enum.text import PP_ALIGN, MSO_ANCHOR

FONT = "微软雅黑"
NAVY = RGBColor(0x1F, 0x3A, 0x5F)
BLUE = RGBColor(0x2E, 0x75, 0xB6)
LIGHT = RGBColor(0xEA, 0xF1, 0xF8)
GREEN = RGBColor(0x2E, 0x8B, 0x57)
GREEN_BG = RGBColor(0xE6, 0xF4, 0xEA)
ORANGE = RGBColor(0xC5, 0x6A, 0x00)
ORANGE_BG = RGBColor(0xFD, 0xF1, 0xE1)
GRAY = RGBColor(0x59, 0x59, 0x59)
WHITE = RGBColor(0xFF, 0xFF, 0xFF)

prs = Presentation()
prs.slide_width = Inches(13.333)
prs.slide_height = Inches(7.5)
BLANK = prs.slide_layouts[6]


def text(slide, x, y, w, h, runs, size=16, color=GRAY, bold=False, align=PP_ALIGN.LEFT,
         anchor=MSO_ANCHOR.TOP):
    """runs: str, or list of paragraphs; each paragraph is str or list of (text, opts) tuples."""
    tb = slide.shapes.add_textbox(x, y, w, h)
    tf = tb.text_frame
    tf.word_wrap = True
    tf.vertical_anchor = anchor
    tf.margin_left = tf.margin_right = Inches(0.05)
    paras = runs if isinstance(runs, list) else [runs]
    for i, p in enumerate(paras):
        para = tf.paragraphs[0] if i == 0 else tf.add_paragraph()
        para.alignment = align
        parts = p if isinstance(p, list) else [(p, {})]
        for t, opt in parts:
            r = para.add_run()
            r.text = t
            r.font.name = FONT
            r.font.size = Pt(opt.get("size", size))
            r.font.bold = opt.get("bold", bold)
            r.font.color.rgb = opt.get("color", color)
    return tb


def box(slide, x, y, w, h, fill, line=None, shape=MSO_SHAPE.ROUNDED_RECTANGLE):
    s = slide.shapes.add_shape(shape, x, y, w, h)
    s.fill.solid()
    s.fill.fore_color.rgb = fill
    if line is None:
        s.line.fill.background()
    else:
        s.line.color.rgb = line
        s.line.width = Pt(1.25)
    s.shadow.inherit = False
    if shape == MSO_SHAPE.ROUNDED_RECTANGLE:
        s.adjustments[0] = 0.12
    return s


def header(slide, title, sub):
    bar = box(slide, 0, 0, prs.slide_width, Inches(1.05), NAVY, shape=MSO_SHAPE.RECTANGLE)
    text(slide, Inches(0.5), Inches(0.12), Inches(12.3), Inches(0.6), title, size=28,
         color=WHITE, bold=True)
    text(slide, Inches(0.5), Inches(0.6), Inches(12.3), Inches(0.4), sub, size=14,
         color=RGBColor(0xC9, 0xD6, 0xE8))


def arrow(slide, x, y, w, h, color=BLUE):
    a = slide.shapes.add_shape(MSO_SHAPE.RIGHT_ARROW, x, y, w, h)
    a.fill.solid()
    a.fill.fore_color.rgb = color
    a.line.fill.background()
    a.shadow.inherit = False


# ---------------- 第 1 页：测试流程 ----------------
s = prs.slides.add_slide(BLANK)
header(s, "UDMA 写 GPU 显存保序验证 —— 测试流程",
       "问题：\u201c写完了\u201d的信号到达时，数据是否已经全部落进 GPU 显存？  校验：读整块数据逐字比对，任何一个字是旧的即判乱序")

UDMA_C = RGBColor(0x7F, 0x8C, 0x9D)
CPU_C = BLUE
GPU_C = GREEN
NEG_C = ORANGE
actor = {"U": UDMA_C, "C": CPU_C, "G": GPU_C, "X": NEG_C}

lanes = [
    ("CPU-read", "GDR RDMA", BLUE, [
        ("U", "UDMA\n写数据"), ("U", "硬件写\n完成通知"), ("C", "CPU\n看到完成通知"),
        ("C", "CPU\n读显存校验")]),
    ("CPU-write", "GDR RDMA\nNCCL 代理方式", BLUE, [
        ("U", "UDMA\n写数据"), ("U", "硬件写\n完成通知"), ("C", "CPU\n看到完成通知"),
        ("C", "CPU\n写门铃"), ("G", "GPU\n看到门铃"), ("G", "GPU\n读显存校验")]),
    ("GPU-direct", "IBGDA\nNVSHMEM 方式", BLUE, [
        ("U", "UDMA\n写数据"), ("U", "UDMA 紧接着\n写标志位"), ("G", "GPU\n看到标志位"),
        ("G", "GPU\n读显存校验")]),
    ("neg\n负对照", "验证检测有效", ORANGE, [
        ("U", "UDMA\n写数据"), ("C", "CPU 不等通知\n立刻写门铃"), ("G", "GPU\n看到门铃"),
        ("G", "GPU\n读显存校验"), ("X", "读到旧数据\n= 检测有效")]),
]
lx, lw = Inches(0.45), Inches(1.85)
sx, sw, aw = Inches(2.5), Inches(1.53), Inches(0.24)
y, lh, lg = Inches(1.35), Inches(1.05), Inches(0.22)
for name, maps, col, steps in lanes:
    box(s, lx, y, lw, lh, col)
    text(s, lx, y + Inches(0.08), lw, Inches(0.55), name.split("\n"), size=17, color=WHITE,
         bold=True, align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
    text(s, lx, y + Inches(0.6), lw, Inches(0.42), maps.split("\n"), size=10,
         color=RGBColor(0xE8, 0xEE, 0xF5), align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
    for k, (who, label) in enumerate(steps):
        x = sx + k * (sw + aw)
        c = actor[who]
        box(s, x, y + Inches(0.08), sw, lh - Inches(0.16), c)
        text(s, x, y + Inches(0.08), sw, lh - Inches(0.16), label.split("\n"), size=13,
             color=WHITE, bold=True, align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
        if k < len(steps) - 1:
            arrow(s, x + sw + Inches(0.03), y + lh / 2 - Inches(0.12), aw - Inches(0.06),
                  Inches(0.24), RGBColor(0xA6, 0xA6, 0xA6))
    y += lh + lg

# 图例 + 一句话区别
ly = Inches(6.35)
for lx2, who, label in ((0.45, "U", "网卡 UDMA 硬件"), (2.5, "C", "CPU"), (3.5, "G", "GPU")):
    box(s, Inches(lx2), ly + Inches(0.06), Inches(0.32), Inches(0.24), actor[who])
    text(s, Inches(lx2 + 0.38), ly, Inches(1.6), Inches(0.36), label, size=12, color=GRAY,
         anchor=MSO_ANCHOR.MIDDLE)
text(s, Inches(4.6), ly - Inches(0.05), Inches(8.3), Inches(0.5),
     [[("区别：", {"bold": True, "color": NAVY}),
       ("CPU 自己读  /  CPU 通知 GPU 读  /  GPU 自己发现、自己读", {})]],
     size=13, color=GRAY, anchor=MSO_ANCHOR.MIDDLE)
text(s, Inches(0.45), Inches(6.95), Inches(12.4), Inches(0.35),
     "环境：MetaX GPU，PCIe Gen5 x16，UDMA 环回，约 50 GB/s 满带宽；每种流程连续跑 60 秒，每轮 8MB",
     size=12, color=GRAY)

# ---------------- 第 2 页：结论 ----------------
s = prs.slides.add_slide(BLANK)
header(s, "结论：信号到达时，数据已全部落地 —— 保序成立",
       "约 177 万轮、累计约 14 TB 数据，逐字校验，0 错误")

cols = [Inches(3.3), Inches(4.4), Inches(2.3), Inches(2.4)]
heads = ["通知方式", "对应做法", "校验轮数", "结果"]
tx, ty, hh, rh = Inches(0.6), Inches(1.35), Inches(0.5), Inches(0.62)
x = tx
for c, h in zip(cols, heads):
    box(s, x, ty, c - Inches(0.05), hh, NAVY, shape=MSO_SHAPE.RECTANGLE)
    text(s, x, ty, c - Inches(0.05), hh, h, size=15, color=WHITE, bold=True,
         align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
    x += c
data = [
    ("neg 负对照", "验证检测手段", "—", "抓到错 ✔ 检测有效", ORANGE, ORANGE_BG),
    ("CPU-read", "GDR RDMA", "33.8 万", "0 错误 ✔", GREEN, GREEN_BG),
    ("CPU-write", "GDR RDMA（NCCL 代理方式）", "89.5 万", "0 错误 ✔", GREEN, GREEN_BG),
    ("GPU-direct", "IBGDA（NVSHMEM 方式）", "54.0 万", "0 错误 ✔", GREEN, GREEN_BG),
]
for i, row in enumerate(data):
    y = ty + hh + Inches(0.06) + i * (rh + Inches(0.06))
    fg, bg = row[4], row[5]
    x = tx
    for j, c in enumerate(cols):
        box(s, x, y, c - Inches(0.05), rh, bg if j == 3 else LIGHT, shape=MSO_SHAPE.RECTANGLE)
        text(s, x, y, c - Inches(0.05), rh, row[j], size=16,
             color=fg if j == 3 else NAVY, bold=(j in (0, 3)),
             align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
        x += c

# 三条结论
ky = Inches(4.75)
points = [
    ("1", "两类保序手段都成立",
     "GDR RDMA（CPU 代理）和 IBGDA（GPU 直接轮询）都无需额外 flush，信号到即可读"),
    ("2", "GPU 读前需做一次系统级同步",
     "否则 GPU 会读到自己缓存里的旧值 —— 属于编程规范，不是乱序"),
    ("3", "适用范围",
     "环回验证了 UDMA → PCIe → 显存 这一段；跨机还依赖 UB 网络按序交付，或开启保序属性"),
]
for i, (n, head, body) in enumerate(points):
    y = ky + i * Inches(0.78)
    c = s.shapes.add_shape(MSO_SHAPE.OVAL, Inches(0.6), y + Inches(0.06), Inches(0.5),
                           Inches(0.5))
    c.fill.solid()
    c.fill.fore_color.rgb = BLUE
    c.line.fill.background()
    c.shadow.inherit = False
    text(s, Inches(0.6), y + Inches(0.06), Inches(0.5), Inches(0.5), n, size=18, color=WHITE,
         bold=True, align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
    text(s, Inches(1.3), y, Inches(11.4), Inches(0.7),
         [[(head + "：", {"bold": True, "color": NAVY, "size": 17}),
           (body, {"color": GRAY, "size": 15})]], anchor=MSO_ANCHOR.MIDDLE)

text(s, Inches(0.6), Inches(7.05), Inches(12.2), Inches(0.35),
     "下一步：双机对打验证网络段；小消息（4KB）补测；GPU 直接轮询硬件完成队列（待 JFC 资源）",
     size=12, color=GRAY)

out = "udma_gpu_hbm_ordering_report.pptx"
prs.save(out)
print(out)
