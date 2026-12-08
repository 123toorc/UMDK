#!/usr/bin/env python3
"""Decode hisi_ptt 8DW TLPs straight from perf.data AUXTRACE records.

Works on unfinalised files too (machine hung, perf killed).
Usage: ptt_raw_scan.py ptt.data > tlp.txt   (stats on stderr)

Every complete 8DW packet is printed. A damaged or partial file is reported
on stderr ("partial: <reason>") but still exits 0 when packets were decoded;
the caller judges completeness from sink/target counts. Exit 1 only when no
packet could be decoded. PERF_RECORD_AUX flags (truncated/collision/partial)
and PERF_RECORD_LOST are tallied, since hisi_ptt drops 4M buffers when the
AUX ring is full.
"""
import collections
import struct
import sys

AUXTRACE = 71
RECORD_LOST = 2
RECORD_AUX = 11
AUX_FLAGS = ((0x01, 'truncated'), (0x02, 'overwrite'), (0x04, 'partial'),
             (0x08, 'collision'))
KIND = {
    (0, 0): 'MRd32', (1, 0): 'MRd64',
    (2, 0): 'MWr32', (3, 0): 'MWr64',
    (0, 10): 'Cpl', (2, 10): 'CplD',
}
CPL_STATUS = {0: 'SC', 1: 'UR', 2: 'CRS', 4: 'CA'}
NS_COUNT = collections.Counter()


def log(*a):
    print(*a, file=sys.stderr)


def decode(d0, d1, d2, d3):
    fmt, typ, length = d0 >> 29, (d0 >> 24) & 0x1f, d0 & 0x3ff
    kind = KIND.get((fmt, typ), 'f%d/t%02x' % (fmt, typ))
    if typ == 10:
        return '%-6s cpl=%04x req=%04x tag=%02x len=%-5d status=%s' % (
            kind, d1 >> 16, d2 >> 16, (d2 >> 8) & 0xff, length or (1024 if fmt & 2 else 0),
            CPL_STATUS.get((d1 >> 13) & 7, '%d' % ((d1 >> 13) & 7)))
    addr = ((d2 << 32) | (d3 & ~3)) if fmt & 1 else (d2 & ~3)
    # DW0 bit 12 = Attr[0] No Snoop, bit 13 = Attr[1] Relaxed Ordering, bit 18 = IDO
    ns, ro, ido = (d0 >> 12) & 1, (d0 >> 13) & 1, (d0 >> 18) & 1
    NS_COUNT[(kind, addr >> 32, ns)] += 1
    return '%-6s req=%04x tag=%02x len=%-5d addr=0x%012x ns=%d ro=%d ido=%d' % (
        kind, d1 >> 16, (d1 >> 8) & 0xff, length or (1024 if fmt & 2 else 0), addr, ns, ro, ido)


def walk(buf):
    """Return (aux bytes, list of partial reasons, aux flag counter, lost)."""
    reasons = []
    flags = collections.Counter()
    lost = 0
    if len(buf) < 56 or buf[:8] != b'PERFILE2':
        raise SystemExit('not a perf.data file')
    off = struct.unpack_from('<Q', buf, 40)[0]
    if off < 56 or off > len(buf):
        raise SystemExit('invalid perf data section offset')
    declared = struct.unpack_from('<Q', buf, 48)[0]
    if not declared:
        reasons.append('data size 0 in header (perf did not finalise the file)')
        end = len(buf)
    elif off + declared > len(buf):
        reasons.append('file shorter than header data size (%d < %d)'
                       % (len(buf) - off, declared))
        end = len(buf)
    else:
        end = off + declared

    aux = bytearray()
    nrec = naux = 0
    while off + 8 <= end:
        typ, misc, size = struct.unpack_from('<IHH', buf, off)
        if size < (16 if typ == AUXTRACE else 8) or off + size > end:
            reasons.append('record walk stopped at %d: type=%d size=%d' % (off, typ, size))
            break
        nrec += 1
        if typ == AUXTRACE:
            plen = struct.unpack_from('<Q', buf, off + 8)[0]
            p = off + size
            got = buf[p:min(p + plen, end)]
            if len(got) < plen:
                reasons.append('AUXTRACE at %d truncated: want %d have %d' % (off, plen, len(got)))
            aux += got
            naux += 1
            off = p + plen
            continue
        if typ == RECORD_AUX and size >= 32:
            aux_flags = struct.unpack_from('<Q', buf, off + 24)[0]
            flags['records'] += 1
            for bit, name in AUX_FLAGS:
                if aux_flags & bit:
                    flags[name] += 1
        elif typ == RECORD_LOST and size >= 24:
            lost += struct.unpack_from('<Q', buf, off + 16)[0]
        off += size
    if off != end and not any(r.startswith('record walk') for r in reasons):
        reasons.append('walk ended at %d, data ends at %d' % (off, end))
    if len(aux) % 32:
        reasons.append('AUX bytes %d not a multiple of 32' % len(aux))
    log('walked %d records, %d AUXTRACE chunks, %d AUX bytes' % (nrec, naux, len(aux)))
    return aux, reasons, flags, lost


def main():
    if len(sys.argv) != 2:
        raise SystemExit('usage: ptt_raw_scan.py ptt.data > tlp.txt')
    buf = open(sys.argv[1], 'rb').read()
    aux, reasons, flags, lost = walk(buf)

    # 8DW: DW0 marker 0xfffff800, DW1 prefix, DW2..5 TLP header DW0..3, DW6 rsv, DW7 time
    npkt = nbad = 0
    out = sys.stdout
    for i in range(0, len(aux) - 31, 32):
        dws = struct.unpack_from('<8I', aux, i)
        if dws[0] & 0xfffff800 != 0xfffff800:
            nbad += 1
            continue
        npkt += 1
        out.write('%s t=%d\n' % (decode(*dws[2:6]), dws[7]))
    log('decoded %d 8DW packets, %d slots without marker' % (npkt, nbad))
    log('aux_records=%d truncated=%d partial=%d collision=%d overwrite=%d lost=%d' % (
        flags['records'], flags['truncated'], flags['partial'], flags['collision'],
        flags['overwrite'], lost))
    for (kind, hi, ns), n in sorted(NS_COUNT.items()):
        log('  %-6s addr[47:32]=0x%04x ns=%d: %d' % (kind, hi, ns, n))
    if aux and not npkt:
        log('first 64 AUX bytes: ' + aux[:64].hex(' ', 4))
    for r in reasons:
        log('partial: ' + r)
    if flags['truncated'] or flags['collision'] or lost:
        log('partial: AUX data lost (hisi_ptt dropped buffers; raise AUX=)')
    if not npkt:
        raise SystemExit('no complete 8DW packets')


if __name__ == '__main__':
    main()
