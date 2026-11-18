#!/bin/bash
#
# 门铃洪泛 + hisi_ptt 抓包。
#
# 预期结果是机器挂死、需要 BMC 强制重启，所以整个脚本是围绕“数据要能活过重启”
# 设计的，而不是围绕跑完。三件事保证这一点：
#   - AUX 缓冲开得很小。perf 的唤醒水位是 AUX 缓冲的一半，给大了就只在退出时
#     写一次盘，而这次运行不会有退出。
#   - 后台 sync 循环，把页缓存里的东西持续推到盘上。
#   - 程序在碰门铃之前会等一个触发文件，脚本确认 perf.data 真的在增长之后才
#     创建它。没有这一步就是在赌，赌输的代价是一次重启。
#
# 跑完之后（或者重启之后）用 ptt_decode.py 解码。
set -u

OUT=${OUT:-/var/tmp/gda-ptt}
DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
PTT=${PTT:-hisi_ptt6_2}
BDF=${BDF:-0000:a1:00.0}
CPU=${CPU:-192}
TRIGGER=${TRIGGER:-/var/tmp/gda_flood_go}
TEST=${TEST:-./gda_doorbell_test}

if [ "$(id -u)" != 0 ]; then
	echo "need root" >&2
	exit 1
fi

mkdir -p "$OUT"
rm -f "$TRIGGER" "$OUT/ptt.data" "$OUT/run.log"

REQ=$(cat "/sys/devices/$PTT/requester_filters/$BDF") || exit 1
echo "ptt=$PTT filter=$REQ cpu=$CPU out=$OUT"

( while :; do sync; sleep 0.2; done ) &
SYNCER=$!
trap 'kill $SYNCER 2>/dev/null' EXIT

GDA_FLOOD_TRIGGER=$TRIGGER \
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
	echo ">>> capture is flushing to disk, releasing the doorbell write"
	sync
	touch "$TRIGGER"
	sync
else
	echo "!!! perf.data never grew, NOT releasing the doorbell write"
	echo "!!! fix the capture first, there is no point in crashing the box"
	kill $PERF 2>/dev/null
fi

wait $PERF
sync
echo "done, data in $OUT"
