#!/usr/bin/env python3
"""把 perf report --dump-raw-trace 的 hisi_ptt 输出解成一行一条 TLP。

用法：
    perf report -i ptt.data --stdio --dump-raw-trace | ptt_decode.py

perf 把 TLP 头的每个 DW 按小端逐字节打印，倒过来才是 DW 的值。4DW 格式下
DW2/DW3 分别是地址的 [63:32] 和 [31:2]。
"""
import re
import sys

PAT = re.compile(r':\s+((?:[0-9a-f]{2} ){3}[0-9a-f]{2})\s+Header DW([0-3])')
KIND = {
    (0, 0): 'MRd32', (1, 0): 'MRd64',
    (2, 0): 'MWr32', (3, 0): 'MWr64',
    (0, 10): 'Cpl', (2, 10): 'CplD',
}


def rev(s):
    return int(''.join(reversed(s.split())), 16)


def main():
    dw = {}
    for line in sys.stdin:
        m = PAT.search(line)
        if not m:
            continue
        dw[int(m.group(2))] = rev(m.group(1))
        if len(dw) != 4:
            continue
        d0, d1, d2, d3 = dw[0], dw[1], dw[2], dw[3]
        dw = {}
        fmt, typ, length = d0 >> 29, (d0 >> 24) & 0x1f, d0 & 0x3ff
        addr = ((d2 << 32) | (d3 & ~3)) if fmt & 1 else (d2 & ~3)
        print('%-6s req=%04x tag=%02x len=%-5d addr=0x%012x' %
              (KIND.get((fmt, typ), 'f%d/t%02x' % (fmt, typ)),
               d1 >> 16, (d1 >> 8) & 0xff, length or 1024, addr))


if __name__ == '__main__':
    main()
