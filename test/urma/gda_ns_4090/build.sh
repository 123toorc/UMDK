#!/bin/bash
#
# Build gda_ns_4090 (RTX 4090 No Snoop + doorbell stages).
#
#   ./build.sh                 # stage1 (URMA) + stage2 (CUDA sm_89) + stage3
#   ./build.sh stage2          # CUDA ns_probe only (no liburma needed)
#   I=/path/to/prefix ./build.sh
#   LIBURMA=/path/to/liburma.so ./build.sh stage1
#
# Env:
#   CUDA_HOME  default /usr/local/cuda
#   ARCH       default sm_89 (Ada / RTX 4090)
#   U          src/urma (headers)
#   I          install/isolate prefix containing lib/liburma.so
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

ok=0
warn() { echo "  WARN $*" >&2; }
die() { echo "  MISSING $*" >&2; exit 1; }

# Resolve directory that contains liburma.so → set I and LIBURMA.
resolve_liburma() {
	local cand so dir
	if [ -n "${LIBURMA:-}" ]; then
		[ -e "$LIBURMA" ] || die "LIBURMA=$LIBURMA"
		I=$(cd "$(dirname "$LIBURMA")" && pwd)
		# If so lives in .../lib, use parent as prefix for -L/-rpath convention
		if [ "$(basename "$I")" = lib ] || [ "$(basename "$I")" = lib64 ]; then
			I=$(cd "$I/.." && pwd)
		fi
		LIBURMA=$(readlink -f "$LIBURMA" 2>/dev/null || echo "$LIBURMA")
		return 0
	fi
	if [ -n "${I:-}" ] && [ -e "$I/lib/liburma.so" ]; then
		LIBURMA=$I/lib/liburma.so
		return 0
	fi
	if [ -n "${I:-}" ] && [ -e "$I/lib64/liburma.so" ]; then
		LIBURMA=$I/lib64/liburma.so
		return 0
	fi

	for cand in \
		"${I:-}" \
		"$HOME/umdk_gpu_isolated" \
		"$HOME/umdk_metax_isolated" \
		"$ROOT/umdk_gpu_isolated" \
		/usr/local \
		/usr \
		/opt/umdk \
		/usr/local/umdk
	do
		[ -n "$cand" ] || continue
		for so in "$cand/lib/liburma.so" "$cand/lib64/liburma.so" "$cand/liburma.so"; do
			if [ -e "$so" ]; then
				LIBURMA=$(readlink -f "$so" 2>/dev/null || echo "$so")
				dir=$(dirname "$LIBURMA")
				if [ "$(basename "$dir")" = lib ] || [ "$(basename "$dir")" = lib64 ]; then
					I=$(cd "$dir/.." && pwd)
				else
					I=$dir
				fi
				return 0
			fi
		done
	done

	# cmake build tree / isolate script output
	for cand in "${BUILD_DIR:-}" "$ROOT/build" "$ROOT/../build" "$PWD/../../../build"; do
		[ -n "$cand" ] && [ -d "$cand" ] || continue
		so=$(find "$cand" -name 'liburma.so' -path '*/urma/lib/urma/core/*' 2>/dev/null | head -1)
		[ -n "$so" ] || so=$(find "$cand" -name 'liburma.so' 2>/dev/null | grep -v '/hw/udma/' | head -1 || true)
		if [ -n "$so" ] && [ -e "$so" ]; then
			LIBURMA=$(readlink -f "$so" 2>/dev/null || echo "$so")
			I=$(dirname "$LIBURMA")
			warn "using build-tree liburma at $LIBURMA (prefer isolate prefix via I=)"
			return 0
		fi
	done

	# ldconfig
	so=$(ldconfig -p 2>/dev/null | awk '/liburma\.so /{print $NF; exit}')
	if [ -n "$so" ] && [ -e "$so" ]; then
		LIBURMA=$so
		dir=$(dirname "$so")
		if [ "$(basename "$dir")" = lib ] || [ "$(basename "$dir")" = lib64 ]; then
			I=$(cd "$dir/.." && pwd)
		else
			I=$dir
		fi
		return 0
	fi
	return 1
}

lib_dir_for_link() {
	dirname "$LIBURMA"
}

hint_liburma() {
	cat >&2 <<'EOF'

  liburma.so not found. On node1, locate it then rebuild, e.g.:

    find /home /opt /usr -name 'liburma.so' 2>/dev/null | head
    # if you used isolate_umdk_gpu.sh:
    I=$HOME/umdk_gpu_isolated ./build.sh
    # or point at the .so directly:
    LIBURMA=/path/to/liburma.so ./build.sh
    # CUDA-only stage2 needs no liburma:
    ./build.sh stage2
EOF
}

echo "[check] deps"
command -v gcc >/dev/null && echo "  OK   gcc" || die "gcc"
command -v python3 >/dev/null && echo "  OK   python3" || warn "python3"
for t in perf setpci lspci; do
	command -v $t >/dev/null && echo "  OK   $t" || warn "$t (stage2/3 scripts)"
done

if resolve_liburma; then
	echo "  OK   liburma $LIBURMA (I=$I)"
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
		-I"$U/lib/urma/core/include" \
		-I"$U/hw/udma" \
		-I"$U/hw/udma/include" \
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
	echo "[3] gpu_db_probe.cu ($ARCH + URMA)"
	[ -x "$NVCC" ] || die "$NVCC (set CUDA_HOME or NVCC)"
	[ -e "$U/lib/urma/core/include/urma_api.h" ] || die "urma headers (set U)"
	if [ "$HAVE_URMA" != 1 ]; then
		hint_liburma
		die "liburma.so (set I=... or LIBURMA=...)"
	fi
	LDIR=$(lib_dir_for_link)
	"$NVCC" -O2 -arch="$ARCH" -o gpu_db_probe gpu_db_probe.cu \
		-I"$U/lib/urma/core/include" \
		-I"$U/hw/udma" \
		-I"$U/hw/udma/include" \
		-L"$LDIR" -lurma -ldl -lpthread \
		-Wl,-rpath,"$LDIR"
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
EOF
fi
