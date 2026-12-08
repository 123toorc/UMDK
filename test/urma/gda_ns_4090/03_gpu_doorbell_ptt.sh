#!/bin/bash
#
# Stage 3 — GPU doorbell under hisi_ptt (DANGEROUS). Gated by GDA_GPU_DB=1.
#
#   sudo GDA_GPU_DB=1 GDA_DB_MODE=none ./03_gpu_doorbell_ptt.sh    # rehearsal
#   sudo GDA_GPU_DB=1 GDA_DB_MODE=write ./03_gpu_doorbell_ptt.sh   # real write
#
# Requires stage 2 stamp (/var/tmp/gda-ns-4090-stage2.ok) unless FORCE=1.
# WARNING: without host RC PAB windows set to 0x01DC4403 (inbound default
# NoSnp), a GPU doorbell write can hang the machine. MetaX survival after PAB
# still showed TLP ns=0 — PAB changes host CHI attrs, not endpoint NS.
#
set -uo pipefail

OUT=${OUT:-/var/tmp/gda-ns-4090-db/$(date +%Y%m%d-%H%M%S)}
BDF=${BDF:-}
PTT=${PTT:-}
SYSFS=${SYSFS:-/sys/devices}
CPU=${CPU:-}
AUX=${AUX:-16M}
DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
GDA_DB_MODE=${GDA_DB_MODE:-none}
PROBE=${PROBE:-./gpu_db_probe}
HERE=$(cd "$(dirname "$0")" && pwd)
STAGE2_STAMP=${STAGE2_STAMP:-/var/tmp/gda-ns-4090-stage2.ok}
MOCK=${MOCK:-0}

die() { echo "$*" >&2; exit 1; }

if [ "$MOCK" = 1 ]; then
	echo "[mock] stage3 gated: GDA_GPU_DB=${GDA_GPU_DB:-} GDA_DB_MODE=$GDA_DB_MODE"
	if [ "${GDA_GPU_DB:-}" != 1 ]; then
		echo "[mock] would refuse without GDA_GPU_DB=1"
		exit 0
	fi
	echo "[mock] WARNING: write can hang without PAB 0x01DC4403"
	echo "[mock] would run warm-up gate + perf on GPU doorbell IoMemory"
	exit 0
fi

[ "${GDA_GPU_DB:-}" = 1 ] || die "refusing: set GDA_GPU_DB=1 explicitly (hang risk without PAB 0x01DC4403)"
[ "$(id -u)" = 0 ] || die "need root"
if [ ! -f "$STAGE2_STAMP" ] && [ "${FORCE:-0}" != 1 ]; then
	die "stage 2 stamp missing ($STAGE2_STAMP). Run sudo ./02_gpu_safe_ns_matrix.sh first, or FORCE=1"
fi
[ -x "$PROBE" ] || [ -x "$HERE/gpu_db_probe" ] || die "gpu_db_probe missing, ./build.sh stage3"
[ -x "$PROBE" ] || PROBE=$HERE/gpu_db_probe
case $GDA_DB_MODE in
none | write | read) ;;
*) die "GDA_DB_MODE=$GDA_DB_MODE, want none|write|read" ;;
esac

command -v lspci >/dev/null || die "lspci missing"
if [ -z "$BDF" ]; then
	BDF=$(lspci -D -d 10de: | awk '/3D controller|VGA|Display/{print $1; exit}')
fi
[ -n "$BDF" ] && [ -e "/sys/bus/pci/devices/$BDF" ] || die "no NVIDIA GPU, set BDF"
if [ -z "$PTT" ]; then
	for p in "$SYSFS"/hisi_ptt*; do
		[ -e "$p/requester_filters/$BDF" ] && PTT=${p##*/} && break
	done
fi
[ -n "$PTT" ] || die "no hisi_ptt covers $BDF, set PTT"
REQ=$(cat "$SYSFS/$PTT/requester_filters/$BDF") || die "no requester filter"
PMU_CPUS=$(cat "$SYSFS/$PTT/cpumask" 2>/dev/null)
[ -n "$CPU" ] || CPU=${PMU_CPUS%%[,-]*}
[ -n "$CPU" ] || die "set CPU"

mkdir -p "$OUT" || die "cannot create $OUT"
export GDA_EXPECT_BDF=$BDF
"$PROBE" --check-bdf || die "CUDA device 0 BDF != $BDF"

echo "=== stage3: GPU doorbell PTT ==="
echo "gpu=$BDF ptt=$PTT cpu=$CPU mode=$GDA_DB_MODE out=$OUT"
echo "WARNING: GDA_DB_MODE=write|read can hang the box without PAB 0x01DC4403."
echo "WARNING: even with PAB, TLP NS may stay 0 (host CHI attr change, not endpoint NS)."
if [ "$GDA_DB_MODE" != none ]; then
	echo "!!! Ctrl-C within 5 seconds to abort real doorbell access."
	sleep 5
fi

TRIGGER=$(mktemp -d "$OUT/gate.XXXXXXXX")/go || die "trigger"
capture_pid=
cleanup() {
	local rc=$?
	if [ -n "$capture_pid" ]; then
		kill "$capture_pid" 2>/dev/null
		wait "$capture_pid" 2>/dev/null
	fi
	rm -f "$TRIGGER"
	rmdir "${TRIGGER%/*}" 2>/dev/null
	exit "$rc"
}
trap cleanup EXIT
trap 'exit 130' INT TERM

rm -f "$TRIGGER"
GDA_DB_MODE=$GDA_DB_MODE NS_PROBE_TRIGGER=$TRIGGER \
perf record -C "$CPU" -m "4M,$AUX" --no-buildid -o "$OUT/ptt.data" \
	-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
	-- stdbuf -oL -eL "$PROBE" "$DEV" "$EID" >"$OUT/run.log" 2>&1 &
capture_pid=$!
gate=NOFLOW
base=
for _ in $(seq 200); do
	sleep 0.3
	kill -0 "$capture_pid" 2>/dev/null || break
	cur=$(stat -c %s "$OUT/ptt.data" 2>/dev/null) || continue
	[ -n "$base" ] || base=$cur
	if (( cur >= base + 4 * 1024 * 1024 )); then
		touch "$TRIGGER"
		gate=OK
		break
	fi
done
if [ "$gate" != OK ]; then
	echo "!!! perf.data did not grow by 4M; NOT releasing GPU doorbell access"
	kill "$capture_pid" 2>/dev/null
fi
wait "$capture_pid"
rc=$?
capture_pid=

echo "gate=$gate rc=$rc"
tail -20 "$OUT/run.log" || true
if [ "$gate" = OK ] && [ -s "$OUT/ptt.data" ]; then
	python3 "$HERE/ptt_raw_scan.py" "$OUT/ptt.data" >"$OUT/raw.txt" 2>"$OUT/raw.err" || true
	echo "decode: $OUT/raw.txt (see stderr tally in raw.err)"
	grep -E 'REG_REFUSED|SURVIVED|ABOUT TO|ns\]' "$OUT/run.log" || true
fi
[ "$gate" = OK ] && [ "$rc" = 0 ]
