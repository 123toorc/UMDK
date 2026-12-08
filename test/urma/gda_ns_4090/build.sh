#!/bin/bash
#
# Build gda_ns_4090 (RTX 4090 No Snoop + doorbell stages).
#
#   ./build.sh                 # stage1 (URMA) + stage2 (CUDA sm_89) + stage3
#   ./build.sh stage2          # CUDA ns_probe only
#   ARCH=sm_89 CUDA_HOME=... I=/path/to/umdk_prefix ./build.sh
#
# Env:
#   CUDA_HOME  default /usr/local/cuda
#   ARCH       default sm_89 (Ada / RTX 4090)
#   U          src/urma (headers)
#   I          prefix with lib/liburma.so
set -euo pipefail
cd "$(dirname "$0")"

CUDA_HOME=${CUDA_HOME:-/usr/local/cuda}
NVCC=${NVCC:-$CUDA_HOME/bin/nvcc}
ARCH=${ARCH:-sm_89}
U=${U:-$(cd ../../../src/urma && pwd)}
I=${I:-/usr/local}
WHAT=${1:-all}

ok=0
warn() { echo "  WARN $*" >&2; }
die() { echo "  MISSING $*" >&2; exit 1; }

echo "[check] deps"
command -v gcc >/dev/null && echo "  OK   gcc" || die "gcc"
command -v python3 >/dev/null && echo "  OK   python3" || warn "python3"
for t in perf setpci lspci; do
	command -v $t >/dev/null && echo "  OK   $t" || warn "$t (stage2/3 scripts)"
done

build_stage1() {
	echo "[1] cpu_db_baseline (URMA, no CUDA)"
	[ -e "$U/lib/urma/core/include/urma_api.h" ] || die "$U/lib/urma/core/include/urma_api.h (set U)"
	[ -e "$I/lib/liburma.so" ] || die "$I/lib/liburma.so (set I)"
	gcc -O2 -Wall -o cpu_db_baseline cpu_db_baseline.c \
		-I"$U/lib/urma/core/include" \
		-I"$U/hw/udma" \
		-I"$U/hw/udma/include" \
		-L"$I/lib" -lurma -ldl -lpthread \
		-Wl,-rpath,"$I/lib"
	echo "      -> $(stat -c %s cpu_db_baseline) B"
}

build_stage2() {
	echo "[2] ns_probe.cu ($ARCH)"
	[ -x "$NVCC" ] || die "$NVCC (set CUDA_HOME or NVCC)"
	"$NVCC" -O2 -arch="$ARCH" -o ns_probe ns_probe.cu
	echo "      -> $(stat -c %s ns_probe) B"
}

build_stage3() {
	echo "[3] gpu_db_probe.cu ($ARCH + URMA)"
	[ -x "$NVCC" ] || die "$NVCC (set CUDA_HOME or NVCC)"
	[ -e "$U/lib/urma/core/include/urma_api.h" ] || die "urma headers (set U)"
	[ -e "$I/lib/liburma.so" ] || die "$I/lib/liburma.so (set I)"
	"$NVCC" -O2 -arch="$ARCH" -o gpu_db_probe gpu_db_probe.cu \
		-I"$U/lib/urma/core/include" \
		-I"$U/hw/udma" \
		-I"$U/hw/udma/include" \
		-L"$I/lib" -lurma -ldl -lpthread \
		-Wl,-rpath,"$I/lib"
	echo "      -> $(stat -c %s gpu_db_probe) B"
}

case $WHAT in
all)
	build_stage1
	build_stage2
	build_stage3
	ok=1
	;;
stage1) build_stage1; ok=1 ;;
stage2) build_stage2; ok=1 ;;
stage3) build_stage3; ok=1 ;;
*) echo "usage: $0 [all|stage1|stage2|stage3]" >&2; exit 2 ;;
esac

chmod +x 01_cpu_db_baseline.sh 02_gpu_safe_ns_matrix.sh 03_gpu_doorbell_ptt.sh \
	mock_run.sh ptt_decode.py ptt_raw_scan.py ptt_ns_summary.py 2>/dev/null || true

if [ "$ok" = 1 ]; then
	cat <<'EOF'

[done] build ok

Run in order (root on the 4090 host):
  sudo ./01_cpu_db_baseline.sh
  sudo ./02_gpu_safe_ns_matrix.sh
  sudo HOLE=1 ./02_gpu_safe_ns_matrix.sh
  sudo GDA_GPU_DB=1 GDA_DB_MODE=none ./03_gpu_doorbell_ptt.sh   # rehearsal
  sudo GDA_GPU_DB=1 GDA_DB_MODE=write ./03_gpu_doorbell_ptt.sh  # DANGER: needs PAB 0x01DC4403
EOF
fi
