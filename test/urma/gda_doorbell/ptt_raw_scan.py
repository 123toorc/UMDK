#!/usr/bin/env python3
"""不经过 perf，直接从 perf.data 里抠 hisi_ptt AUX 数据并解 TLP。

用于 perf record 没能正常收尾（机器挂死）的文件。
用法: ptt_raw_scan.py ptt.data > tlp.txt   （统计信息打到 stderr）
"""
import collections
import struct
import sys

AUXTRACE = 71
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
    ns, ro, ido = (d0 >> 12) & 1, (d0 >> 13) & 1, (d0 >> 18) & 1
    NS_COUNT[(kind, addr >> 32, ns)] += 1
    return '%-6s req=%04x tag=%02x len=%-5d addr=0x%012x ns=%d ro=%d ido=%d' % (
        kind, d1 >> 16, (d1 >> 8) & 0xff, length or (1024 if fmt & 2 else 0), addr, ns, ro, ido)


def main():
    buf = open(sys.argv[1], 'rb').read()
    if buf[:8] != b'PERFILE2':
        sys.exit('not a perf.data file')
    off = struct.unpack_from('<Q', buf, 40)[0]
    end = off + (struct.unpack_from('<Q', buf, 48)[0] or len(buf) - off)

    last_nz = end
    while last_nz > 0 and buf[last_nz - 1] == 0:
        last_nz -= 1
    log('file %d bytes, data starts at %d, last non-zero byte at %d (%d trailing zero bytes)'
        % (end, off, last_nz, end - last_nz))

    aux = bytearray()
    nrec = naux = 0
    while off + 8 <= end:
        typ, misc, size = struct.unpack_from('<IHH', buf, off)
        if size < 8 or off + size > end:
            log('record walk stopped at %d: type=%d size=%d' % (off, typ, size))
            break
        nrec += 1
        if typ == AUXTRACE:
            plen = struct.unpack_from('<Q', buf, off + 8)[0]
            p = off + size
            got = buf[p:p + plen]
            if len(got) < plen:
                log('AUXTRACE at %d truncated: want %d have %d' % (off, plen, len(got)))
            aux += got
            naux += 1
            off = p + plen
        else:
            off += size
    log('walked %d records, %d AUXTRACE chunks, %d AUX bytes, walk ended at %d'
        % (nrec, naux, len(aux), off))

    # 8DW: DW0=0xfffff800 标记, DW1 prefix, DW2..5 = TLP header DW0..3, DW6 rsv, DW7 time
    npkt = nbad = 0
    for i in range(0, len(aux) - 31, 32):
        dws = struct.unpack_from('<8I', aux, i)
        if dws[0] & 0xfffff800 != 0xfffff800:
            nbad += 1
            continue
        npkt += 1
        print(decode(*dws[2:6]), 't=%d' % dws[7])
    log('decoded %d 8DW packets, %d slots without marker' % (npkt, nbad))
    for (kind, hi, ns), n in sorted(NS_COUNT.items()):
        log('  %-6s addr[47:32]=0x%04x ns=%d: %d' % (kind, hi, ns, n))
    if aux and not npkt:
        log('first 64 AUX bytes: ' + aux[:64].hex(' ', 4))


if __name__ == '__main__':
    main()
