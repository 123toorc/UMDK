#!/bin/bash
#
# Stage 2 — does the RTX 4090 put No Snoop on its PCIe TLPs? (hisi_ptt)
#
#   sudo ./02_gpu_safe_ns_matrix.sh                  # RAM + hole read
#   sudo HOLE_WRITE=1 ./02_gpu_safe_ns_matrix.sh     # + IoMemory posted writes
#   sudo PREFLIGHT_ONLY=1 ./02_gpu_safe_ns_matrix.sh
#
# Cells: DevCtl Enable No Snoop (NS_MODES, default "off on") ×
#   RAM:      mapped / default  (pinned own DRAM page, write+read, 100000 each)
#   IoMemory: hole   (read, 200)   unclaimed low PA via /dev/mem   [HOLE=1]
#             holew  (write, 64)   same hole, posted writes        [HOLE_WRITE=1]
#             iofile (IO_OP, 64)   page of a PCI BAR you choose    [IO_FILE=...]
#
# The probe clears/sets DevCtl bit 11 itself right before the target kernel
# (after CUDA init, which sets it) and logs DevCtl at target start/end.
#
# Env: BDF PTT PTT_FILTER REQ CPU RP (see gda_env.sh), OUT, AUX (perf AUX
# buffer, default 64M), COUNT, REGS, NS_MODES, HOLE, HOLE_PA, HOLE_WRITE,
# IO_FILE IO_OFF IO_REG IO_OP, PROBE.
#
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=gda_env.sh
. "$HERE/gda_env.sh"

OUT=${OUT:-/var/tmp/gda-ns-4090/$(date +%Y%m%d-%H%M%S)}
AUX=${AUX:-64M}
COUNT=${COUNT:-100000}
REGS=${REGS:-mapped default}
NS_MODES=${NS_MODES:-off on}
HOLE=${HOLE:-1}
HOLE_WRITE=${HOLE_WRITE:-0}
IO_FILE=${IO_FILE:-}
IO_OP=${IO_OP:-write}
PROBE=${PROBE:-$HERE/ns_probe}
STAMP=${STAMP:-/var/tmp/gda-ns-4090-stage2.ok}
GATE_TRIES=${GATE_TRIES:-200}
MOCK=${MOCK:-0}

if [ "$MOCK" = 1 ]; then
	echo "[mock] stage2: NS_MODES='$NS_MODES' REGS='$REGS' HOLE=$HOLE HOLE_WRITE=$HOLE_WRITE IO_FILE=${IO_FILE:-none}"
	echo "[mock] full mock with fake sysfs/perf/probe: ./mock_run.sh"
	exit 0
fi

gda_need_root
gda_preflight
[ "${PREFLIGHT_ONLY:-0}" = 1 ] && exit 0
[ -x "$PROBE" ] || die "$PROBE missing; run ./build.sh stage2"
command -v python3 >/dev/null || die "python3 missing"
export GDA_EXPECT_BDF=$BDF
"$PROBE" --check-bdf || die "CUDA cannot open GPU $BDF (driver loaded? CUDA_VISIBLE_DEVICES?)"

mkdir -p "$OUT" || die "cannot create $OUT"
[ ! -e "$OUT/summary.tsv" ] || die "$OUT/summary.tsv exists; pick a fresh OUT"
lock_dir=${GDA_LOCK_DIR:-/run/lock}
mkdir -p "$lock_dir" || die "cannot create $lock_dir"
exec 9>"$lock_dir/gda-ns-4090-${BDF//:/_}.lock" || die "cannot open GPU lock"
flock -n 9 || die "another NS matrix owns $BDF"
TRIGGER=$(mktemp -d "$OUT/gate.XXXXXXXX")/go || die "cannot create trigger dir"

ORIG=$(gda_devctl) || die "cannot read DevCtl"
echo "$ORIG" >"$OUT/devctl.orig"
{
	echo "bdf=$BDF rid=$RID rp=$RP ptt=$PTT filter=$PTT_FILTER:$REQ cpu=$CPU aux=$AUX"
	echo "iommu=$IOMMU_TYPE devctl_orig=0x$ORIG"
	grep -h RegistryDwords /proc/driver/nvidia/params 2>/dev/null
} >"$OUT/env.txt"

capture_pid=
restore() {
	local rc=$? now
	if [ -n "$capture_pid" ]; then
		kill "$capture_pid" 2>/dev/null
		wait "$capture_pid" 2>/dev/null
	fi
	now=$(gda_devctl)
	if [ -n "$now" ] && (( (16#$now ^ 16#$ORIG) & 0x0800 )); then
		setpci -s "$BDF" "CAP_EXP+8.w=$(printf %04x $((16#$ORIG & 0x0800))):0800" ||
			{ echo "failed to restore DevCtl No Snoop on $BDF" >&2; rc=1; }
	fi
	rm -f "$TRIGGER"
	rmdir "${TRIGGER%/*}" 2>/dev/null
	exit "$rc"
}
trap restore EXIT
trap 'exit 130' INT TERM

# cell <ns off|on> <reg> <op> <count>  -> appends one row to summary.tsv
cell() {
	local ns=$1 reg=$2 op=$3 n=$4 dir rc gate base cur status nsbit
	dir=$OUT/ns-$ns-$reg-$op
	mkdir "$dir" || die "cell directory exists: $dir"
	case $ns in off) nsbit=0 ;; on) nsbit=1 ;; keep) nsbit=keep ;; *) die "NS_MODES entry $ns" ;; esac
	echo "[cell] ns=$ns reg=$reg op=$op count=$n DevCtl=0x$(gda_devctl)"
	rm -f "$TRIGGER"
	NS_PROBE_DEVCTL_NS=$nsbit NS_PROBE_BDF=$BDF NS_PROBE_TRIGGER=$TRIGGER \
	NS_PROBE_ALLOW_HOLE=$([ "$reg" = hole ] && echo 1 || echo 0) \
	NS_PROBE_ALLOW_HOLE_WRITE=$([ "$reg" = holew ] && echo 1 || echo 0) \
	NS_PROBE_ALLOW_IO_FILE=$([ "$reg" = iofile ] && echo 1 || echo 0) \
	NS_PROBE_HOLE_PA=${HOLE_PA:-0x700000000000} \
	NS_PROBE_IO_FILE=$IO_FILE NS_PROBE_IO_OFF=${IO_OFF:-0} NS_PROBE_IO_REG=${IO_REG:-0} \
	perf record -C "$CPU" -m "4M,$AUX" --no-buildid -o "$dir/ptt.data" \
		-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
		-- stdbuf -oL -eL "$PROBE" "$reg" "$op" "$n" >"$dir/run.log" 2>&1 &
	capture_pid=$!
	gate=NOFLOW
	base=
	for _ in $(seq "$GATE_TRIES"); do
		sleep 0.3
		kill -0 "$capture_pid" 2>/dev/null || break
		cur=$(stat -c %s "$dir/ptt.data" 2>/dev/null) || continue
		[ -n "$base" ] || base=$cur
		if (( cur >= base + 4 * 1024 * 1024 )); then
			touch "$TRIGGER" || die "cannot release probe"
			gate=OK
			break
		fi
	done
	[ "$gate" = OK ] || kill "$capture_pid" 2>/dev/null
	wait "$capture_pid"
	rc=$?
	capture_pid=
	grep -E 'devctl|REG_REFUSED|refuse|AUX data lost|Captured' "$dir/run.log" | sed 's/^/       /'

	status=
	if grep -q REG_REFUSED "$dir/run.log"; then
		status=REG_REFUSED
	elif [ "$gate" != OK ]; then
		status=NOFLOW
	elif (( rc != 0 )) || ! grep -q '^\[ns\] done:' "$dir/run.log"; then
		status=PROBE_FAILED
	elif ! python3 "$HERE/ptt_raw_scan.py" "$dir/ptt.data" >"$dir/tlp.txt" 2>"$dir/raw.err"; then
		status=DECODE_FAILED
	fi
	if [ -n "$status" ]; then
		printf '%s\t%s\t%s\t%s\t%s\n' "$ns" "$reg" "$op" "-" "$status" | tee -a "$OUT/summary.tsv"
		[ "$status" = REG_REFUSED ]
		return
	fi
	python3 "$HERE/ptt_ns_summary.py" --req "$RID" --run-log "$dir/run.log" \
		--raw-err "$dir/raw.err" --pages "$dir/pages.txt" \
		"$dir/tlp.txt" "$ns" "$reg" "$op" | tee -a "$OUT/summary.tsv"
	return "${PIPESTATUS[0]}"
}

: >"$OUT/summary.tsv"
failed=0
first=1
for ns in $NS_MODES; do
	for reg in $REGS; do
		cell "$ns" "$reg" both "$COUNT" || failed=1
		if (( first )); then
			first=0
			if tail -1 "$OUT/summary.tsv" | grep -q NOFLOW; then
				die "first cell saw no PTT traffic from $BDF via $PTT filter $REQ — PTT is not tracing this GPU"
			fi
		fi
	done
	[ "$HOLE" = 1 ] && { cell "$ns" hole read 200 || failed=1; }
	[ "$HOLE_WRITE" = 1 ] && { cell "$ns" holew write 64 || failed=1; }
	[ -n "$IO_FILE" ] && { cell "$ns" iofile "$IO_OP" 64 || failed=1; }
done

HDR=$(python3 "$HERE/ptt_ns_summary.py" --header --req 0 --run-log /dev/null /dev/null a b c 2>/dev/null | head -1)
{
	echo
	echo "===== $OUT/summary.tsv ====="
	echo "$HDR"
	echo "-- IoMemory (headline: non-coherent target) --"
	awk -F'\t' '$2 ~ /^(hole|holew|iofile)$/' "$OUT/summary.tsv"
	echo "-- pinned RAM (coherent; ns=0 expected) --"
	awk -F'\t' '$2 ~ /^(mapped|default)$/' "$OUT/summary.tsv"
	echo
	echo "Reading: NS_req=requested DevCtl bit; DevCtl@target=value logged by the probe"
	echo "around the target kernel (bit 0x0800 = Enable No Snoop). NS1_SEEN = at least"
	echo "one target TLP had NS=1. NS0_ONLY = target count exact and every TLP NS=0."
	echo "REG_REFUSED = CUDA refused the registration, nothing was sent."
} | tee "$OUT/report.txt"
if [ "$failed" = 0 ]; then
	{ date -Is; echo "$OUT"; } >"$STAMP"
	echo "[stamp] wrote $STAMP"
fi
exit "$failed"
