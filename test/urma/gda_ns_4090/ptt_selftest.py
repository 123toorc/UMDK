#!/usr/bin/env python3
"""Prove the decoder reports NS=1: build a perf.data with known 8DW packets
(some with No Snoop set), decode it with ptt_raw_scan.py and summarise it
with ptt_ns_summary.py, then check the counts.

  ./ptt_selftest.py            # self-test, exits 0 on success
  ./ptt_selftest.py --count-ns1 <ptt.data>   # NS=1 tally of a real capture

write_perf_data() is reused by the mock perf in mock_run.sh.
"""
import os
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
KIND = {'MRd64': (1, 0), 'MWr64': (3, 0)}


def packet(kind, req, addr, ns=0, ro=0, tag=0, t=0):
    fmt, typ = KIND[kind]
    d0 = (fmt << 29) | (typ << 24) | (ro << 13) | (ns << 12) | 1
    d1 = (req << 16) | (tag << 8) | 0xf
    return struct.pack('<8I', 0xfffff800, 0, d0, d1, addr >> 32,
                       addr & 0xffffffff, 0, t)


def write_perf_data(path, packets, aux_flags=0, chunk=1 << 20):
    """Minimal PERFILE2: AUXTRACE records + one PERF_RECORD_AUX."""
    aux = b''.join(packets)
    body = b''
    for off in range(0, len(aux), chunk):
        part = aux[off:off + chunk]
        body += struct.pack('<IHHQQQIIII', 71, 0, 48, len(part), off, 0, 0, 0, 0, 0)
        body += part
    body += struct.pack('<IHHQQQ', 11, 0, 32, 0, len(aux), aux_flags)
    hdr_size = 104
    hdr = b'PERFILE2' + struct.pack('<QQ', hdr_size, 0)
    hdr += struct.pack('<QQ', 0, 0)                      # attrs
    hdr += struct.pack('<QQ', hdr_size, len(body))       # data
    hdr += struct.pack('<QQ', 0, 0)                      # event_types
    hdr += b'\0' * 32                                    # features
    with open(path, 'wb') as f:
        f.write(hdr + body)


def selftest():
    req, target, sink, pg = 0x2700, 0x2001234000, 0x2005678000, 0x1000
    pk = []
    for i in range(100):
        pk.append(packet('MWr64', req, sink + pg // 2 + 4 + (i % 64) * 4))
    for i in range(10):
        pk.append(packet('MWr64', req, target + (i % 64) * 4, ns=1))
        pk.append(packet('MRd64', req, target + 256 + (i % 64) * 4, ns=i & 1, ro=1))
    pk.append(packet('MWr64', 0x0100, target, ns=1))     # other requester: ignored
    for i in range(1000):
        pk.append(packet('MWr64', req, sink + 4 + (i % 64) * 4))
    with tempfile.TemporaryDirectory() as d:
        data, tlp, log = (os.path.join(d, n) for n in ('ptt.data', 'tlp.txt', 'run.log'))
        write_perf_data(data, pk)
        with open(tlp, 'w') as out:
            subprocess.run([sys.executable, os.path.join(HERE, 'ptt_raw_scan.py'), data],
                           stdout=out, stderr=subprocess.DEVNULL, check=True)
        lines = open(tlp).read().splitlines()
        assert len(lines) == len(pk), (len(lines), len(pk))
        assert sum(' ns=1 ' in l for l in lines) == 16, 'ns=1 lines'
        with open(log, 'w') as f:
            f.write('[ns] sink pa=0x%x (Mapped)\n[ns] target pa=0x%x size=0x%x\n'
                    '[ns] expect writes=10 reads=10 flush=1000\n'
                    '[ns] devctl target_start=0x293f ns_en=1\n'
                    '[ns] devctl target_end=0x293f ns_en=1\n' % (sink, target, pg))
        row = subprocess.run([sys.executable, os.path.join(HERE, 'ptt_ns_summary.py'),
                              '--req', '2700', '--run-log', log, tlp, 'on', 'mapped', 'both'],
                             capture_output=True, text=True).stdout.split('\t')
        assert row[4] == 'NS1_SEEN' and row[5] == 'COMPLETE', row
        assert row[6:11] == ['0', '10', '5', '5', '10'], row[6:11]
        assert row[13] == '100' and row[14] == '1000/1000', row[13:15]
    print('selftest OK: decoder reports NS=1 (DW0 bit 12) and RO=1 (bit 13); '
          'summary counts ns=0/1 per kind, filters requester, checks completeness')


def count_ns1(path):
    proc = subprocess.run([sys.executable, os.path.join(HERE, 'ptt_raw_scan.py'), path],
                          capture_output=True, text=True)
    by = {}
    for line in proc.stdout.splitlines():
        f = line.split()
        if len(f) > 6 and f[0][:3] in ('MRd', 'MWr'):
            key = (f[0], f[1], f[5])
            by[key] = by.get(key, 0) + 1
    for (kind, req, ns), n in sorted(by.items()):
        print('%-6s %s %s %d' % (kind, req, ns, n))
    print(proc.stderr.rstrip(), file=sys.stderr)
    print('total ns=1: %d' % sum(n for (k, r, ns), n in by.items() if ns == 'ns=1'))


if __name__ == '__main__':
    if len(sys.argv) == 3 and sys.argv[1] == '--count-ns1':
        count_ns1(sys.argv[2])
    else:
        selftest()
