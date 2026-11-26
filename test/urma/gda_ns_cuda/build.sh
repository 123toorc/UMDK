#!/bin/bash
#
# Build ns_probe (CUDA only, no URMA).
#
#   ./build.sh                      # default /usr/local/cuda, sm_80 (A100)
#   CUDA_HOME=/opt/cuda ./build.sh
#   ARCH=sm_90 ./build.sh           # change arch for other GPUs
set -e
cd "$(dirname "$0")"

CUDA_HOME=${CUDA_HOME:-/usr/local/cuda}
NVCC=${NVCC:-$CUDA_HOME/bin/nvcc}
ARCH=${ARCH:-sm_80}

echo "[check] deps"
if [ ! -x "$NVCC" ]; then
	echo "  MISSING $NVCC (set CUDA_HOME or NVCC)" >&2
	exit 1
fi
echo "  OK   $NVCC ($("$NVCC" --version | tail -1))"
for t in perf python3 setpci lspci; do
	if command -v $t >/dev/null; then
		echo "  OK   $t"
	else
		echo "  WARN $t not found, ptt_ns_matrix.sh needs it"
	fi
done

echo "[1/1] compile ns_probe.cu ($ARCH)"
"$NVCC" -O2 -arch="$ARCH" -o ns_probe ns_probe.cu
echo "      -> $(stat -c %s ns_probe) B"
chmod +x ptt_ns_matrix.sh ptt_decode.py ptt_raw_scan.py ptt_ns_summary.py

cat <<'EOF'

[done] build ok

Run (root):
  sudo ./ptt_ns_matrix.sh
  sudo HOLE=1 ./ptt_ns_matrix.sh
EOF
