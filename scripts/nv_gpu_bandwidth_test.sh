#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Quick wrapper: sweep NVIDIA GPU memcpy bandwidth over message sizes.
#
# Usage:
#   ./scripts/nv_gpu_bandwidth_test.sh
#   ./scripts/nv_gpu_bandwidth_test.sh --device 0 --pageable --csv /tmp/bw.csv
#   SIZES="1024 2048 4096" ./scripts/nv_gpu_bandwidth_test.sh
#
# Requires: NVIDIA driver (libcuda.so.1) + python3. No nvcc needed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PY="${ROOT}/scripts/nv_gpu_bandwidth_test.py"

# Default sizes (bytes) — override with: SIZES="..." ./scripts/nv_gpu_bandwidth_test.sh
SIZES=(${SIZES:-1024 2048 4096 8192 16384 32768 65536 131072 262144 524288 1048576})

# Join array to comma-separated for the Python CLI
sizes_csv="$(IFS=,; echo "${SIZES[*]}")"

if ! command -v python3 >/dev/null 2>&1; then
	echo "ERROR: python3 not found" >&2
	exit 1
fi

if [[ ! -f "$PY" ]]; then
	echo "ERROR: missing $PY" >&2
	exit 1
fi

echo "=== NVIDIA GPU bandwidth sweep ==="
echo "sizes(bytes)=${SIZES[*]}"
if command -v nvidia-smi >/dev/null 2>&1; then
	nvidia-smi --query-gpu=index,name,pci.bus_id,memory.total,pcie.link.gen.current,pcie.link.width.current \
		--format=csv,noheader 2>/dev/null || true
	echo
fi

exec python3 "$PY" --sizes "$sizes_csv" "$@"
