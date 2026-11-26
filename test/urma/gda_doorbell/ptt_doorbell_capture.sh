#!/bin/bash
#
# 门铃洪泛 + hisi_ptt 抓包。
#
#   sudo ./ptt_doorbell_capture.sh                  # 彩排：不碰门铃，机器不会挂
#   sudo DOORBELL=write ./ptt_doorbell_capture.sh   # GPU 真的写门铃
#   sudo DOORBELL=read  ./ptt_doorbell_capture.sh   # GPU 真的读门铃
#   sudo DOORBELL=read TARGET_PA=0x700000000000 ./ptt_doorbell_capture.sh
#                                                   # 不打门铃，打指定物理地址
#   sudo HOLE=0x700000000000 ./ptt_doorbell_capture.sh
#                                                   # 空洞对照，见下
#
# 先跑彩排。彩排走的是完全相同的路径，只是 GPU 不碰门铃，跑完会自动解码，
# 能看到 filler 页的 MWr64 就说明这条采集链路在挂机时也能留下数据。
#
# HOLE 是一套完整的空洞对照：先查 /proc/iomem 确认这个地址真的没人认领，
# 再跑一遍只映射、只注册、不访问的安全轮，确认 /dev/mem 和 MACA 都接受它，
# 最后才让 GPU 真的去打（默认读，读必须被应答，完成包的状态就是答案）。
# 任何一步不过都会停下，机器不会挂。
#
# write/read 预期会挂死机器、需要 BMC 强制重启，所以脚本是围绕“数据要能活过
# 重启”设计的：
#   - AUX 缓冲用驱动允许的最小值 16M。hisi_ptt 内部是 4 块 4M 的 DMA 缓冲，
#     AUX 区比 16M 小 setup_aux 直接拒绝（perf 报 mmap ENOMEM）。数据要先攒满
#     一块 4M 硬件缓冲才交给 AUX，perf 再按 AUX 一半（8M）的水位落盘，所以
#     门铃那几条 TLP 后面至少还要跟约 8M、也就是二十多万条 TLP 才会上盘，
#     这就是 filler 写的用处。
#   - 后台 sync 循环，把页缓存里的东西持续推到盘上。
#   - 程序在碰目标之前会等一个触发文件，脚本确认 perf.data 真的在增长之后才
#     创建它。没有这一步就是在赌，赌输的代价是一次重启。
#
# 重启之后用 ptt_raw_scan.py 解码，命令见脚本末尾的输出。
set -u

HOLE=${HOLE:-}
if [ -n "$HOLE" ]; then
	TARGET_PA=$HOLE
	DOORBELL=${DOORBELL:-read}
fi
DOORBELL=${DOORBELL:-none}
TARGET_PA=${TARGET_PA:-}
OUT=${OUT:-/var/tmp/gda-ptt}
DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
PTT=${PTT:-hisi_ptt6_2}
BDF=${BDF:-0000:a1:00.0}
RP=${RP:-0000:a0:08.0}
PTT_FILTER=${PTT_FILTER:-req}
CPU=${CPU:-192}
CUSTOM_TRIGGER=${TRIGGER:-}
AUX=${AUX:-16M}
TEST=${TEST:-./gda_doorbell_test}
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

# 旧的二进制不认识 GDA_DB_MODE，use_gpu=2 会悄悄退化成别的行为
if ! grep -qa GDA_EXPECT_BDF "$TEST"; then
	echo "$TEST is stale (missing runtime BDF check), rebuild it first" >&2
	exit 1
fi

# req 按 GPU 的 requester id 过滤，只看得到 GPU 发出的请求；完成包的 DW1 是
# 完成方 id，会被滤掉。port 按 Root Port 过滤，能看到回给 GPU 的完成包。
# Convert the sysfs GPU requester ID even when the hardware filter is the whole port.
gpu_filter=$(cat "/sys/devices/$PTT/requester_filters/$BDF") || exit 1
printf -v gpu_rid '%04x' "$gpu_filter" || exit 1
case $PTT_FILTER in
req) REQ=$gpu_filter ;;
port) REQ=$(cat "/sys/devices/$PTT/root_port_filters/$RP") || exit 1 ;;
*)
	echo "PTT_FILTER=$PTT_FILTER, want req|port" >&2
	exit 1
	;;
esac

( while :; do sync; sleep 0.2; done ) &
SYNCER=$!
capture_pid=
cleanup() {
	if [ -n "$capture_pid" ]; then
		kill "$capture_pid" 2>/dev/null
		wait "$capture_pid" 2>/dev/null
	fi
	kill "$SYNCER" 2>/dev/null
}
trap cleanup EXIT
trap 'exit 130' INT TERM

decode() {
	python3 "$HERE/ptt_raw_scan.py" "$1/ptt.data" >"$1/tlp.txt" 2>"$1/raw.err" || return 1
}

# 打印 /proc/iomem 里覆盖这个地址的条目，没有输出就是空洞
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

# run_once <mode>：完整跑一轮，结果目录写到 $RUN
run_once() {
	local mode=$1 base=0 cur=0 ok=0 pid rc

	mkdir -p "$OUT" || return 1
	RUN=$(mktemp -d "$OUT/$(date +%Y%m%d-%H%M%S)-$mode.XXXXXXXX") || return 1
	TRIGGER=${CUSTOM_TRIGGER:-$RUN/go}
	rm -f "$TRIGGER" || return 1
	echo
	echo "=== mode=$mode target=${TARGET_PA:-udma-doorbell} ptt=$PTT filter=$PTT_FILTER:$REQ cpu=$CPU"
	echo "=== out=$RUN"

	if [ "$mode" != none ]; then
		echo "!!! GPU will really $mode ${TARGET_PA:-the doorbell}. Expect a hang and a BMC reset."
		echo "!!! Ctrl-C within 5 seconds to back out."
		sleep 5
	fi

	GDA_EXPECT_BDF=$BDF GDA_DB_MODE=$mode GDA_FLOOD_TRIGGER=$TRIGGER GDA_TARGET_PA=$TARGET_PA \
	perf record -C "$CPU" -m 4M,$AUX --no-buildid -o "$RUN/ptt.data" \
		-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
		-- stdbuf -oL -eL "$TEST" "$DEV" "$EID" 2 >>"$RUN/run.log" 2>&1 &
	pid=$!
	capture_pid=$pid

	# perf.data 一开始只有文件头。比初始大小多出一块 4M 硬件缓冲，才说明 AUX
	# 数据真的在增量落盘，这时放行才有意义。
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
		grep -E "filler page|pagemap|expected doorbell PA|target PA|doorbell gpu va" "$RUN/run.log"
		sync
		touch "$TRIGGER" || return 1
		sync
	else
		echo "!!! perf.data did not grow by 4M, NOT releasing the GPU"
		kill $pid 2>/dev/null
	fi

	wait "$pid"
	rc=$?
	capture_pid=
	sync
	tail -5 "$RUN/run.log"
	echo
	echo "decode: python3 $HERE/ptt_raw_scan.py $RUN/ptt.data"
	decode "$RUN" && [ "$ok" = 1 ] && [ "$rc" = 0 ] && grep -q "==== SURVIVED ====" "$RUN/run.log"
}

if [ -z "$HOLE" ]; then
	run_once "$DOORBELL"
	exit
fi

# ---- 空洞对照 ----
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
run_once none || exit 1
if grep -q "abort: mmap /dev/mem" "$RUN/run.log"; then
	echo "### /dev/mem refused the mapping, stop here" >&2
	exit 1
fi
if ! grep -q "doorbell mcHostRegister(IoMemory) rc=0" "$RUN/run.log" ||
	! grep -q "doorbell gpu va" "$RUN/run.log"; then
	echo "### MACA did not accept $HOLE, stop here:" >&2
	grep "mcHostRegister\|gpu_base" "$RUN/run.log" >&2
	exit 1
fi
hex=$(printf '%012x' $((HOLE & ~3)))
filler_pa=$(sed -n 's/^\[dram\] PA=0x\([0-9a-f]*\).*/\1/p' "$RUN/run.log")
if [ -z "$filler_pa" ]; then echo "missing filler page PA" >&2; exit 1; fi
printf -v filler '%012x' "$((16#$filler_pa))"
if ! grep -Eq "^MWr(32|64) +req=$gpu_rid .* addr=0x$filler " "$RUN/tlp.txt"; then
	echo "### rehearsal captured no filler writes, stop here" >&2
	exit 1
fi
if grep -Eq "^(MRd|MWr)(32|64) +req=$gpu_rid .* addr=0x$hex " "$RUN/tlp.txt"; then
	echo "### rehearsal sent TLPs to $HOLE although it must not, stop here" >&2
	exit 1
fi
echo "### step 1 ok: GPU has a mapping to $HOLE and the capture works"
BASE_RUN=$RUN

echo
echo "### step 2/2: GPU really ${DOORBELL}s $HOLE"
[ "$DOORBELL" = none ] && exit 0
run_once "$DOORBELL" || exit 1

echo
echo "### TLPs to $HOLE:"
case $DOORBELL in write) kind=MWr ;; read) kind=MRd ;; esac
awk -v kind="$kind" -v req="req=$gpu_rid" -v addr="addr=0x$hex" '
	substr($1, 1, 3) == kind && $2 == req {
		for (i=3; i<NF; i++) if ($i == addr) { counts[$(i+1)]++; found=1 }
	}
	END {
		for (ns in counts) print kind, ns, counts[ns]
		if (!found) { print "NO_TARGET_TLP" > "/dev/stderr"; exit 1 }
	}' "$RUN/tlp.txt" || exit 1
echo "### completions back to the GPU, by status (includes ones for ordinary DRAM reads):"
grep '^Cpl' "$RUN/tlp.txt" | awk '{print $1,$2,$NF}' | sort | uniq -c
echo "### timing and read-back, rehearsal first (same filler work, no target access):"
grep -h "kernel took\|read-back" "$BASE_RUN/run.log" "$RUN/run.log"
