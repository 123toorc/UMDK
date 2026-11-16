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
header(s, "UDMA 写 GPU 显存保序验证 —— 测试方法",
       "问题：UDMA 把数据写进 GPU 显存，\u201c写完了\u201d的信号到达时，数据是否已经全部落地？")

# 三步流程
steps = [
    ("① 写入", "UDMA 每轮把 8MB 数据\n写进 GPU 显存",
     "每个 8 字节都带轮次编号\n旧数据一眼可辨"),
    ("② 发信号", "用 3 种业界做法通知\n\u201c这一轮写完了\u201d",
     "覆盖 GDR RDMA 与 IBGDA\n另设负对照验证检测有效"),
    ("③ 立刻校验", "收到信号马上读\n整块 8MB 逐字比对",
     "任何一个字是旧的\n即判为乱序"),
]
x0, y0, bw, bh, gap = Inches(0.6), Inches(1.4), Inches(3.75), Inches(1.95), Inches(0.5)
for i, (t, main, note) in enumerate(steps):
    x = x0 + i * (bw + gap)
    box(s, x, y0, bw, bh, LIGHT, line=BLUE)
    text(s, x, y0 + Inches(0.1), bw, Inches(0.45), t, size=20, color=BLUE, bold=True,
         align=PP_ALIGN.CENTER)
    text(s, x, y0 + Inches(0.55), bw, Inches(0.8), main.split("\n"), size=17, color=NAVY,
         bold=True, align=PP_ALIGN.CENTER)
    text(s, x, y0 + Inches(1.3), bw, Inches(0.6), note.split("\n"), size=13, color=GRAY,
         align=PP_ALIGN.CENTER)
    if i < 2:
        arrow(s, x + bw + Inches(0.08), y0 + bh / 2 - Inches(0.2), gap - Inches(0.16),
              Inches(0.4))

# 四种信号方式
ty = Inches(3.65)
text(s, Inches(0.6), ty, Inches(12), Inches(0.4), "3 种通知方式 + 1 组负对照",
     size=18, color=NAVY, bold=True)
rows = [
    ("负对照", "故意不等信号就去读", "验证检测手段确实能抓到错", ORANGE, ORANGE_BG),
    ("CPU 读校验", "CPU 看到完成通知后，直接读显存", "GDR RDMA", BLUE, LIGHT),
    ("CPU 门铃", "CPU 看到完成通知后，写门铃通知 GPU 去读", "GDR RDMA（NCCL 代理方式）", BLUE, LIGHT),
    ("GPU 直接轮询", "数据后面紧跟一个标志位，GPU 自己盯着标志位", "IBGDA（NVSHMEM 方式）", BLUE, LIGHT),
]
ry, rh = ty + Inches(0.5), Inches(0.62)
for i, (name, how, maps, fg, bg) in enumerate(rows):
    y = ry + i * (rh + Inches(0.08))
    box(s, Inches(0.6), y, Inches(2.4), rh, fg)
    text(s, Inches(0.6), y, Inches(2.4), rh, name, size=17, color=WHITE, bold=True,
         align=PP_ALIGN.CENTER, anchor=MSO_ANCHOR.MIDDLE)
    box(s, Inches(3.1), y, Inches(9.65), rh, bg)
    text(s, Inches(3.3), y, Inches(5.9), rh, how, size=15, color=NAVY,
         anchor=MSO_ANCHOR.MIDDLE)
    text(s, Inches(9.2), y, Inches(3.45), rh, maps, size=14, color=fg, bold=True,
         align=PP_ALIGN.RIGHT, anchor=MSO_ANCHOR.MIDDLE)

text(s, Inches(0.6), Inches(7.0), Inches(12.2), Inches(0.35),
     "环境：MetaX GPU，PCIe Gen5 x16，UDMA 环回，约 50 GB/s 满带宽；每种方式连续跑 60 秒",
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
    ("负对照（不等信号）", "验证检测手段", "—", "抓到错 ✔ 检测有效", ORANGE, ORANGE_BG),
    ("CPU 读校验", "GDR RDMA", "33.8 万", "0 错误 ✔", GREEN, GREEN_BG),
    ("CPU 门铃", "GDR RDMA（NCCL 代理方式）", "89.5 万", "0 错误 ✔", GREEN, GREEN_BG),
    ("GPU 直接轮询标志位", "IBGDA（NVSHMEM 方式）", "54.0 万", "0 错误 ✔", GREEN, GREEN_BG),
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
