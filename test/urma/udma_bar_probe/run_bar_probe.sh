#!/bin/bash
#
# UDMA 环回读写一个高位 PCIe BAR（默认什么都不碰，只做对照和彩排）。
#
#   sudo TARGET_PA=0x800020800000 ./run_bar_probe.sh             # 步骤 1、2
#   sudo TARGET_PA=0x800020800000 OP=read  ./run_bar_probe.sh    # 再加步骤 3：真读
#   sudo TARGET_PA=0x800020800000 OP=write ./run_bar_probe.sh    # 再加步骤 3：真写
#
# 步骤 1  正对照：bridge 把 seg 映射到自己的一页 DRAM，UDMA 写一次、读一次，
#         CPU 核对内容。不过就说明是注册链路的问题，跟路由无关，停下。
# 步骤 2  彩排：把 TARGET_PA 注册成 seg，不访问。确认 bridge 和 UMMU 都接受它。
# 步骤 3  OP=read|write 时，倒数 5 秒后 UDMA 真的去访问 TARGET_PA。
#
# 先读后写：读必须有人应答，CQE 和读回值本身就是答案；写在 PCIe 上是 posted，
# 成功的 CQE 证据弱一些。
#
# 结果怎么读（UDMA 从 UB 侧发起，GPU 那组实验是 PCIe 侧发起）：
#   步骤 1 FAIL           bridge/UMMU 注册链路的问题，跟路由无关
#   读：CQE success       UB 侧到这个 PCIe 窗口的路由是通的，有人回数据
#                         （CX-6 没开 memory decode 时读回 0xffffffff 也算）
#   读：CQE error         路由通，但对端回了错误（比如 RC 回 UR），仍然是“有人应答”
#   读：NO CQE、机器还活着 请求丢了或卡在 UB 侧，看 dmesg
#   机器挂死              UB 侧到这个 PCIe 窗口也不通，单向 DAW 的解释要重新看
# 读通而 GPU 打 UB 门铃挂死，就是“UB→PCIe 有窗口、PCIe→UB 没窗口”这个
# 不对称的直接证据。
#
# 日志在 $OUT/<时间>/run.log，后台 sync 循环保证挂机后日志还在盘上。
set -u

TARGET_PA=${TARGET_PA:-}
OP=${OP:-none}
LEN=${LEN:-8}
DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
OUT=${OUT:-/var/tmp/udma-bar}
HERE=$(cd "$(dirname "$0")" && pwd)
PROBE=${PROBE:-$HERE/udma_bar_probe}

case $OP in
none | read | write) ;;
*)
	echo "OP=$OP, want none|read|write" >&2
	exit 1
	;;
esac
if [ -z "$TARGET_PA" ]; then
	echo "set TARGET_PA, e.g. TARGET_PA=0x800020800000" >&2
	exit 1
fi
if [ "$(id -u)" != 0 ]; then
	echo "need root" >&2
	exit 1
fi
if [ ! -r /sys/module/udma/parameters/gpu_vendor ]; then
	echo "udma.ko without gpu_vendor (needs the sp4_driver GPU P2P build)" >&2
	exit 1
fi
# bridge 占着 nvidia 槽位时，gpu_vendor=auto 会因为有两个提供者而拒绝
# MetaX 注册，所以谁加载谁卸载
LOADED=0
if [ ! -d /sys/module/udma_pa_bridge ]; then
	insmod "$HERE/udma_pa_bridge.ko" || exit 1
	LOADED=1
fi

RUN=$OUT/$(date +%Y%m%d-%H%M%S)-$OP-$TARGET_PA
mkdir -p "$RUN"
LOG=$RUN/run.log
( while :; do sync; sleep 0.2; done ) &
SYNCER=$!
trap 'kill $SYNCER 2>/dev/null; [ $LOADED = 1 ] && rmmod udma_pa_bridge' EXIT

probe() {
	echo "\$ udma_bar_probe $*" | tee -a "$LOG"
	stdbuf -oL -eL "$PROBE" -d "$DEV" -e "$EID" "$@" 2>&1 | tee -a "$LOG"
	return "${PIPESTATUS[0]}"
}

echo "=== target=$TARGET_PA op=$OP len=$LEN dev=$DEV out=$RUN" | tee -a "$LOG"

echo | tee -a "$LOG"
echo "### step 1/3: control, UDMA write + read on our own DRAM page" | tee -a "$LOG"
probe -c -l "$LEN" -o write || { echo "### control write failed, stop" | tee -a "$LOG"; exit 1; }
probe -c -l "$LEN" -o read || { echo "### control read failed, stop" | tee -a "$LOG"; exit 1; }

echo | tee -a "$LOG"
echo "### step 2/3: register $TARGET_PA only, nothing touches it" | tee -a "$LOG"
probe -p "$TARGET_PA" -l "$LEN" -o none || { echo "### $TARGET_PA not accepted, stop" | tee -a "$LOG"; exit 1; }
dmesg | grep 'udma_pa_bridge: pin OK' | tail -1 | tee -a "$LOG"

if [ "$OP" = none ]; then
	echo "### rehearsal done. Real access: OP=read (first) or OP=write" | tee -a "$LOG"
	exit 0
fi

echo | tee -a "$LOG"
echo "### step 3/3: UDMA really ${OP}s $TARGET_PA" | tee -a "$LOG"
echo "!!! Ctrl-C within 5 seconds to back out."
sleep 5
sync
probe -p "$TARGET_PA" -l "$LEN" -o "$OP"
rc=$?
dmesg | tail -20 >"$RUN/dmesg.txt"
echo "### rc=$rc, log $LOG, dmesg tail $RUN/dmesg.txt" | tee -a "$LOG"
exit $rc
