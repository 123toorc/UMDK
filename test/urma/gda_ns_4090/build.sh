#!/bin/bash
#
# Build gda_ns_4090 (RTX 4090 No Snoop + doorbell stages).
#
#   I=/home/tong/umdk_gpu_isolated ./build.sh
#   ./build.sh stage2          # CUDA ns_probe only (no liburma)
#
# Do NOT wrap the compile in isolate run.sh / sudo — just set I= to the
# isolate prefix. run.sh is for *running* URMA binaries afterward.
#
# Env:
#   CUDA_HOME  default /usr/local/cuda
#   ARCH       default sm_89 (Ada / RTX 4090)
#   U          src/urma (headers)
#   I          isolate/install prefix with lib/liburma.so
#   LIBURMA    full path to liburma.so (overrides I)
#   BUILD_DIR  UMDK cmake build tree (searched for liburma.so*)
set -euo pipefail
cd "$(dirname "$0")"
ROOT=$(cd ../../.. && pwd)

CUDA_HOME=${CUDA_HOME:-/usr/local/cuda}
NVCC=${NVCC:-$CUDA_HOME/bin/nvcc}
ARCH=${ARCH:-sm_89}
U=${U:-$(cd ../../../src/urma && pwd)}
WHAT=${1:-all}

# Same -I set as gda_doorbell README (plus kernel_headers for udma_abi.h).
URMA_CFLAGS=(
	-I"$U/lib/urma/core/include"
	-I"$U/hw/udma"
	-I"$U/hw/udma/include"
	-I"$U/hw/udma/kernel_headers"
	-I"$U/common/include"
)

ok=0
warn() { echo "  WARN $*" >&2; }
die() { echo "  MISSING $*" >&2; exit 1; }

# True if path looks like a system package lib (prefer isolate over these).
is_system_liburma() {
	case $1 in
	/usr/lib/* | /usr/lib64/* | /lib/* | /lib64/*) return 0 ;;
	*) return 1 ;;
	esac
}

pick_so() {
	local so=$1 dir
	[ -e "$so" ] || return 1
	LIBURMA=$(readlink -f "$so" 2>/dev/null || echo "$so")
	dir=$(dirname "$LIBURMA")
	if [ "$(basename "$dir")" = lib ] || [ "$(basename "$dir")" = lib64 ]; then
		I=$(cd "$dir/.." && pwd)
	else
		I=$dir
	fi
	return 0
}

# Try prefix/lib/liburma.so{,.1,...} and prefix/lib64/...
try_prefix() {
	local p=$1 d so
	[ -n "$p" ] && [ -d "$p" ] || return 1
	for d in "$p/lib" "$p/lib64" "$p"; do
		[ -d "$d" ] || continue
		for so in "$d"/liburma.so "$d"/liburma.so.[0-9]*; do
			[ -e "$so" ] || continue
			# Prefer the unversioned symlink when present
			if [ -e "$d/liburma.so" ]; then
				pick_so "$d/liburma.so" && return 0
			fi
			pick_so "$so" && return 0
		done
	done
	return 1
}

user_home() {
	if [ -n "${SUDO_USER:-}" ] && [ "$SUDO_USER" != root ]; then
		getent passwd "$SUDO_USER" 2>/dev/null | cut -d: -f6
	elif [ -n "${HOME:-}" ] && [ "$HOME" != /root ]; then
		echo "$HOME"
	elif [ -d /home/tong ]; then
		echo /home/tong
	fi
}

resolve_liburma() {
	local cand so dir IFS_save path uh
	# Explicit overrides win.
	if [ -n "${LIBURMA:-}" ]; then
		pick_so "$LIBURMA" || die "LIBURMA=$LIBURMA"
		return 0
	fi
	if [ -n "${I:-}" ]; then
		try_prefix "$I" && return 0
		die "I=$I has no lib/liburma.so (or lib64)"
	fi

	# LD_LIBRARY_PATH from isolate run.sh (but prefer calling with I=).
	if [ -n "${LD_LIBRARY_PATH:-}" ]; then
		IFS_save=$IFS
		IFS=:
		for path in $LD_LIBRARY_PATH; do
			IFS=$IFS_save
			[ -n "$path" ] || continue
			if [ -e "$path/liburma.so" ] || [ -e "$path"/liburma.so.[0-9]* ]; then
				for so in "$path"/liburma.so "$path"/liburma.so.[0-9]*; do
					[ -e "$so" ] || continue
					pick_so "${path}/liburma.so" 2>/dev/null || pick_so "$so" || continue
					return 0
				done
			fi
			# path may be the isolate root already
			try_prefix "$path" && return 0
			try_prefix "$(cd "$path/.." 2>/dev/null && pwd)" && return 0
		done
		IFS=$IFS_save
	fi

	uh=$(user_home)
	for cand in \
		${uh:+"$uh/umdk_gpu_isolated"} \
		${uh:+"$uh/umdk_metax_isolated"} \
		/home/tong/umdk_gpu_isolated \
		"$ROOT/umdk_gpu_isolated" \
		/home/g00953922/gdr/umdk-bin \
		/home/g00953922/umdk_metax_isolated \
		/opt/umdk \
		/usr/local/umdk \
		/usr/local
	do
		try_prefix "$cand" || continue
		if is_system_liburma "$LIBURMA"; then
			continue
		fi
		return 0
	done

	# cmake build tree
	for cand in "${BUILD_DIR:-}" "$ROOT/build" /home/g00953922/gdr/UMDK_tool_netlab/build; do
		[ -n "$cand" ] && [ -d "$cand" ] || continue
		so=$(find "$cand" -name 'liburma.so' -path '*/urma/lib/urma/core/*' 2>/dev/null | head -1)
		[ -n "$so" ] || so=$(find "$cand" -name 'liburma.so' 2>/dev/null | grep -v '/hw/udma/' | head -1 || true)
		if [ -n "$so" ] && pick_so "$so"; then
			warn "using build-tree liburma at $LIBURMA (prefer I=\$HOME/umdk_gpu_isolated)"
			return 0
		fi
	done

	# System package last — and warn (wrong for isolate workflows).
	so=$(ldconfig -p 2>/dev/null | awk '/liburma\.so/{print $NF; exit}')
	if [ -n "$so" ] && pick_so "$so"; then
		warn "falling back to system liburma $LIBURMA — prefer: I=/home/tong/umdk_gpu_isolated ./build.sh"
		return 0
	fi
	return 1
}

lib_dir_for_link() {
	dirname "$LIBURMA"
}

hint_liburma() {
	cat >&2 <<'EOF'

  liburma.so not found (or only system /usr). Build without sudo/run.sh:

    I=/home/tong/umdk_gpu_isolated ./build.sh
    # or:
    LIBURMA=/home/tong/umdk_gpu_isolated/lib/liburma.so ./build.sh
    # CUDA-only:
    ./build.sh stage2
EOF
}

echo "[check] deps"
command -v gcc >/dev/null && echo "  OK   gcc" || die "gcc"
command -v python3 >/dev/null && echo "  OK   python3" || warn "python3"
for t in perf setpci lspci; do
	command -v $t >/dev/null && echo "  OK   $t" || warn "$t (stage2/3 scripts)"
done
[ -e "$U/hw/udma/kernel_headers/udma_abi.h" ] &&
	echo "  OK   udma_abi.h" || die "$U/hw/udma/kernel_headers/udma_abi.h"

if resolve_liburma; then
	echo "  OK   liburma $LIBURMA (I=$I)"
	if is_system_liburma "$LIBURMA"; then
		warn "this is a system liburma; isolate users should pass I=/home/tong/umdk_gpu_isolated"
	fi
	HAVE_URMA=1
else
	warn "liburma.so not found yet (stage1/3 need I= or LIBURMA=)"
	HAVE_URMA=0
	I=${I:-}
	LIBURMA=${LIBURMA:-}
fi

build_stage1() {
	echo "[1] cpu_db_baseline (URMA, no CUDA)"
	[ -e "$U/lib/urma/core/include/urma_api.h" ] || die "$U/lib/urma/core/include/urma_api.h (set U)"
	if [ "$HAVE_URMA" != 1 ]; then
		hint_liburma
		die "liburma.so (set I=... or LIBURMA=...)"
	fi
	LDIR=$(lib_dir_for_link)
	gcc -O2 -Wall -o cpu_db_baseline cpu_db_baseline.c \
		"${URMA_CFLAGS[@]}" \
		-L"$LDIR" -lurma -ldl -lpthread \
		-Wl,-rpath,"$LDIR"
	echo "      -> $(stat -c %s cpu_db_baseline) B"
}

build_stage2() {
	echo "[2] ns_probe.cu ($ARCH)"
	[ -x "$NVCC" ] || die "$NVCC (set CUDA_HOME or NVCC)"
	"$NVCC" -O2 -arch="$ARCH" -o ns_probe ns_probe.cu
	echo "      -> $(stat -c %s ns_probe) B"
}

build_stage3() {
	echo "[3] gpu_db_probe (gcc URMA + nvcc CUDA — avoids nvcc/arm_neon clash)"
	[ -x "$NVCC" ] || die "$NVCC (set CUDA_HOME or NVCC)"
	[ -e "$U/lib/urma/core/include/urma_api.h" ] || die "urma headers (set U)"
	if [ "$HAVE_URMA" != 1 ]; then
		hint_liburma
		die "liburma.so (set I=... or LIBURMA=...)"
	fi
	LDIR=$(lib_dir_for_link)
	# URMA + udma_u_common.h must be gcc; nvcc chokes on GCC 12 arm_neon.h.
	gcc -O2 -Wall -c -o gpu_db_urma.o gpu_db_urma.c "${URMA_CFLAGS[@]}"
	"$NVCC" -O2 -arch="$ARCH" -c -o gpu_db_probe.o gpu_db_probe.cu
	"$NVCC" -O2 -arch="$ARCH" -o gpu_db_probe gpu_db_probe.o gpu_db_urma.o \
		-L"$LDIR" -lurma -ldl -lpthread \
		-Xlinker -rpath -Xlinker "$LDIR"
	rm -f gpu_db_urma.o gpu_db_probe.o
	echo "      -> $(stat -c %s gpu_db_probe) B"
}

case $WHAT in
all)
	if [ "$HAVE_URMA" = 1 ]; then
		build_stage1
	else
		warn "skip stage1 (no liburma); building stage2 only for now"
	fi
	build_stage2
	if [ "$HAVE_URMA" = 1 ]; then
		build_stage3
		ok=1
	else
		hint_liburma
		echo "  built ns_probe; re-run with I=... for stage1/3" >&2
		exit 1
	fi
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

For URMA binaries, prefer the isolate runner, e.g.:
  sudo /home/tong/umdk_gpu_isolated/run.sh ./01_cpu_db_baseline.sh
EOF
fi
