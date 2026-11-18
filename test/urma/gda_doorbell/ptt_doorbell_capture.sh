#!/bin/bash
#
# 门铃洪泛 + hisi_ptt 抓包。
#
#   sudo ./ptt_doorbell_capture.sh                  # 彩排：不碰门铃，机器不会挂
#   sudo DOORBELL=write ./ptt_doorbell_capture.sh   # GPU 真的写门铃
#   sudo DOORBELL=read  ./ptt_doorbell_capture.sh   # GPU 真的读门铃
#   sudo DOORBELL=read TARGET_PA=0x700000000000 ./ptt_doorbell_capture.sh
#                                                   # 不打门铃，打指定物理地址
#
# 先跑彩排。彩排走的是完全相同的路径，只是 GPU 不碰门铃，跑完会自动解码，
# 能看到 filler 页的 MWr64 就说明这条采集链路在挂机时也能留下数据。
#
# write/read 预期会挂死机器、需要 BMC 强制重启，所以脚本是围绕“数据要能活过
# 重启”设计的：
#   - AUX 缓冲开得很小。perf 的唤醒水位是 AUX 缓冲的一半，给大了就只在退出时
#     写一次盘，而这次运行不会有退出。
#   - 后台 sync 循环，把页缓存里的东西持续推到盘上。
#   - 程序在碰门铃之前会等一个触发文件，脚本确认 perf.data 真的在增长之后才
#     创建它。没有这一步就是在赌，赌输的代价是一次重启。
#
# 重启之后用 ptt_decode.py 解码，命令见脚本末尾的输出。
set -u

DOORBELL=${DOORBELL:-none}
TARGET_PA=${TARGET_PA:-}
OUT=${OUT:-/var/tmp/gda-ptt}
DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
PTT=${PTT:-hisi_ptt6_2}
BDF=${BDF:-0000:a1:00.0}
CPU=${CPU:-192}
TRIGGER=${TRIGGER:-/var/tmp/gda_flood_go}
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
if ! grep -qa GDA_TARGET_PA "$TEST"; then
	echo "$TEST is stale (no GDA_DB_MODE/GDA_TARGET_PA support), rebuild it first" >&2
	exit 1
fi

OUT=$OUT/$(date +%Y%m%d-%H%M%S)-$DOORBELL${TARGET_PA:+-$TARGET_PA}
mkdir -p "$OUT"
rm -f "$TRIGGER"

REQ=$(cat "/sys/devices/$PTT/requester_filters/$BDF") || exit 1
echo "doorbell=$DOORBELL target=${TARGET_PA:-udma-doorbell} ptt=$PTT filter=$REQ cpu=$CPU out=$OUT"

if [ "$DOORBELL" != none ]; then
	echo
	echo "!!! GPU will really $DOORBELL the doorbell. Expect a hang and a BMC reset."
	echo "!!! Ctrl-C within 5 seconds to back out."
	sleep 5
fi

( while :; do sync; sleep 0.2; done ) &
SYNCER=$!
trap 'kill $SYNCER 2>/dev/null' EXIT

[ -n "$TARGET_PA" ] && export GDA_TARGET_PA=$TARGET_PA
GDA_DB_MODE=$DOORBELL GDA_FLOOD_TRIGGER=$TRIGGER \
perf record -C "$CPU" -m 4M,256K --no-buildid -o "$OUT/ptt.data" \
	-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
	-- stdbuf -oL -eL "$TEST" "$DEV" "$EID" 2 >>"$OUT/run.log" 2>&1 &
PERF=$!

# 只有看到 perf.data 连续增长，才说明数据是增量落盘的，这时放行门铃才有意义
prev=0
grew=0
for _ in $(seq 100); do
	sleep 0.3
	kill -0 $PERF 2>/dev/null || break
	cur=$(stat -c %s "$OUT/ptt.data" 2>/dev/null || echo 0)
	echo "  perf.data=$cur"
	if [ "$cur" -gt "$prev" ]; then
		grew=$((grew + 1))
		prev=$cur
		[ "$grew" -ge 3 ] && break
	fi
done

if [ "$grew" -ge 3 ]; then
	echo ">>> capture is flushing to disk, releasing GPU (doorbell=$DOORBELL)"
	grep -E "filler page|pagemap|expected doorbell PA|target PA|doorbell gpu va" "$OUT/run.log"
	sync
	touch "$TRIGGER"
	sync
else
	echo "!!! perf.data never grew, NOT releasing the GPU"
	echo "!!! fix the capture first, there is no point in crashing the box"
	kill $PERF 2>/dev/null
fi

wait $PERF
sync
tail -5 "$OUT/run.log"

DECODE="perf report -i $OUT/ptt.data --stdio --dump-raw-trace | $HERE/ptt_decode.py"
echo
echo "decode: $DECODE | awk '{print \$1,\$NF}' | sort | uniq -c | sort -rn | head"
eval "$DECODE" | awk '{print $1,$NF}' | sort | uniq -c | sort -rn | head
