#!/bin/bash
#
# No Snoop 矩阵：GPU DevCtl 的 Enable No Snoop 关/开 × 注册方式，每一格单独跑一次
# ns_probe 并用 hisi_ptt 抓包，最后打印每格目标页 TLP 的 NS 位。
#
#   sudo ./ptt_ns_matrix.sh                 # 默认：off/on × DRAM 页 Mapped/Default，写和读
#   sudo HOLE=1 ./ptt_ns_matrix.sh          # 每个 NS 设置再加一格 0x700000000000 空洞读，
#                                           # 这是唯一能测 IoMemory 的一格（MACA 拒绝把
#                                           # RAM 页注册成 IoMemory，rc=2）
#
# sink MWr 一列是抓包完整性的对照：ns_probe 在目标访问之后往 sink 页写
# NS_PROBE_FLUSH 次（默认 600000），把 hisi_ptt 没满的 4M 硬件缓冲推出来。
# 这一列远小于 FLUSH 的话，那一格的目标计数不可信。
#   sudo NS_MODES=keep ./ptt_ns_matrix.sh   # 不改 DevCtl，只看当前配置
#
# 只碰自有 DRAM 页（以及显式打开的低半区空洞），不碰 UB、不碰 bit 47 以上，
# 不会挂机。DevCtl 原值存到 $OUT/devctl.orig，退出时（包括 Ctrl-C）恢复。
# 跑之前停掉其它用这张 GPU 的程序：No Snoop 开关对所有正在跑的业务都生效。
set -u

OUT=${OUT:-/var/tmp/gda-ns/$(date +%Y%m%d-%H%M%S)}
BDF=${BDF:-0000:a1:00.0}
PTT=${PTT:-hisi_ptt6_2}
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
[ -x "$PROBE" ] || die "$PROBE missing, run ./build_ns_probe.sh"
command -v setpci >/dev/null || die "setpci missing (pciutils)"
# req 只看 GPU 发出的请求；port 按 Root Port 过滤，和旧脚本的 PTT_FILTER=port 一样
case ${PTT_FILTER:-req} in
req) REQ=$(cat "$SYSFS/$PTT/requester_filters/$BDF") || die "no PTT requester filter for $BDF on $PTT" ;;
port) REQ=$(cat "$SYSFS/$PTT/root_port_filters/${RP:-0000:a0:08.0}") || die "no PTT root port filter" ;;
*) die "PTT_FILTER=$PTT_FILTER, want req|port" ;;
esac
mkdir -p "$OUT"
TRIGGER=$OUT/go
PMU_CPUS=$(cat "$SYSFS/$PTT/cpumask" 2>/dev/null)
[ -n "$CPU" ] || CPU=${PMU_CPUS%%[,-]*}
[ -n "$CPU" ] || CPU=192
echo "[ptt] $PTT cpumask=${PMU_CPUS:-?} using -C $CPU, filter=${PTT_FILTER:-req}:$REQ"
if pgrep -a -x perf; then
	echo "!!! other perf processes are running (above); hisi_ptt allows one trace at a time"
fi

devctl() { setpci -s "$BDF" CAP_EXP+8.w; }
show_devctl() {
	local v=$((16#$(devctl)))
	printf '%s DevCtl=0x%04x RlxdOrd=%d NoSnoop=%d\n' "$1" "$v" $(((v >> 4) & 1)) $(((v >> 11) & 1))
}

ORIG=$(devctl) || die "cannot read DevCtl of $BDF"
echo "$ORIG" >"$OUT/devctl.orig"
lspci -s "$BDF" -vv 2>/dev/null | grep -A2 -E '^\s+DevCtl:' >"$OUT/devctl.lspci"
show_devctl "[orig]" | tee "$OUT/devctl.txt"
cat "$OUT/devctl.lspci"

restore() {
	setpci -s "$BDF" CAP_EXP+8.w="$ORIG"
	show_devctl "[restored]" | tee -a "$OUT/devctl.txt"
}
trap restore EXIT
trap 'exit 130' INT TERM

set_ns() {
	case $1 in
	off) setpci -s "$BDF" CAP_EXP+8.w=0000:0800 ;;
	on) setpci -s "$BDF" CAP_EXP+8.w=0800:0800 ;;
	keep) ;;
	*) die "NS_MODES entry $1, want off|on|keep" ;;
	esac
}

# cell <ns> <reg> <op> <count>
cell() {
	local ns=$1 reg=$2 op=$3 n=$4 dir pa size sink rc pid gate base cur perfmb raw
	dir=$OUT/ns-$ns-$reg-$op
	mkdir -p "$dir"
	show_devctl "[before]" >"$dir/devctl.txt"
	echo
	echo "=== NoSnoopEn=$ns reg=$reg op=$op count=$n -> $dir"
	rm -f "$TRIGGER"
	# 和 ptt_doorbell_capture.sh 同一个流程：perf 放后台，ns_probe 先只写 sink 页，
	# perf.data 多长出一块 4M 才放行目标访问
	NS_PROBE_ALLOW_HOLE=$([ "$reg" = hole ] && echo 1 || echo 0) NS_PROBE_TRIGGER=$TRIGGER \
	perf record -C "$CPU" -m 4M,$AUX --no-buildid -o "$dir/ptt.data" \
		-e "$PTT/filter=$REQ,type=7,direction=2,format=1/" \
		-- stdbuf -oL -eL "$PROBE" "$reg" "$op" "$n" >"$dir/run.log" 2>&1 &
	pid=$!
	gate=NOFLOW
	base=0
	for _ in $(seq 200); do
		sleep 0.3
		kill -0 $pid 2>/dev/null || break
		cur=$(stat -c %s "$dir/ptt.data" 2>/dev/null || echo 0)
		[ "$base" = 0 ] && base=$cur
		if [ "$cur" -ge $((base + 4 * 1024 * 1024)) ]; then
			gate=OK
			break
		fi
	done
	echo "--- perf.data $base -> ${cur:-0} bytes before release: $gate"
	touch "$TRIGGER"
	wait $pid
	rc=$?
	perfmb=$(sed -n 's/.*Captured and wrote \([0-9.]* MB\).*/\1/p' "$dir/run.log" | tr -d ' ')
	python3 "$HERE/ptt_raw_scan.py" "$dir/ptt.data" >"$dir/raw.txt" 2>"$dir/raw.err"
	raw=$(sed -n 's/^decoded \([0-9]*\) 8DW packets.*/\1/p' "$dir/raw.err")
	grep -E 'perf record|error|Error|failed' "$dir/run.log" | grep -v '^\[ns\]'
	show_devctl "[after]" >>"$dir/devctl.txt"
	grep '^\[ns\]' "$dir/run.log"
	perf report -i "$dir/ptt.data" --stdio --dump-raw-trace 2>/dev/null |
		python3 "$HERE/ptt_decode.py" >"$dir/tlp.txt" 2>"$dir/tally.txt"
	pa=$(sed -n 's/.*target pa=\(0x[0-9a-f]*\) size=.*/\1/p' "$dir/run.log")
	size=$(sed -n 's/.*target pa=0x[0-9a-f]* size=\(0x[0-9a-f]*\).*/\1/p' "$dir/run.log")
	sink=$(sed -n 's/.*sink pa=\(0x[0-9a-f]*\).*/\1/p' "$dir/run.log")
	if grep -q REG_REFUSED "$dir/run.log"; then
		echo "--- mcHostRegister refused this page, kernel not run"
		printf '%s\t%s\t%s\tREG_REFUSED\n' "$ns" "$reg" "$op" >>"$OUT/summary.tsv"
		return
	fi
	if [ "$rc" != 0 ] || [ -z "$pa" ] || [ -z "$sink" ]; then
		echo "!!! ns_probe did not report its pages, see $dir/run.log"
		printf '%s\t%s\t%s\tFAILED\n' "$ns" "$reg" "$op" >>"$OUT/summary.tsv"
		return
	fi
	python3 "$HERE/ptt_ns_summary.py" "$dir/tlp.txt" "$pa" "$size" "$sink" \
		"$ns" "$reg" "$op" "$(sed -n 's/.*DevCtl=\(0x[0-9a-f]*\).*/\1/p' "$dir/devctl.txt" | paste -sd'>')" \
		"$gate" "${perfmb:-?}" "${raw:-?}" \
		>>"$OUT/summary.tsv"
}

: >"$OUT/summary.tsv"
for ns in $NS_MODES; do
	set_ns "$ns"
	show_devctl "[set $ns]"
	for reg in $REGS; do
		cell "$ns" "$reg" "$OP" "$COUNT"
	done
	if [ "$HOLE" = 1 ]; then
		cell "$ns" hole read 200
	fi
done

echo
echo "===== summary ($OUT/summary.tsv) ====="
{
	printf 'NoSnoopEn\treg\top\tDevCtl(before>after)\tgate\tperf\traw pkts\tMWr ns=0\tMWr ns=1\tMRd ns=0\tMRd ns=1\tRO=1\tsink MWr\tTLPs\tother GPU TLPs\n'
	cat "$OUT/summary.tsv"
} | column -t -s $'\t'
echo
echo "NS=1 counts on the target page are the answer: which NoSnoopEn x reg cells set the bit."
echo "Trust a cell only if gate=OK and sink MWr is close to NS_PROBE_FLUSH (default 600000)."
echo "raw pkts comes from ptt_raw_scan.py (no perf report); if it is large but TLPs is 0, the perf report path is broken."
