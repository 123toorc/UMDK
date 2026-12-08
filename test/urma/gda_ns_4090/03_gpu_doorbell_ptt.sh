#!/bin/bash
#
# Stage 3 — GPU rings the UDMA doorbell under hisi_ptt (DANGEROUS, optional).
#
#   sudo GDA_GPU_DB=1 GDA_DB_MODE=none ./03_gpu_doorbell_ptt.sh    # rehearsal
#   sudo GDA_GPU_DB=1 GDA_DB_MODE=write ./03_gpu_doorbell_ptt.sh   # real write
#
# Needs liburma (./build.sh stage3) and the stage 2 stamp unless FORCE=1.
# WARNING: without host RC PAB windows set to 0x01DC4403 (inbound default
# NoSnp), a GPU doorbell write can hang the machine. PAB changes host CHI
# attributes, not the endpoint TLP NS bit.
#
# Env: BDF PTT PTT_FILTER REQ CPU DEV (see gda_env.sh), EID, AUX, OUT, PROBE.
#      GDA_DB_REG=auto|udma|devmem|mapped (how the doorbell page is registered
#      with CUDA), GDA_DB_PA=<doorbell PA> if pagemap cannot resolve it.
# write/read refuse to run until a GDA_DB_MODE=none rehearsal has registered
# the doorbell (REG_STAMP), unless FORCE=1; they reuse the method that worked.
#
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=gda_env.sh
. "$HERE/gda_env.sh"

OUT=${OUT:-/var/tmp/gda-ns-4090-db/$(date +%Y%m%d-%H%M%S)}
AUX=${AUX:-64M}
EID=${EID:-0}
GDA_DB_MODE=${GDA_DB_MODE:-none}
PROBE=${PROBE:-$HERE/gpu_db_probe}
STAGE2_STAMP=${STAGE2_STAMP:-/var/tmp/gda-ns-4090-stage2.ok}
REG_STAMP=${REG_STAMP:-/var/tmp/gda-ns-4090-db-reg.ok}
MOCK=${MOCK:-0}

if [ "$MOCK" = 1 ]; then
	echo "[mock] stage3 gated: GDA_GPU_DB=${GDA_GPU_DB:-} GDA_DB_MODE=$GDA_DB_MODE"
	[ "${GDA_GPU_DB:-}" = 1 ] || { echo "[mock] would refuse without GDA_GPU_DB=1"; exit 0; }
	echo "[mock] WARNING: write can hang without PAB 0x01DC4403"
	exit 0
fi

[ "${GDA_GPU_DB:-}" = 1 ] || die "refusing: set GDA_GPU_DB=1 explicitly (hang risk without PAB 0x01DC4403)"
gda_need_root
if [ ! -f "$STAGE2_STAMP" ] && [ "${FORCE:-0}" != 1 ]; then
	die "stage 2 stamp missing ($STAGE2_STAMP). Run sudo ./02_gpu_safe_ns_matrix.sh first, or FORCE=1"
fi
[ -x "$PROBE" ] || die "$PROBE missing, ./build.sh stage3 (needs liburma)"
case $GDA_DB_MODE in
none | write | read) ;;
*) die "GDA_DB_MODE=$GDA_DB_MODE, want none|write|read" ;;
esac
if [ "$GDA_DB_MODE" != none ] && [ "${FORCE:-0}" != 1 ]; then
	[ -s "$REG_STAMP" ] || die "no doorbell registration yet ($REG_STAMP). Run GDA_DB_MODE=none first"
	GDA_DB_REG=${GDA_DB_REG:-$(cat "$REG_STAMP")}
fi
GDA_DB_REG=${GDA_DB_REG:-auto}
DMA_BITS=$(cat "$PCI_SYSFS/$BDF/dma_mask_bits" 2>/dev/null || true)

gda_preflight
gda_pick_dev
mkdir -p "$OUT" || die "cannot create $OUT"
export GDA_EXPECT_BDF=$BDF
"$PROBE" --check-bdf || die "CUDA cannot open GPU $BDF"

echo "=== stage3: GPU doorbell PTT ==="
echo "gpu=$BDF ptt=$PTT filter=$REQ cpu=$CPU dev=$DEV ($DEV_SRC) eid=$EID mode=$GDA_DB_MODE out=$OUT"
echo "reg=$GDA_DB_REG pa=${GDA_DB_PA:-auto} gpu_dma_mask_bits=${DMA_BITS:-?}"
echo "WARNING: GDA_DB_MODE=write|read can hang the box without PAB 0x01DC4403."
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
dmesg_base=$(dmesg 2>/dev/null | wc -l)
GDA_DB_MODE=$GDA_DB_MODE NS_PROBE_TRIGGER=$TRIGGER GDA_DB_REG=$GDA_DB_REG \
GDA_DB_PA=${GDA_DB_PA:-} GDA_DMA_MASK_BITS=${DMA_BITS:-0} \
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
dmesg 2>/dev/null | tail -n +"$((dmesg_base + 1))" >"$OUT/dmesg.txt"
grep -E '^\[db\] (vma|pa|reg|REG|WARN|devmem)' "$OUT/run.log" || true
reg_used=$(sed -n 's/^\[db\] REGISTERED via \([a-z]*\).*/\1/p' "$OUT/run.log" | tail -1)
if [ -n "$reg_used" ]; then
	[ "$GDA_DB_MODE" = none ] && echo "$reg_used" >"$REG_STAMP"
	echo "doorbell registered via $reg_used (stamp $REG_STAMP)"
else
	echo "doorbell NOT registered; kernel log in $OUT/dmesg.txt:"
	grep -iE 'NVRM|nvidia|devmem|DMA map' "$OUT/dmesg.txt" | tail -20 || true
fi
tail -20 "$OUT/run.log" || true
if [ "$gate" = OK ] && [ -s "$OUT/ptt.data" ]; then
	python3 "$HERE/ptt_raw_scan.py" "$OUT/ptt.data" >"$OUT/tlp.txt" 2>"$OUT/raw.err" || true
	echo "decode: $OUT/tlp.txt (tally in $OUT/raw.err)"
	grep -E 'REG_REFUSED|SURVIVED|ABOUT TO|ns\]' "$OUT/run.log" || true
fi
[ "$gate" = OK ] && [ "$rc" = 0 ]
