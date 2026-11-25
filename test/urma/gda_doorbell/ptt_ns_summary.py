#!/usr/bin/env python3
"""ns_probe 一格的结果：从 ptt_decode.py 的输出里挑出目标页的 TLP，按 NS/RO 计数。

用法: ptt_ns_summary.py tlp.txt TARGET_PA SIZE SINK_PA LABEL...
stdout 打一行 TSV（LABEL..., 写 ns0, 写 ns1, 读 ns0, 读 ns1, ro1, 其它），
stderr 打明细。
"""
import collections
import re
import sys

LINE = re.compile(r'^(MRd\d\d|MWr\d\d)\s.*addr=0x([0-9a-f]+) ns=(\d) ro=(\d)')


def main():
    path, pa, size, sink = sys.argv[1], int(sys.argv[2], 0), int(sys.argv[3], 0), int(sys.argv[4], 0)
    labels = sys.argv[5:]
    tgt = collections.Counter()
    other = collections.Counter()
    ro1 = 0
    for line in open(path):
        m = LINE.match(line)
        if not m:
            continue
        kind, addr, ns, ro = m.group(1)[:3], int(m.group(2), 16), m.group(3), m.group(4)
        if pa <= addr < pa + size:
            tgt[(kind, ns)] += 1
            ro1 += ro == '1'
        elif sink <= addr < sink + size:
            other[('sink ' + kind, ns)] += 1
        else:
            other[('%s page 0x%x' % (kind, addr >> 12 << 12), ns)] += 1
    for (k, ns), n in sorted(tgt.items()):
        print('  target %s ns=%s: %d' % (k, ns, n), file=sys.stderr)
    for (k, ns), n in other.most_common(8):
        print('  other  %s ns=%s: %d' % (k, ns, n), file=sys.stderr)
    oth = ' '.join('%s:ns%s=%d' % (k.split()[0], ns, n) for (k, ns), n in other.most_common(3))
    print('\t'.join(labels + [str(tgt[('MWr', '0')]), str(tgt[('MWr', '1')]),
                              str(tgt[('MRd', '0')]), str(tgt[('MRd', '1')]),
                              str(ro1), oth or '-']))


if __name__ == '__main__':
    main()
