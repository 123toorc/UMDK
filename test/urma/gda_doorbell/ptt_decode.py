#!/usr/bin/env python3
"""把 perf report --dump-raw-trace 的 hisi_ptt 输出解成一行一条 TLP。

用法：
    perf report -i ptt.data --stdio --dump-raw-trace | ptt_decode.py

默认兼容旧 perf 的小端字节显示。新版按高字节先显示时，用 --byte-order big。4DW TLP 下
DW2/DW3 分别是地址的 [63:32] 和 [31:2]。
"""
import argparse
import collections
import re
import sys

PAT = re.compile(r':\s+((?:[0-9a-f]{2} ){3}[0-9a-f]{2})\s+Header DW([0-3])')
KIND = {
    (0, 0): 'MRd32', (1, 0): 'MRd64',
    (2, 0): 'MWr32', (3, 0): 'MWr64',
    (0, 10): 'Cpl', (2, 10): 'CplD',
}
CPL_STATUS = {0: 'SC', 1: 'UR', 2: 'CRS', 4: 'CA'}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--byte-order', choices=['little', 'big'], default='little')
    args = parser.parse_args()
    dw = {}
    ns_count = collections.Counter()
    for line in sys.stdin:
        m = PAT.search(line)
        if not m:
            continue
        dw[int(m.group(2))] = int.from_bytes(bytes.fromhex(m.group(1)), args.byte_order)
        if len(dw) != 4:
            continue
        d0, d1, d2, d3 = dw[0], dw[1], dw[2], dw[3]
        dw = {}
        fmt, typ, length = d0 >> 29, (d0 >> 24) & 0x1f, d0 & 0x3ff
        kind = KIND.get((fmt, typ), 'f%d/t%02x' % (fmt, typ))
        if typ == 10:
            # 完成包没有地址，要看的是状态：UR/CA 说明有人明确拒绝了这次访问
            print('%-6s cpl=%04x req=%04x tag=%02x len=%-5d status=%s' %
                  (kind, d1 >> 16, d2 >> 16, (d2 >> 8) & 0xff, length or (1024 if fmt & 2 else 0),
                   CPL_STATUS.get((d1 >> 13) & 7, '%d' % ((d1 >> 13) & 7))))
            continue
        addr = ((d2 << 32) | (d3 & ~3)) if fmt & 1 else (d2 & ~3)
        # DW0 bit 12 No Snoop, bit 13 Relaxed Ordering, bit 18 ID-based Ordering
        ns, ro, ido = (d0 >> 12) & 1, (d0 >> 13) & 1, (d0 >> 18) & 1
        ns_count[(kind, addr >> 32, ns)] += 1
        print('%-6s req=%04x tag=%02x len=%-5d addr=0x%012x ns=%d ro=%d ido=%d' %
              (kind, d1 >> 16, (d1 >> 8) & 0xff, length or (1024 if fmt & 2 else 0), addr,
               ns, ro, ido))
    for (kind, hi, ns), n in sorted(ns_count.items()):
        print('  %-6s addr[47:32]=0x%04x ns=%d: %d' % (kind, hi, ns, n), file=sys.stderr)


if __name__ == '__main__':
    main()
