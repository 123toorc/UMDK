#!/bin/bash
#
# NVIDIA No Snoop matrix: DevCtl Enable No Snoop off/on × cudaHostRegister
# Mapped/Default (+ optional HOLE=1 IoMemory hole-read). Each cell runs ns_probe
# under hisi_ptt and reports target TLP NS bits.
#
#   sudo ./ptt_ns_matrix.sh                 # off/on × mapped/default, write+read
#   sudo HOLE=1 ./ptt_ns_matrix.sh          # also hole-read at 0x700000000000
#                                           # (cudaHostRegisterIoMemory; NVIDIA
#                                           # IoMemory is expected SYS_NONCOH and
#                                           # should set NS when No Snoop is on)
#
# Auto-detects NVIDIA BDF (10de:), hisi_ptt requester filter, and PTT cpumask CPU
# (override with BDF/PTT/CPU). Sink MWr column is capture completeness: ns_probe
# follows target accesses with NS_PROBE_FLUSH (default 600000) Mapped sink writes
# to push hisi_ptt's 4M buffer. Warm-up uses the sink upper half; trailing flush
# uses the lower half.
#
#   sudo NS_MODES=keep ./ptt_ns_matrix.sh   # leave DevCtl alone
#
# Only own DRAM (and the explicit low hole). No UB, no bit-47 addresses except
# that hole. Saves DevCtl to $OUT/devctl.orig and restores only the No Snoop bit.
# Stop other GPU users first: No Snoop applies to all traffic from the device.
set -uo pipefail

OUT=${OUT:-/var/tmp/gda-ns-cuda/$(date +%Y%m%d-%H%M%S)}
BDF=${BDF:-}
PTT=${PTT:-}
SYSFS=${SYSFS:-/sys/devices}
CPU=${CPU:-}
AUX=${AUX:-16M}
OP=${OP:-both}
COUNT=${COUNT:-100000}
REGS=${REGS:-mapped default}
NS_MODES=${NS_MODES:-off on}
HOLE=${HOLE:-0}
PROBE=${PROBE:-./ns_probe}
HERE=$(cd "$(dirname "$0")" && pwd)

die() { echo "$*" >&2; exit 1; }

[ "$(id -u)" = 0 ] || die "need root"
[ -x "$PROBE" ] || die "$PROBE missing, run ./build.sh"
command -v setpci >/dev/null || die "setpci missing (pciutils)"
command -v lspci >/dev/null || die "lspci missing (pciutils)"

if [ -z "$BDF" ]; then
	BDF=$(lspci -D -d 10de: | awk '/3D controller|VGA|Display/{print $1; exit}')
fi
[ -n "$BDF" ] && [ -e "/sys/bus/pci/devices/$BDF" ] || die "no NVIDIA GPU found, set BDF"
if [ -z "$PTT" ]; then
	for p in "$SYSFS"/hisi_ptt*; do
		[ -e "$p/requester_filters/$BDF" ] && PTT=${p##*/} && break
	done
fi
[ -n "$PTT" ] || die "no hisi_ptt covers $BDF, set PTT"

# req = GPU-issued requests only; port = Root Port filter (like PTT_FILTER=port)
case ${PTT_FILTER:-req} in
req) REQ=$(cat "$SYSFS/$PTT/requester_filters/$BDF") || die "no PTT requester filter for $BDF on $PTT" ;;
port)
	if [ -z "${RP:-}" ]; then
		d=$(readlink -f "/sys/bus/pci/devices/$BDF")
		while [ "$d" != / ]; do
			d=$(dirname "$d")
			[ -e "$SYSFS/$PTT/root_port_filters/${d##*/}" ] && RP=${d##*/} && break
		done
	fi
	[ -n "${RP:-}" ] || die "root port of $BDF not found under $PTT, set RP"
	REQ=$(cat "$SYSFS/$PTT/root_port_filters/$RP") || die "no PTT root port filter"
	;;
*) die "PTT_FILTER=$PTT_FILTER, want req|port" ;;
esac

mkdir -p "$OUT" || die "cannot create $OUT"
[[ $BDF =~ ^[[:xdigit:]]{4}:([[:xdigit:]]{2}):([01][[:xdigit:]])[.]([0-7])$ ]] || die "invalid PCI BDF: $BDF"
printf -v RID '%04x' "$(( (16#${BASH_REMATCH[1]} << 8) | (16#${BASH_REMATCH[2]} << 3) | 16#${BASH_REMATCH[3]} ))"
# With a translated DMA domain the CPU PFN alone cannot identify these dynamic
# allocations on the wire. Refuse to assign another IOVA's traffic to the probe.
domain_file="/sys/bus/pci/devices/$BDF/iommu_group/type"
if [ -r "$domain_file" ]; then
	domain=$(cat "$domain_file") || die "cannot read IOMMU domain of $BDF"
	case "$domain" in
	DMA*|blocked|unmanaged) die "IOMMU domain $domain: target/sink DMA addresses required for attribution" ;;
	esac
fi
export GDA_EXPECT_BDF=$BDF
"$PROBE" --check-bdf || die "probe could not verify runtime device 0 against $BDF (rebuild ns_probe)"
lock_dir=${GDA_LOCK_DIR:-/run/lock}
mkdir -p "$lock_dir" || die "cannot create GPU lock directory"
exec 9>"$lock_dir/gda-ns-cuda-${BDF,,}.lock" || die "cannot open GPU lock"
flock -n 9 || die "another NS matrix owns $BDF"
TRIGGER=$(mktemp -d "$OUT/gate.XXXXXXXX")/go || die "cannot create private trigger"
PMU_CPUS=$(cat "$SYSFS/$PTT/cpumask" 2>/dev/null)
[ -n "$CPU" ] || CPU=${PMU_CPUS%%[,-]*}
[ -n "$CPU" ] || die "no CPU from $PTT/cpumask, set CPU"
echo "[ptt] gpu=$BDF dma_mask_bits=$(cat /sys/bus/pci/devices/$BDF/dma_mask_bits 2>/dev/null || echo ?) $PTT cpumask=${PMU_CPUS:-?} using -C $CPU, filter=${PTT_FILTER:-req}:$REQ"
if pgrep -a -x perf; then
	echo "!!! other perf processes are running (above); hisi_ptt allows one trace at a time"
fi

devctl() {
	local value
	value=$(setpci -s "$BDF" CAP_EXP+8.w) && [[ $value =~ ^[[:xdigit:]]{4}$ ]] || return 1
	echo "$value"
}

ORIG=$(devctl) || die "cannot read DevCtl of $BDF"
[ ! -e "$OUT/summary.tsv" ] || die "summary already exists; select a fresh OUT directory"
echo "$ORIG" >"$OUT/devctl.orig" || die "cannot save DevCtl"
printf -v orig_ns '%04x' "$((16#$ORIG & 0x0800))"
dirty=0
capture_pid=
restore() {
	local rc=$? current
	if [ -n "$capture_pid" ]; then
		kill "$capture_pid" 2>/dev/null
		wait "$capture_pid" 2>/dev/null
	fi
	if (( dirty )); then
		if ! setpci -s "$BDF" "CAP_EXP+8.w=$orig_ns:0800" ||
		   ! current=$(devctl) || (( (16#$current ^ 16#$ORIG) & 0x0800 )); then
			echo "failed to restore No Snoop on $BDF" >&2
			rc=1
		fi
	fi
	rm -f "$TRIGGER"
	rmdir "${TRIGGER%/*}"
	exit "$rc"
}
trap restore EXIT
trap 'exit 130' INT TERM

set_ns() {
	local value actual
	case $1 in
	off) value=0000 ;;
	on) value=0800 ;;
	keep) EXPECTED=$(devctl) || return 1; return 0 ;;
	*) die "NS_MODES entry $1, want off|on|keep" ;;
	esac
	actual=$(devctl) || return 1
	if (( (16#$actual ^ 16#$value) & 0x0800 )); then
		dirty=1
		setpci -s "$BDF" "CAP_EXP+8.w=$value:0800" || return 1
	fi
	EXPECTED=$(devctl) && (( ((16#$EXPECTED ^ 16#$value) & 0x0800) == 0 ))
}

cell() {
	local ns=$1 reg=$2 op=$3 n=$4 dir pa size sink before after rc base cur gate status
	dir=$OUT/ns-$ns-$reg-$op
	mkdir "$dir" || die "cell directory exists or cannot be created: $dir"
	before=$(devctl) && (( ((16#$before ^ 16#$EXPECTED) & 0x0800) == 0 )) ||
		die "DevCtl changed before $dir"
	echo "[before] DevCtl=0x$before" >"$dir/devctl.txt"
	rm -f "$TRIGGER" || return 1
	NS_PROBE_ALLOW_HOLE=$([ "$reg" = hole ] && echo 1 || echo 0) NS_PROBE_TRIGGER=$TRIGGER \
	perf record -C "$CPU" -m "4M,$AUX" --no-buildid -o "$dir/ptt.data" \
		-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
		-- stdbuf -oL -eL "$PROBE" "$reg" "$op" "$n" >"$dir/run.log" 2>&1 &
	capture_pid=$!
	gate=NOFLOW
	base=
	for _ in $(seq 200); do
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
	if [ "$gate" != OK ]; then kill "$capture_pid" 2>/dev/null; fi
	wait "$capture_pid"
	rc=$?
	capture_pid=
	after=$(devctl) || die "cannot verify DevCtl after $dir"
	echo "[after] DevCtl=0x$after" >>"$dir/devctl.txt"
	echo "$ns $reg $op gate=$gate DevCtl=$before>$after; $dir/run.log"
	if (( (16#$before ^ 16#$after) & 0x0800 )); then
		status=DEVCTL_CHANGED
	elif grep -q REG_REFUSED "$dir/run.log"; then
		status=REG_REFUSED
	elif [ "$gate" != OK ]; then
		status=NOFLOW
	elif (( rc != 0 )) || ! grep -q '^\[ns\] done:' "$dir/run.log"; then
		status=PROBE_FAILED
	elif ! python3 "$HERE/ptt_raw_scan.py" "$dir/ptt.data" >"$dir/raw.txt" 2>"$dir/raw.err"; then
		status=DECODE_FAILED
	else
		pa=$(sed -n 's/.*target pa=\(0x[0-9a-f]*\) size=.*/\1/p' "$dir/run.log")
		size=$(sed -n 's/.*target pa=0x[0-9a-f]* size=\(0x[0-9a-f]*\).*/\1/p' "$dir/run.log")
		sink=$(sed -n 's/.*sink pa=\(0x[0-9a-f]*\).*/\1/p' "$dir/run.log")
		ln -s raw.txt "$dir/tlp.txt" || return 1
		if [ -n "$pa" ] && [ -n "$size" ] && [ -n "$sink" ]; then
			python3 "$HERE/ptt_ns_summary.py" --req "$RID" --op "$op" \
				"$dir/raw.txt" "$pa" "$size" "$sink" "$ns" "$reg" "$op" "$before>$after" \
				>>"$OUT/summary.tsv"
			return $?
		fi
		status=MISSING_ADDRESS
	fi
	printf '%s\t%s\t%s\t%s>%s\t%s\n' "$ns" "$reg" "$op" "$before" "$after" "$status" >>"$OUT/summary.tsv"
	return 1
}

: >"$OUT/summary.tsv" || die "cannot create summary"
failed=0
for ns in $NS_MODES; do
	set_ns "$ns" || die "failed to set or verify No Snoop mode $ns on $BDF"
	for reg in $REGS; do
		cell "$ns" "$reg" "$OP" "$COUNT" || failed=1
	done
	if [ "$HOLE" = 1 ]; then
		cell "$ns" hole read 200 || failed=1
	fi
done

echo "===== $OUT/summary.tsv (target/sink PA must match PCIe DMA addresses) ====="
printf 'NoSnoopEn	reg	op	DevCtl(before>after)	status	MWr ns=0	MWr ns=1	MRd ns=0	MRd ns=1	RO=1	warm MWr	tail MWr	GPU MRd/MWr\n'
cat "$OUT/summary.tsv"
exit "$failed"
