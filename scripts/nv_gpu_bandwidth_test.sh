#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Concurrent NVIDIA GPU memcpy bandwidth sweep (size × CUDA streams).
#
# Usage:
#   ./scripts/nv_gpu_bandwidth_test.sh
#   ./scripts/nv_gpu_bandwidth_test.sh --streams 1,2,4,8,16 --duplex --csv /tmp/bw.csv
#   SIZES="1024 4096 65536 1048576" STREAMS="1 4 8" ./scripts/nv_gpu_bandwidth_test.sh
#
# Requires: NVIDIA driver (libcuda.so.1) + python3. No nvcc needed.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PY="${ROOT}/scripts/nv_gpu_bandwidth_test.py"

# Default sizes (bytes)
SIZES=(${SIZES:-1024 2048 4096 8192 16384 32768 65536 131072 262144 524288 1048576})
# Concurrent CUDA streams / per-stream outstanding queue depth
STREAMS=(${STREAMS:-1 4 16})
DEPTH=(${DEPTH:-1 64 256})

sizes_csv="$(IFS=,; echo "${SIZES[*]}")"
streams_csv="$(IFS=,; echo "${STREAMS[*]}")"
depth_csv="$(IFS=,; echo "${DEPTH[*]}")"

if ! command -v python3 >/dev/null 2>&1; then
	echo "ERROR: python3 not found" >&2
	exit 1
fi

if [[ ! -f "$PY" ]]; then
	echo "ERROR: missing $PY" >&2
	exit 1
fi

echo "=== NVIDIA GPU concurrent bandwidth sweep ==="
echo "sizes(bytes)=${SIZES[*]}"
echo "streams=${STREAMS[*]}"
echo "depth=${DEPTH[*]}"
if command -v nvidia-smi >/dev/null 2>&1; then
	nvidia-smi --query-gpu=index,name,pci.bus_id,memory.total,pcie.link.gen.current,pcie.link.width.current \
		--format=csv,noheader 2>/dev/null || true
	echo
fi

exec python3 "$PY" --sizes "$sizes_csv" --streams "$streams_csv" --depth "$depth_csv" "$@"
