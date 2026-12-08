#!/usr/bin/env python3
"""Summarise one stage-2 cell: TLPs from one GPU to the target page.

Reads addresses, expected counts and DevCtl-at-target-time from the probe's
run.log, counts requests in the decoded trace, and prints one TSV row (see
HEADER). The status column is a single token. Target completeness (exact
expected count) is judged separately from sink/flush completeness.

The probe logs CPU PAs; matching them assumes identity DMA (no IOMMU
translation) on the capture platform.
"""
import argparse
import collections
import re
import sys

LINE = re.compile(r'^(MRd|MWr)(?:32|64)\s+req=([0-9a-f]+)\s+.*?addr=(0x[0-9a-f]+) ns=([01]) ro=([01])')
HEADER = ('NS_req', 'reg', 'op', 'DevCtl@target', 'status', 'target',
          'MWr_ns0', 'MWr_ns1', 'MRd_ns0', 'MRd_ns1', 'RO1', 'expW', 'expR',
          'warm', 'tail/flush', 'gpu_tlps', 'gpu_ns1_any', 'capture')


def parse_log(path):
    info = {}
    pats = {
        'target': r'target pa=(0x[0-9a-f]+) size=(0x[0-9a-f]+)',
        'sink': r'sink pa=(0x[0-9a-f]+)',
        'expect': r'expect writes=(\d+) reads=(\d+) flush=(\d+)',
        'dv_start': r'devctl target_start=0x([0-9a-f]{4})',
        'dv_end': r'devctl target_end=0x([0-9a-f]{4})',
    }
    with open(path, errors='replace') as f:
        for line in f:
            for key, pat in pats.items():
                m = re.search(pat, line)
                if m:
                    info[key] = m.groups()
    return info


def judge(got, want):
    if not want:
        return None
    if got == want:
        return 'COMPLETE'
    if got == 0:
        return 'NONE'
    return 'PARTIAL' if got < want else 'EXCESS'


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--req', required=True, type=lambda s: int(s, 16))
    ap.add_argument('--run-log', required=True)
    ap.add_argument('--raw-err')
    ap.add_argument('--pages')
    ap.add_argument('--header', action='store_true')
    ap.add_argument('tlp')
    ap.add_argument('labels', nargs=3, metavar='label')
    args = ap.parse_args()
    if args.header:
        print(*HEADER, sep='\t')

    info = parse_log(args.run_log)
    for key in ('target', 'sink', 'expect'):
        if key not in info:
            print(*args.labels, '-', 'MISSING_' + key.upper(), sep='\t')
            return 1
    target, size = (int(x, 0) for x in info['target'])
    sink = int(info['sink'][0], 0)
    exp_w, exp_r, flush = (int(x) for x in info['expect'])
    dv0 = info.get('dv_start', ('????',))[0]
    dv1 = info.get('dv_end', ('????',))[0]

    hit = collections.Counter()
    pages = collections.Counter()
    warm = tail = total = ro1 = ns1_any = 0
    with open(args.tlp) as trace:
        for line in trace:
            m = LINE.match(line)
            if not m:
                continue
            kind, requester, addr, ns, ro = m.groups()
            if int(requester, 16) != args.req:
                continue
            total += 1
            ns1_any += ns == '1'
            addr = int(addr, 16)
            pages[addr & ~0xfff, kind, ns] += 1
            if target <= addr < target + size:
                hit[kind, ns] += 1
                ro1 += ro == '1'
            elif kind == 'MWr' and sink <= addr < sink + size:
                if addr >= sink + size // 2:
                    warm += 1
                elif addr != sink:  # accumulator store
                    tail += 1

    writes = [hit['MWr', ns] for ns in '01']
    reads = [hit['MRd', ns] for ns in '01']
    tw, tr = judge(sum(writes), exp_w), judge(sum(reads), exp_r)
    parts = [p for p in (tw and 'W=' + tw, tr and 'R=' + tr) if p]
    complete = all(p.endswith('COMPLETE') for p in parts)
    target_s = 'COMPLETE' if complete else '/'.join(parts)

    ns1 = writes[1] + reads[1]
    if not sum(writes) + sum(reads):
        status = 'NO_TARGET_TLP'
    elif ns1:
        status = 'NS1_SEEN'
    elif complete:
        status = 'NS0_ONLY'
    else:
        status = 'NS0_TARGET_INCOMPLETE'
    if dv0 != dv1 or '?' in dv0:
        status += '+DEVCTL_CHANGED' if '?' not in dv0 + dv1 else '+DEVCTL_UNKNOWN'

    capture = 'clean'
    if args.raw_err:
        try:
            with open(args.raw_err) as f:
                if any(l.startswith('partial:') for l in f):
                    capture = 'partial_perf'
        except OSError:
            pass
    if tail < flush * 9 // 10:
        capture += '+short_tail'

    print(*args.labels, '%s>%s' % (dv0, dv1), status, target_s, *writes, *reads, ro1,
          exp_w, exp_r, warm, '%d/%d' % (tail, flush), total, ns1_any, capture, sep='\t')

    if args.pages:
        with open(args.pages, 'w') as f:
            f.write('# GPU req=%04x requests by 4K page (target=0x%x sink=0x%x)\n'
                    % (args.req, target, sink))
            for (page, kind, ns), n in pages.most_common(24):
                tag = ('target' if target & ~0xfff <= page < target + size else
                       'sink' if sink & ~0xfff <= page < sink + size else '')
                f.write('0x%012x %s ns=%s %d %s\n' % (page, kind, ns, n, tag))
    return 0 if status.split('+')[0] in ('NS1_SEEN', 'NS0_ONLY') else 1


if __name__ == '__main__':
    sys.exit(main())
