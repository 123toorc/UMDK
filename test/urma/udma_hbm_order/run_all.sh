#!/bin/bash
# 一条龙跑完所有模式，最后打印汇总表。
#
#   sudo ./run_all.sh                 # 每个正式用例 10 分钟
#   sudo DUR=60 ./run_all.sh          # 快速过一遍
#   sudo CASES="neg-hbm gpu-flag-q8" ./run_all.sh   # 只跑指定用例
#
# 可选环境变量：
#   DUR       正式用例每个跑多少秒（默认 600）
#   NEG_DUR   负对照最多跑多少秒（默认 60；抓到 16 轮错误就提前结束）
#   DEV EID GPU SIZE    透传给 -d -e -g -s
#   PA        HBM 起始 PA（-p），dmesg 自动识别失败时用
#   JFC_ID    gpu-cq-hbm 用的 JFC ID（-J）
#   POLL      GPU 轮询 HBM 里的字的方式（-P 0/1/2）；不给就先用 neg-hbm 自动探测
#   EXTRA     追加给每个用例的参数
#
# 日志总是带 -v（初始化细节、逐条明细），屏幕上只打结论。
#   OUT       结果目录（默认 ./results/<时间>）
set -u

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="$SCRIPT_DIR/udma_order_test"
DUR="${DUR:-600}"
NEG_DUR="${NEG_DUR:-60}"
OUT="${OUT:-$SCRIPT_DIR/results/$(date +%Y%m%d-%H%M%S)}"

# 名字 | 参数（不含时间）| 标记：neg = 负对照，hbm = GPU 轮询 HBM 里的字（用 -P）
ALL_CASES=(
	"neg-dram|-m neg-dram|neg"
	"neg-hbm|-m neg-hbm|neg,hbm"
	"cpu-read|-m cpu-read|"
	"cpu-db-dram-q8|-m cpu-db-dram -q 8|"
	"cpu-db-hbm-q1|-m cpu-db-hbm|hbm"
	"cpu-db-hbm-q8|-m cpu-db-hbm -q 8|hbm"
	"gpu-cq-dram-q8|-m gpu-cq-dram -q 8|"
	"gpu-cq-hbm-q1|-m gpu-cq-hbm|hbm"
	"gpu-cq-hbm-q8|-m gpu-cq-hbm -q 8|hbm"
	"gpu-flag-q1|-m gpu-flag -O 0|hbm"
	"gpu-flag-q8|-m gpu-flag -q 8 -O 0|hbm"
)

if [ ! -x "$BIN" ]; then
	echo "找不到 $BIN，先跑 ./build.sh" >&2
	exit 1
fi
if [ "$(id -u)" != 0 ]; then
	echo "需要 root（hbm_peek、dmesg）" >&2
	exit 1
fi
if [ ! -e /dev/hbm_peek ]; then
	insmod "$SCRIPT_DIR/hbm_peek.ko" || { echo "insmod hbm_peek.ko 失败" >&2; exit 1; }
fi

COMMON=()
[ -n "${DEV:-}" ] && COMMON+=(-d "$DEV")
[ -n "${EID:-}" ] && COMMON+=(-e "$EID")
[ -n "${GPU:-}" ] && COMMON+=(-g "$GPU")
[ -n "${SIZE:-}" ] && COMMON+=(-s "$SIZE")
[ -n "${PA:-}" ] && COMMON+=(-p "$PA")
[ -n "${JFC_ID:-}" ] && COMMON+=(-J "$JFC_ID")
COMMON+=(-v)
# shellcheck disable=SC2206
[ -n "${EXTRA:-}" ] && COMMON+=($EXTRA)

SEL=()
for c in "${ALL_CASES[@]}"; do
	name="${c%%|*}"
	if [ -z "${CASES:-}" ] || [[ " $CASES " == *" $name "* ]]; then
		SEL+=("$c")
	fi
done
if [ ${#SEL[@]} -eq 0 ]; then
	echo "CASES=\"$CASES\" 没匹配到任何用例，可选：" >&2
	for c in "${ALL_CASES[@]}"; do echo "  ${c%%|*}" >&2; done
	exit 1
fi

mkdir -p "$OUT"
total=0
need_poll=0
for c in "${SEL[@]}"; do
	[[ "${c##*|}" == *neg* ]] && total=$((total + NEG_DUR)) || total=$((total + DUR))
	[[ "${c##*|}" == *hbm* ]] && need_poll=1
done
echo "共 ${#SEL[@]} 个用例，最长约 $((total / 60)) 分钟；日志在 $OUT"
echo

# GPU 轮询自己 HBM 里的字时，普通 volatile 读可能一直看不到外部写进来的新值。
# 用 neg-hbm 短跑依次试 -P 1/2/0，第一个能看到新值的用于所有 hbm 用例。
POLL_OK=1
if [ $need_poll = 1 ] && [ -z "${POLL:-}" ]; then
	for p in 1 2 0; do
		plog="$OUT/probe-poll-$p.log"
		printf '[%s] %-16s %-40s ' "$(date +%H:%M:%S)" "probe -P $p" "-m neg-hbm -t 5 -P $p"
		timeout --kill-after=10 60 "$BIN" -m neg-hbm -t 5 -P "$p" ${COMMON[@]+"${COMMON[@]}"} \
			</dev/null >"$plog" 2>&1
		if grep -q '^RESULT ' "$plog"; then
			POLL=$p
			echo "GPU 能看到 HBM 新值，hbm 用例用 -P $p"
			break
		fi
		if grep -q '算子回报' "$plog"; then
			echo
			grep -m1 '算子回报' "$plog"
			exit 1
		fi
		echo "看不到（$(grep -m1 -E 'never saw|算子回报|failed|失败' "$plog" || tail -1 "$plog")）"
	done
	if [ -z "${POLL:-}" ]; then
		POLL_OK=0
		echo "三种轮询方式 GPU 都看不到 HBM 里的新值，hbm 用例跳过（见 $OUT/probe-poll-*.log）"
	fi
	echo
fi

declare -A RES
for c in "${SEL[@]}"; do
	IFS='|' read -r name args kind <<<"$c"
	secs=$DUR
	[[ "$kind" == *neg* ]] && secs=$NEG_DUR
	log="$OUT/$name.log"
	if [[ "$kind" == *hbm* ]]; then
		if [ $POLL_OK = 0 ]; then
			RES[$name]="SKIP 看不到HBM新值"
			printf '[%s] %-16s %-40s SKIP\n' "$(date +%H:%M:%S)" "$name" "$args"
			continue
		fi
		args="$args${POLL:+ -P $POLL}"
	fi
	# shellcheck disable=SC2086
	cmd=("$BIN" $args -t "$secs" ${COMMON[@]+"${COMMON[@]}"})
	printf '[%s] %-16s %-40s ' "$(date +%H:%M:%S)" "$name" "${cmd[*]:1}"
	echo "# ${cmd[*]}" >"$log"
	err="$OUT/.$name.err"
	timeout --signal=INT --kill-after=30 $((secs + 180)) "${cmd[@]}" </dev/null >>"$log" 2>"$err"
	rc=$?
	cat "$err" >>"$log"
	first_err="$(head -1 "$err")"
	rm -f "$err"
	if [ $rc -ge 128 ] && [ $rc -ne 130 ]; then
		first_err="被信号 $((rc - 128)) 杀掉，dmesg 附在日志末尾"
		{ echo "==== dmesg | tail -60 ===="; dmesg | tail -60; } >>"$log" 2>&1
	fi
	line="$(grep '^RESULT ' "$log" | tail -1)"
	if [ -n "$line" ]; then
		RES[$name]="$line"
		v="$(sed -n 's/.*verdict=\([A-Z_]*\).*/\1/p' <<<"$line")"
		echo "$v"
	else
		if [ $rc -eq 124 ] || [ $rc -eq 130 ]; then
			RES[$name]="ERROR timeout"
		elif grep -qE '做不了|请用 -J' <<<"$first_err"; then
			RES[$name]="UNSUPPORTED"
		else
			RES[$name]="ERROR rc=$rc"
		fi
		echo "${RES[$name]}  ($first_err)"
	fi
	sleep 2
done

field() { sed -n "s/.* $2=\([^ ]*\).*/\1/p" <<<"$1"; }

{
	echo
	echo "==================== 汇总  $(date '+%F %T') ===================="
	printf '%-16s %-15s %12s %7s %8s %8s %8s %12s %12s %8s\n' \
		case verdict rounds secs GB/s bad cqe_bad sig_avg_ns sig_max_ns base_ns
	for c in "${SEL[@]}"; do
		name="${c%%|*}"
		r="${RES[$name]}"
		if [[ "$r" == ERROR* ]] || [[ "$r" == SKIP* ]] || [[ "$r" == UNSUPPORTED* ]]; then
			printf '%-16s %-15s   见 %s\n' "$name" "$r" "$OUT/$name.log"
			continue
		fi
		avg="$(field "$r" seen_avg_ns)"; [ -z "$avg" ] && avg="$(field "$r" rd_avg_ns)"
		max="$(field "$r" seen_max_ns)"; [ -z "$max" ] && max="$(field "$r" rd_max_ns)"
		base="$(field "$r" base_ns)"; [ "$base" = 0 ] && base=-
		printf '%-16s %-15s %12s %7s %8s %8s %8s %12s %12s %8s\n' "$name" \
			"$(field "$r" verdict)" "$(field "$r" rounds)" "$(field "$r" secs)" \
			"$(field "$r" gbps)" "$(field "$r" bad)" "$(field "$r" cqe_bad)" "$avg" "$max" "$base"
	done
	echo
	echo "怎么看："
	echo "  neg-*      应为 DETECTOR_OK（负对照抓到旧数据）；DETECTOR_BLIND 时同类正式用例的 PASS 没有说服力"
	echo "  其余用例   PASS = 全程没看到旧数据、CQE 也都对；FAIL 看对应日志里的 [gpu-stale]/[stale]/[cqe-bad]"
	echo "  sig_*_ns   cpu-read 是看到 CQE 后第一次 BAR 读的延迟（应贴近 base_ns = 空闲读延迟）；"
	echo "             cpu-db-* 是门铃 -> GPU 看到；gpu-cq-*/gpu-flag 是 post -> GPU 看到（含传输）"
	echo "  UNSUPPORTED 这台机器缺前提，不是测试失败：gpu-cq-dram 要 MACA 能注册驱动的 CQ 内存，"
	echo "             gpu-cq-hbm 要一个 STARS/CCU/UCP 类型的 JFC ID（JFC_ID=... 传入）"
	echo "  ERROR      其他起不来的情况，看日志末尾"
} | tee "$OUT/summary.txt"
