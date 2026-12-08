#!/bin/bash
#
# No-GPU check: syntax, decoder self-test, and full stage-2 runs against a
# fake sysfs tree with mock lspci/setpci/perf/ns_probe (mock/).
#
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"

echo "=== bash -n / py_compile ==="
for s in build.sh gda_env.sh 00_preflight.sh 01_cpu_db_baseline.sh 02_gpu_safe_ns_matrix.sh \
	03_gpu_doorbell_ptt.sh mock_run.sh mock/*; do
	case $s in *.py) continue ;; esac
	bash -n "$s"
done
python3 -m py_compile ptt_decode.py ptt_raw_scan.py ptt_ns_summary.py ptt_selftest.py
rm -rf __pycache__
echo "  OK"

echo "=== decoder self-test (NS=1 must be visible) ==="
python3 ptt_selftest.py

T=$(mktemp -d /tmp/gda4090-mock.XXXXXX)
trap 'rm -rf "$T"' EXIT
mk_pci() { # bdf rootbus rp
	local dir=$T/devices/pci0000:$2/$3/$1
	mkdir -p "$dir" "$T/pci" "$T/groups/$4"
	echo "$5" >"$T/groups/$4/type"
	ln -s "$T/groups/$4" "$dir/iommu_group"
	echo 47 >"$dir/dma_mask_bits"
	ln -s "$dir" "$T/pci/$1"
	ln -sfn "$T/devices/pci0000:$2/$3" "$T/pci/$3"
}
mk_pci 0000:21:00.0 20 0000:20:00.0 5 identity
mk_pci 0000:81:00.0 80 0000:80:00.0 9 identity
for p in hisi_ptt0_0 hisi_ptt2_2; do mkdir -p "$T/sys/$p/requester_filters" "$T/sys/$p/root_port_filters"; done
echo 0-23 >"$T/sys/hisi_ptt0_0/cpumask"
echo 0x00001 >"$T/sys/hisi_ptt0_0/root_port_filters/0000:00:00.0"
echo 24-47 >"$T/sys/hisi_ptt2_2/cpumask"
echo 0x02100 >"$T/sys/hisi_ptt2_2/requester_filters/0000:21:00.0"
echo 0x80001 >"$T/sys/hisi_ptt2_2/root_port_filters/0000:20:00.0"
mkdir -p "$T/ubcore/udma0" "$T/state" "$T/lock"
echo udmatest0 >"$T/ubcore/udma0/ubdev"
chmod +x mock/*

export PATH=$HERE/mock:$PATH SYSFS=$T/sys PCI_SYSFS=$T/pci UBCORE_SYSFS=$T/ubcore
export GDA_ALLOW_NONROOT=1 GDA_LOCK_DIR=$T/lock MOCK_STATE=$T/state MOCK_HERE=$HERE
export PROBE=$HERE/mock/ns_probe NS_PROBE_FLUSH=2000 COUNT=1000 STAMP=$T/stage2.ok

expect_fail() { # pattern cmd...
	local pat=$1; shift
	if "$@" >"$T/out" 2>&1; then cat "$T/out"; echo "unexpected success: $*" >&2; exit 1; fi
	grep -q "$pat" "$T/out" || { cat "$T/out"; echo "missing '$pat'" >&2; exit 1; }
	echo "  OK refused: $(grep -m1 "$pat" "$T/out" | cut -c1-110)"
}

echo "=== preflight: auto-detect ==="
./00_preflight.sh | tee "$T/pre"
grep -q 'gpu        0000:21:00.0 (auto)' "$T/pre"
grep -q 'ptt        hisi_ptt2_2 (auto)' "$T/pre"
grep -q -- '-C 24' "$T/pre"
grep -q 'root port  0000:20:00.0' "$T/pre"
grep -q 'udmatest0 (auto' "$T/pre"

echo "=== preflight refusals ==="
expect_fail 'no hisi_ptt covers GPU 0000:81:00.0' env BDF=0000:81:00.0 ./00_preflight.sh
echo DMA-FQ >"$T/groups/5/type"
expect_fail "IOMMU domain 'DMA-FQ'" ./00_preflight.sh
echo identity >"$T/groups/5/type"
expect_fail 'not in' env BDF=0000:99:00.0 ./00_preflight.sh

echo "=== stage 2: first cell sees no PTT traffic ==="
expect_fail 'PTT is not tracing this GPU' env MOCK_NOFLOW=1 GATE_TRIES=3 OUT=$T/run0 ./02_gpu_safe_ns_matrix.sh

echo "=== stage 2: full matrix (mock IoMemory ns=1 with NS on, holew truncated perf.data, iofile refused) ==="
echo 213f >"$T/state/devctl"
MOCK_IO_NS=1 MOCK_TRUNC=holew MOCK_REFUSE=iofile HOLE_WRITE=1 \
IO_FILE=/sys/bus/pci/devices/0000:05:00.0/resource2 OUT=$T/run1 \
	./02_gpu_safe_ns_matrix.sh | tee "$T/s2"
S=$T/run1/summary.tsv
row() { awk -F'\t' -v a="$1" -v b="$2" '$1==a && $2==b' "$S"; }
# probe cleared the bit the fake driver set at CUDA init (213f -> 293f -> 213f)
row off mapped | grep -q $'\t213f>213f\tNS0_ONLY\tCOMPLETE\t1000\t0\t1000\t0\t'
row on mapped | grep -q $'\t293f>293f\tNS0_ONLY\tCOMPLETE'
row on hole | grep -q $'\tNS1_SEEN\tCOMPLETE\t0\t0\t0\t200\t'
row off hole | grep -q $'\tNS0_ONLY\t'
row on holew | grep -q $'\tNS1_SEEN\tCOMPLETE\t0\t64\t'
row on holew | grep -q 'partial_perf'
row on iofile | grep -q REG_REFUSED
[ "$(awk -F'\t' '{print NF}' "$S" | sort -u | tr '\n' ' ')" = "18 5 " ] || { echo "column count drift" >&2; exit 1; }
grep -q 'IoMemory (headline' "$T/s2"
[ "$(cat "$T/state/devctl")" = 213f ] || { echo "DevCtl not restored" >&2; exit 1; }
[ -s "$T/run1/ns-on-hole-read/pages.txt" ]
echo "  OK summary rows, single-token status, DevCtl restored to 0x213f"

echo "=== stage 1/3 mock gates ==="
MOCK=1 ./01_cpu_db_baseline.sh
expect_fail 'GDA_GPU_DB=1' ./03_gpu_doorbell_ptt.sh
MOCK=1 GDA_GPU_DB=1 ./03_gpu_doorbell_ptt.sh

echo
echo "[done] mock_run ok"
