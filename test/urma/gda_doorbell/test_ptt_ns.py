"""Offline regression tests for 8DW capture and No Snoop attribution."""
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest


HERE = Path(__file__).resolve().parent
TARGET = 0x100000000
SINK = TARGET + 4096
GPU = 0xa100


def packet(address, dw0=0x60000001, requester=GPU):
    return struct.pack('<8I', 0xffffffff, 0, dw0, requester << 16 | 15,
                       address >> 32, address & 0xffffffff, 0, 1)


def capture(*packets):
    payload = b''.join(packets)
    header = bytearray(104)
    header[:8] = b'PERFILE2'
    record = struct.pack('<IHHQ', 71, 0, 48, len(payload)) + bytes(32) + payload
    struct.pack_into('<QQ', header, 40, len(header), len(record))
    return header + record


class CaptureTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.base = Path(tmp.name)

    def scan(self, data):
        path = self.base / 'perf.data'
        path.write_bytes(data)
        return subprocess.run([sys.executable, HERE / 'ptt_raw_scan.py', path],
                              text=True, capture_output=True)

    def summary(self, packets, op='write'):
        trace = self.base / 'raw.txt'
        result = self.scan(capture(*packets))
        self.assertEqual(result.returncode, 0, result.stderr)
        trace.write_text(result.stdout)
        return subprocess.run([sys.executable, HERE / 'ptt_ns_summary.py',
                               '--req', 'a100', '--op', op, trace,
                               hex(TARGET), '4096', hex(SINK)], text=True, capture_output=True)

    def test_target_and_requester(self):
        result = self.summary([packet(SINK + 2048), packet(TARGET, 0x60001001),
                               packet(TARGET, requester=0xb200), packet(SINK + 4)])
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout.split(), ['OBSERVED', '0', '1', '0', '0', '0', '1', '1', '3'])

    def test_no_target_from_this_gpu(self):
        result = self.summary([packet(TARGET, requester=0xb200)])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('NO_TARGET_TLP', result.stdout)

    def test_both_needs_read_and_write(self):
        result = self.summary([packet(TARGET), packet(SINK + 2048), packet(SINK + 4)], 'both')
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('NO_TARGET_TLP', result.stdout)

    def test_warmup_cannot_substitute_for_tail(self):
        result = self.summary([packet(SINK + 2052), packet(TARGET), packet(SINK)])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('INCOMPLETE_CAPTURE', result.stdout)

    def test_truncated_tail_keeps_first_packet(self):
        result = self.scan(capture(packet(TARGET, 0x60001001), packet(SINK))[:-1])
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('partial', result.stderr)
        self.assertEqual(len(result.stdout.splitlines()), 1)
        self.assertIn('ns=1', result.stdout)

    def test_perf_display_order(self):
        for order in ('little', 'big'):
            words = [0x60001001, GPU << 16 | 15, 1, 0]
            lines = ''.join('. %08x: %s  Header DW%d\n' %
                            (4*i, w.to_bytes(4, order).hex(' '), i)
                            for i, w in enumerate(words))
            result = subprocess.run([sys.executable, HERE / 'ptt_decode.py', '--byte-order', order],
                                    input=lines, text=True, capture_output=True, check=True)
            self.assertIn('MWr64  req=a100', result.stdout)
            self.assertIn('ns=1', result.stdout)


if __name__ == '__main__':
    unittest.main()
