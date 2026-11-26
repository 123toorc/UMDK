#!/usr/bin/env python3
"""Count observed target requests from one GPU in an 8DW trace.

The target and sink addresses must be PCIe addresses. The probe logs CPU PAs:
using them here assumes identity DMA mapping on the capture platform.
"""
import argparse
import collections
import re
import sys

LINE = re.compile(r'^(MRd|MWr)(?:32|64)\s+req=([0-9a-f]+)\s+.*?addr=(0x[0-9a-f]+) ns=([01]) ro=([01])')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--req', required=True, type=lambda s: int(s, 16))
    parser.add_argument('--op', required=True, choices=['write', 'read', 'both'])
    parser.add_argument('path')
    for field in ('target', 'size', 'sink'):
        parser.add_argument(field, type=lambda s: int(s, 0))
    parser.add_argument('labels', nargs='*')
    args = parser.parse_args()
    target = collections.Counter()
    warm = tail = total = ro1 = 0
    with open(args.path) as trace:
        for line in trace:
            match = LINE.match(line)
            if not match:
                continue
            kind, requester, addr, ns, ro = match.groups()
            if int(requester, 16) != args.req:
                continue
            total += 1
            addr = int(addr, 16)
            if args.target <= addr < args.target + args.size:
                target[kind, ns] += 1
                ro1 += ro == '1'
            elif kind == 'MWr' and args.sink <= addr < args.sink + args.size:
                if addr >= args.sink + args.size // 2:
                    warm += 1
                elif addr != args.sink:  # exclude the accumulator store
                    tail += 1

    writes = [target['MWr', ns] for ns in ('0', '1')]
    reads = [target['MRd', ns] for ns in ('0', '1')]
    status = 'OBSERVED'
    if (args.op != 'read' and not sum(writes)) or (args.op != 'write' and not sum(reads)):
        status = 'NO_TARGET_TLP'
    elif not warm or not tail:
        status = 'INCOMPLETE_CAPTURE'
    print(*args.labels, status, *writes, *reads, ro1, warm, tail, total, sep='\t')
    return int(status != 'OBSERVED')


if __name__ == '__main__':
    sys.exit(main())
