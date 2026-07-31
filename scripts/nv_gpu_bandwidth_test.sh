#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# Per-size aggregate NVIDIA GPU memcpy bandwidth.
#
#   ./scripts/nv_gpu_bandwidth_test.sh
#   ./scripts/nv_gpu_bandwidth_test.sh --only pcie --csv /tmp/bw.csv
#   SIZES="1024 4096 65536" ./scripts/nv_gpu_bandwidth_test.sh
#
# Requires: NVIDIA driver (libcuda.so.1) + python3.

set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PY="${ROOT}/scripts/nv_gpu_bandwidth_test.py"

SIZES=(${SIZES:-1024 2048 4096 8192 16384 32768 65536 131072 262144 524288 1048576 2097152 4194304 8388608 16777216})
sizes_csv="$(IFS=,; echo "${SIZES[*]}")"

exec python3 "$PY" --sizes "$sizes_csv" "$@"
