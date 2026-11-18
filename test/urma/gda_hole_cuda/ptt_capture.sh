#!/bin/bash
#
# CUDA 版洪泛 + hisi_ptt 抓包。和 ../gda_doorbell/ptt_doorbell_capture.sh 同一套
# 流程，但目标总是指定的物理页，没有 UDMA 门铃。整个目录可以单独拷走。
#
#   sudo TARGET_PA=0x700000000000 ./ptt_capture.sh            # 彩排，不碰目标
#   sudo TARGET_PA=0x700000000000 DOORBELL=read ./ptt_capture.sh
#   sudo HOLE=0x700000000000 ./ptt_capture.sh                 # 空洞对照，见下
#   sudo TARGET_FILE=/sys/bus/pci/devices/<bdf>/resource0 TARGET_OFF=0 \
#        DOORBELL=read ./ptt_capture.sh                       # 被驱动占用的 BAR
#
# HOLE：先查 /proc/iomem 确认地址没人认领；再彩排一轮（映射、注册、不访问）；
# 最后才让 GPU 真的去读。CUDA 拒绝注册也是一种结果：说明驱动在注册阶段就挡住
# 了超出 DMA 掩码的地址，GPU 什么都不会发。
#
# GPU、PTT 实例、Root Port、PTT 的 CPU 都自动探测，可以用 BDF/PTT/RP/CPU 覆盖。
# 落盘相关的设计（16M AUX、sync 循环、等 perf.data 长出 4M 再放行）见原脚本。
set -u

HOLE=${HOLE:-}
if [ -n "$HOLE" ]; then
	TARGET_PA=$HOLE
	DOORBELL=${DOORBELL:-read}
fi
DOORBELL=${DOORBELL:-none}
TARGET_PA=${TARGET_PA:-}
TARGET_FILE=${TARGET_FILE:-}
TARGET_OFF=${TARGET_OFF:-0}
OUT=${OUT:-/var/tmp/gda-ptt-cuda}
PTT_FILTER=${PTT_FILTER:-req}
TRIGGER=${TRIGGER:-/var/tmp/gda_flood_go}
AUX=${AUX:-16M}
TEST=${TEST:-./gda_hole_cuda}
HERE=$(cd "$(dirname "$0")" && pwd)

case $DOORBELL in
none | write | read) ;;
*)
	echo "DOORBELL=$DOORBELL, want none|write|read" >&2
	exit 1
	;;
esac

if [ "$(id -u)" != 0 ]; then
	echo "need root" >&2
	exit 1
fi
if [ -z "$TARGET_PA$TARGET_FILE" ]; then
	echo "set TARGET_PA, TARGET_FILE or HOLE" >&2
	exit 1
fi
if ! grep -qa GDA_TARGET_FILE "$TEST" 2>/dev/null; then
	echo "$TEST missing or stale, run ./build.sh first" >&2
	exit 1
fi

BDF=${BDF:-$(lspci -D -d 10de: | awk '/3D controller|VGA|Display/{print $1; exit}')}
if [ -z "$BDF" ] || [ ! -e "/sys/bus/pci/devices/$BDF" ]; then
	echo "no NVIDIA GPU found, set BDF" >&2
	exit 1
fi
if [ -z "${PTT:-}" ]; then
	for p in /sys/devices/hisi_ptt*; do
		[ -e "$p/requester_filters/$BDF" ] && PTT=${p##*/} && break
	done
fi
if [ -z "${PTT:-}" ]; then
	echo "no hisi_ptt covers $BDF, set PTT" >&2
	exit 1
fi
# 向上找到 PTT 认识的那个 Root Port，中间隔着交换芯片也能找到
if [ -z "${RP:-}" ]; then
	d=$(readlink -f "/sys/bus/pci/devices/$BDF")
	while [ "$d" != / ]; do
		d=$(dirname "$d")
		[ -e "/sys/devices/$PTT/root_port_filters/${d##*/}" ] && RP=${d##*/} && break
	done
fi
CPU=${CPU:-$(cut -d, -f1 "/sys/devices/$PTT/cpumask" | cut -d- -f1)}
echo "gpu=$BDF dma_mask_bits=$(cat /sys/bus/pci/devices/$BDF/dma_mask_bits) ptt=$PTT rp=${RP:-?} cpu=$CPU"

case $PTT_FILTER in
req) REQ=$(cat "/sys/devices/$PTT/requester_filters/$BDF") || exit 1 ;;
port)
	if [ -z "${RP:-}" ]; then
		echo "root port of $BDF not found under $PTT, set RP" >&2
		exit 1
	fi
	REQ=$(cat "/sys/devices/$PTT/root_port_filters/$RP") || exit 1
	;;
*)
	echo "PTT_FILTER=$PTT_FILTER, want req|port" >&2
	exit 1
	;;
esac

TAG=${TARGET_PA:-$(echo "$TARGET_FILE+$TARGET_OFF" | tr '/:' '__')}

( while :; do sync; sleep 0.2; done ) &
SYNCER=$!
trap 'kill $SYNCER 2>/dev/null' EXIT

decode() {
	perf report -i "$1/ptt.data" --stdio --dump-raw-trace 2>/dev/null |
		python3 "$HERE/ptt_decode.py" >"$1/tlp.txt"
	awk '{print $1,$NF}' "$1/tlp.txt" | sort | uniq -c | sort -rn | head
}

iomem_owner() {
	local pa=$(($1)) l r s e
	while IFS= read -r l; do
		r=${l%% :*}
		r=${r// /}
		s=${r%-*}
		e=${r#*-}
		if ((16#$s <= pa && pa <= 16#$e)); then
			echo "$l"
		fi
	done </proc/iomem
}

run_once() {
	local mode=$1 base=0 cur=0 ok=0 pid

	RUN=$OUT/$(date +%Y%m%d-%H%M%S)-$mode-$TAG
	mkdir -p "$RUN"
	rm -f "$TRIGGER"
	echo
	echo "=== mode=$mode target=$TAG ptt=$PTT filter=$PTT_FILTER:$REQ cpu=$CPU"
	echo "=== out=$RUN"

	if [ "$mode" != none ]; then
		echo "!!! GPU will really $mode $TAG."
		echo "!!! Ctrl-C within 5 seconds to back out."
		sleep 5
	fi

	GDA_DB_MODE=$mode GDA_FLOOD_TRIGGER=$TRIGGER GDA_TARGET_PA=$TARGET_PA \
	GDA_TARGET_FILE=$TARGET_FILE GDA_TARGET_OFF=$TARGET_OFF \
	perf record -C "$CPU" -m 4M,$AUX --no-buildid -o "$RUN/ptt.data" \
		-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
		-- stdbuf -oL -eL "$TEST" >>"$RUN/run.log" 2>&1 &
	pid=$!

	for _ in $(seq 200); do
		sleep 0.3
		kill -0 $pid 2>/dev/null || break
		cur=$(stat -c %s "$RUN/ptt.data" 2>/dev/null || echo 0)
		[ "$base" = 0 ] && base=$cur
		echo "  perf.data=$cur"
		if [ "$cur" -ge $((base + 4 * 1024 * 1024)) ]; then
			ok=1
			break
		fi
	done

	if [ "$ok" = 1 ]; then
		echo ">>> capture is flushing to disk, releasing GPU (mode=$mode)"
		grep -E "filler page|pagemap|target |gpu va" "$RUN/run.log"
		sync
		touch "$TRIGGER"
		sync
	elif kill -0 $pid 2>/dev/null; then
		echo "!!! perf.data did not grow by 4M, NOT releasing the GPU"
		kill $pid 2>/dev/null
	fi

	wait $pid
	sync
	tail -6 "$RUN/run.log"
	echo
	echo "decode: perf report -i $RUN/ptt.data --stdio --dump-raw-trace | python3 $HERE/ptt_decode.py"
	decode "$RUN"
	[ "$ok" = 1 ]
}

refused() {
	grep -q "TARGET REFUSED" "$RUN/run.log"
}

if [ -z "$HOLE" ]; then
	run_once "$DOORBELL"
	refused && echo "### CUDA refused to register the target, the GPU sent nothing to it"
	exit
fi

if [ -z "$(awk '$1 !~ /^0+-0+$/' /proc/iomem | head -1)" ]; then
	echo "/proc/iomem shows only zeros, cannot check the hole" >&2
	exit 1
fi
owner=$(iomem_owner "$HOLE")
if [ -n "$owner" ]; then
	echo "$HOLE is not a hole, /proc/iomem says:" >&2
	echo "$owner" >&2
	exit 1
fi
echo "$HOLE: no /proc/iomem entry, it is a hole"

echo
echo "### step 1/2: map and register only, GPU never touches $HOLE"
run_once none
rc=$?
if refused; then
	echo
	echo "### RESULT: CUDA refused to register $HOLE (see run.log). The driver stops it"
	echo "### at registration, so the GPU never sends a TLP there. Nothing to step 2."
	grep "target register\|dma_mask" "$RUN/run.log"
	exit 0
fi
if grep -q "abort:" "$RUN/run.log"; then
	echo "### mapping failed, stop here:" >&2
	grep "abort:" "$RUN/run.log" >&2
	exit 1
fi
[ "$rc" = 0 ] || exit 1
if ! grep -q "target gpu va" "$RUN/run.log"; then
	echo "### no GPU address for $HOLE, stop here" >&2
	exit 1
fi
hex=$(printf '%012x' $((HOLE & ~3)))
if ! grep -q "^MWr64" "$RUN/tlp.txt"; then
	echo "### rehearsal captured no filler writes, stop here" >&2
	exit 1
fi
if grep -q "addr=0x$hex" "$RUN/tlp.txt"; then
	echo "### rehearsal sent TLPs to $HOLE although it must not, stop here" >&2
	exit 1
fi
echo "### step 1 ok: GPU has a mapping to $HOLE and the capture works"
BASE_RUN=$RUN

echo
echo "### step 2/2: GPU really ${DOORBELL}s $HOLE"
[ "$DOORBELL" = none ] && exit 0
run_once "$DOORBELL"

echo
echo "### TLPs to $HOLE (exact address):"
grep -c "addr=0x$hex" "$RUN/tlp.txt"
echo "### requests whose address differs from $HOLE only above bit 46 (truncation):"
low=$(printf '%012x' $((HOLE & 0x7ffffffffffc)))
[ "$low" != "$hex" ] && grep -c "addr=0x$low" "$RUN/tlp.txt"
echo "### completions back to the GPU, by status (includes ones for ordinary DRAM reads):"
grep '^Cpl' "$RUN/tlp.txt" | awk '{print $1,$2,$NF}' | sort | uniq -c
echo "### timing, read-back and CUDA errors, rehearsal first:"
grep -h "kernel took\|read-back\|flood sync" "$BASE_RUN/run.log" "$RUN/run.log"
