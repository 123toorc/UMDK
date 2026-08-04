#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# URMA write_bw_gpu 服务端：按设备逐个拉起，配合 client 脚本探测哪些 -d 能通。
#
# 用法:
#   ./write_bw_gpu_server.sh                 # 依次测默认设备列表
#   ./write_bw_gpu_server.sh udmac1d1e2      # 只测指定设备
#   DEVICES="udmac0d1e2 udmac1d1e2" ./write_bw_gpu_server.sh
#
# 建议: 先起本脚本，再在对端起 write_bw_gpu_client.sh（两边设备顺序一致）。

set -u

UMDK_ROOT="${UMDK_ROOT:-/home/tong/umdk_gpu_isolated}"
RUN_SH="${RUN_SH:-$UMDK_ROOT/run.sh}"
PERFTEST="${PERFTEST:-$UMDK_ROOT/bin/urma_perftest}"

SIZE="${SIZE:-4096}"
ITERS="${ITERS:-50000}"
INLINE="${INLINE:-0}"
EID_IDX="${EID_IDX:-0}"
JETTY="${JETTY:-2}"
GPU_MODE="${GPU_MODE:-peermem}"

# 单设备超时（秒）：等 client 连上并跑完；超时则换下一台
TIMEOUT_SEC="${TIMEOUT_SEC:-180}"
# 设备之间的间隔，需与 client 侧 BETWEEN_SEC 对齐
BETWEEN_SEC="${BETWEEN_SEC:-8}"

DEFAULT_DEVICES=(
	udmac0d1e2
	udmac0d1e3
	udmac0d1e4
	udmac1d1e2
	udmac1d1e3
	udmac1d1e4
)

if [[ "${1:-}" == "-h" || "${1:-}" == "--help" ]]; then
	cat <<EOF
Usage: $0 [device ...]

Env:
  UMDK_ROOT     default: /home/tong/umdk_gpu_isolated
  GPU_MODE      default: peermem
  SIZE/ITERS/INLINE/EID_IDX/JETTY
  TIMEOUT_SEC   per-device timeout (default 180)
  BETWEEN_SEC   pause between devices (default 8)
  DEVICES       space-separated override list
EOF
	exit 0
fi

if [[ ! -x "$RUN_SH" ]]; then
	echo "ERROR: run.sh not found/executable: $RUN_SH" >&2
	exit 1
fi
if [[ ! -x "$PERFTEST" ]]; then
	echo "ERROR: urma_perftest not found/executable: $PERFTEST" >&2
	exit 1
fi

if [[ $# -gt 0 ]]; then
	DEVICES=("$@")
elif [[ -n "${DEVICES:-}" ]]; then
	# shellcheck disable=SC2206
	DEVICES=($DEVICES)
else
	DEVICES=("${DEFAULT_DEVICES[@]}")
fi

LOG_DIR="${LOG_DIR:-./write_bw_gpu_logs}"
mkdir -p "$LOG_DIR"
STAMP="$(date +%Y%m%d_%H%M%S)"
SUMMARY="$LOG_DIR/server_summary_${STAMP}.txt"

echo "=== write_bw_gpu SERVER ==="
echo "UMDK_ROOT=$UMDK_ROOT  GPU_MODE=$GPU_MODE  TIMEOUT=${TIMEOUT_SEC}s"
echo "params: -s $SIZE -n $ITERS -I $INLINE --eid_idx $EID_IDX -J $JETTY"
echo "devices: ${DEVICES[*]}"
echo "summary -> $SUMMARY"
echo

pass=0
fail=0

for dev in "${DEVICES[@]}"; do
	log="$LOG_DIR/server_${dev}_${STAMP}.log"
	echo "------------------------------------------------------------"
	echo "[SERVER] device=$dev  (log: $log)"
	echo "------------------------------------------------------------"

	cmd=(
		sudo "$RUN_SH" "$PERFTEST" write_bw_gpu
		--gpu-mode="$GPU_MODE"
		-d "$dev"
		-s "$SIZE"
		-n "$ITERS"
		-I "$INLINE"
		--eid_idx "$EID_IDX"
		-J "$JETTY"
	)

	echo "+ ${cmd[*]}" | tee "$log"
	set +e
	timeout --foreground "$TIMEOUT_SEC" "${cmd[@]}" 2>&1 | tee -a "$log"
	rc=${PIPESTATUS[0]}
	set -e

	# timeout(1) returns 124 on timeout
	if [[ $rc -eq 0 ]]; then
		echo "[SERVER] $dev PASS (rc=0)" | tee -a "$SUMMARY"
		pass=$((pass + 1))
	elif [[ $rc -eq 124 ]]; then
		echo "[SERVER] $dev TIMEOUT (${TIMEOUT_SEC}s, rc=124)" | tee -a "$SUMMARY"
		fail=$((fail + 1))
	else
		echo "[SERVER] $dev FAIL (rc=$rc)" | tee -a "$SUMMARY"
		fail=$((fail + 1))
	fi

	echo
	sleep "$BETWEEN_SEC"
done

echo "=== SERVER DONE: pass=$pass fail=$fail ===" | tee -a "$SUMMARY"
exit 0
