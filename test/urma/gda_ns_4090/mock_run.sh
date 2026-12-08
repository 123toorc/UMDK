#!/bin/bash
#
# Syntax-check + mock-run without GPU / root / hisi_ptt.
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
cd "$HERE"

echo "=== bash -n ==="
for s in build.sh 01_cpu_db_baseline.sh 02_gpu_safe_ns_matrix.sh 03_gpu_doorbell_ptt.sh mock_run.sh; do
	bash -n "$s"
	echo "  OK $s"
done

echo "=== python3 -m py_compile ==="
python3 -m py_compile ptt_decode.py ptt_raw_scan.py ptt_ns_summary.py
echo "  OK helpers"

echo "=== mock stage scripts ==="
MOCK=1 ./01_cpu_db_baseline.sh
MOCK=1 ./02_gpu_safe_ns_matrix.sh
MOCK=1 ./03_gpu_doorbell_ptt.sh
MOCK=1 GDA_GPU_DB=1 GDA_DB_MODE=none ./03_gpu_doorbell_ptt.sh

echo "=== gate check (expect refuse without GDA_GPU_DB) ==="
if MOCK=0 GDA_GPU_DB= ./03_gpu_doorbell_ptt.sh 2>/tmp/gda4090_gate.err; then
	echo "unexpected pass without GDA_GPU_DB" >&2
	exit 1
fi
grep -q 'GDA_GPU_DB=1' /tmp/gda4090_gate.err
echo "  OK refused without GDA_GPU_DB=1"

echo
echo "[done] mock_run ok (full binary build needs aarch64 host + CUDA + liburma)"
