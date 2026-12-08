#!/bin/bash
#
# Build gda_ns_4090. Run as your normal user (not sudo).
#
#   ./build.sh stage2                 # ns_probe only: CUDA, no URMA (main result)
#   ./build.sh                        # stage2 + stage1/3 when liburma is found
#   I=$HOME/umdk_gpu_isolated ./build.sh stage1
#
# Env:
#   CUDA_HOME  default /usr/local/cuda (else nvcc from PATH)
#   ARCH       default from nvidia-smi compute_cap, else sm_89 (RTX 4090)
#   U          src/urma (URMA headers)
#   I          install prefix holding lib/liburma.so (isolate prefix)
#   LIBURMA    full path to liburma.so (overrides I)
#   BUILD_DIR  UMDK cmake build tree to search for liburma.so
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../../.. && pwd)
WHAT=${1:-all}

warn() { echo "  WARN $*" >&2; }
die() { echo "  ERROR $*" >&2; exit 1; }

find_nvcc() {
	if [ -n "${NVCC:-}" ]; then :
	elif [ -x "${CUDA_HOME:-/usr/local/cuda}/bin/nvcc" ]; then NVCC=${CUDA_HOME:-/usr/local/cuda}/bin/nvcc
	else NVCC=$(command -v nvcc || true)
	fi
	[ -n "$NVCC" ] && [ -x "$NVCC" ] || die "nvcc not found (set CUDA_HOME or NVCC)"
	if [ -z "${ARCH:-}" ]; then
		cap=$(nvidia-smi --query-gpu=compute_cap --format=csv,noheader 2>/dev/null | head -1 | tr -d ' .' || true)
		ARCH=sm_${cap:-89}
	fi
	echo "  OK   nvcc $NVCC ($("$NVCC" --version | sed -n 's/.*release \([0-9.]*\).*/\1/p')) arch=$ARCH"
}

# ---- liburma discovery (stage 1/3 only) ----
is_system_lib() { case $1 in /usr/lib*|/lib*) return 0 ;; esac; return 1; }

pick_so() {
	[ -e "$1" ] || return 1
	LIBURMA=$(readlink -f "$1")
	LDIR=$(dirname "$LIBURMA")
	return 0
}

try_prefix() {
	local p=$1 d so
	[ -n "$p" ] && [ -d "$p" ] || return 1
	for d in "$p/lib" "$p/lib64" "$p"; do
		for so in "$d/liburma.so" "$d"/liburma.so.[0-9]*; do
			pick_so "$so" && return 0
		done
	done
	return 1
}

resolve_liburma() {
	local uh cand so path
	if [ -n "${LIBURMA:-}" ]; then pick_so "$LIBURMA" || die "LIBURMA=$LIBURMA missing"; return 0; fi
	if [ -n "${I:-}" ]; then try_prefix "$I" || die "I=$I has no lib/liburma.so"; return 0; fi
	IFS=: read -ra paths <<<"${LD_LIBRARY_PATH:-}"
	for path in "${paths[@]}"; do try_prefix "$path" && return 0; done
	uh=$HOME
	[ -n "${SUDO_USER:-}" ] && uh=$(getent passwd "$SUDO_USER" | cut -d: -f6)
	for cand in "$uh"/umdk_*isolated* "$uh"/umdk-bin /opt/umdk* /usr/local/umdk*; do
		try_prefix "$cand" && return 0
	done
	for cand in "${BUILD_DIR:-}" "$ROOT/build"; do
		[ -n "$cand" ] && [ -d "$cand" ] || continue
		so=$(find "$cand" -name liburma.so -path '*urma/lib/urma*' 2>/dev/null | head -1)
		[ -n "$so" ] && pick_so "$so" && { warn "using build-tree liburma $LIBURMA"; return 0; }
	done
	so=$(ldconfig -p 2>/dev/null | awk '/liburma\.so/{print $NF; exit}')
	[ -n "$so" ] && pick_so "$so" && { warn "using system liburma $LIBURMA (set I= for an isolate prefix)"; return 0; }
	return 1
}

need_urma() {
	U=${U:-$ROOT/src/urma}
	[ -e "$U/lib/urma/core/include/urma_api.h" ] || die "URMA headers not under U=$U"
	[ -e "$U/hw/udma/kernel_headers/udma_abi.h" ] || die "$U/hw/udma/kernel_headers/udma_abi.h missing"
	command -v gcc >/dev/null || die "gcc missing"
	resolve_liburma || die "liburma.so not found; set I=<prefix with lib/liburma.so> or LIBURMA=<path>"
	echo "  OK   liburma $LIBURMA"
	URMA_CFLAGS=(-I"$U/lib/urma/core/include" -I"$U/hw/udma" -I"$U/hw/udma/include"
		-I"$U/hw/udma/kernel_headers" -I"$U/common/include")
}

build_stage1() {
	echo "[1] cpu_db_baseline (URMA, no CUDA)"
	need_urma
	gcc -O2 -Wall -o cpu_db_baseline cpu_db_baseline.c "${URMA_CFLAGS[@]}" \
		-L"$LDIR" -lurma -ldl -lpthread -Wl,-rpath,"$LDIR"
	echo "      -> cpu_db_baseline"
}

build_stage2() {
	echo "[2] ns_probe (CUDA only)"
	find_nvcc
	"$NVCC" -O2 -arch="$ARCH" -o ns_probe ns_probe.cu
	echo "      -> ns_probe"
}

build_stage3() {
	echo "[3] gpu_db_probe (gcc URMA part + nvcc CUDA part)"
	find_nvcc
	need_urma
	# udma_u_common.h pulls arm_neon.h, which nvcc + GCC 12 cannot parse.
	gcc -O2 -Wall -c -o gpu_db_urma.o gpu_db_urma.c "${URMA_CFLAGS[@]}"
	"$NVCC" -O2 -arch="$ARCH" -c -o gpu_db_probe.o gpu_db_probe.cu
	"$NVCC" -O2 -arch="$ARCH" -o gpu_db_probe gpu_db_probe.o gpu_db_urma.o \
		-L"$LDIR" -lurma -ldl -lpthread -Xlinker -rpath -Xlinker "$LDIR"
	rm -f gpu_db_urma.o gpu_db_probe.o
	echo "      -> gpu_db_probe"
}

command -v python3 >/dev/null || warn "python3 missing (decode)"
for t in perf setpci lspci; do command -v $t >/dev/null || warn "$t missing (run scripts)"; done

case $WHAT in
all)
	build_stage2
	if ( resolve_liburma ) >/dev/null 2>&1; then
		build_stage1
		build_stage3
	else
		warn "liburma not found: skipped stage1/3 (optional). Stage 2 is ready."
	fi
	;;
stage1) build_stage1 ;;
stage2) build_stage2 ;;
stage3) build_stage3 ;;
*) echo "usage: $0 [all|stage1|stage2|stage3]" >&2; exit 2 ;;
esac
chmod +x 0*.sh mock_run.sh ptt_*.py 2>/dev/null || true
echo "[done] next: sudo ./00_preflight.sh && sudo ./02_gpu_safe_ns_matrix.sh"
