#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# write_lat_gpu 客户端矩阵脚本
#
# 与服务端脚本按相同顺序跑 9 组:
#   server gpu-mode = {default, peermem, proxy}
#   × client gpu-mode = {default, peermem, proxy}
#
# 用法:
#   1. 先在服务端启动 write_lat_gpu_server.sh
#   2. 再在客户端启动本脚本
#
# default = 不加 --gpu-mode (memalign, 与原 write_lat 等价)
#
# 可用环境变量覆盖:
#   UMDK_DIR  DEV  SIZE  ITERS  INLINE  EID_IDX  SERVER_IP
#   CLIENT_START_DELAY  INTER_RUN_SLEEP  LOG_DIR

set -uo pipefail

UMDK_DIR="${UMDK_DIR:-/home/tong/umdk_gpu_isolated}"
RUN_SH="${UMDK_DIR}/run.sh"
PERFTEST="${UMDK_DIR}/bin/urma_perftest"
DEV="${DEV:-udmac0d1e2}"
SIZE="${SIZE:-4096}"
ITERS="${ITERS:-50000}"
INLINE="${INLINE:-0}"
EID_IDX="${EID_IDX:-0}"
SERVER_IP="${SERVER_IP:-141.61.84.151}"
CLIENT_START_DELAY="${CLIENT_START_DELAY:-8}"
INTER_RUN_SLEEP="${INTER_RUN_SLEEP:-3}"
LOG_DIR="${LOG_DIR:-${UMDK_DIR}/logs/write_lat_gpu_matrix}"

MODES=(default peermem proxy)

mkdir -p "$LOG_DIR"

gpu_mode_flag() {
	local mode="$1"
	if [[ "$mode" == "default" ]]; then
		return 0
	fi
	printf '%s' "--gpu-mode=${mode}"
}

echo "============================================================"
echo " write_lat_gpu CLIENT  3x3 matrix (9 runs)"
echo " UMDK_DIR=$UMDK_DIR"
echo " DEV=$DEV  SIZE=$SIZE  ITERS=$ITERS"
echo " SERVER_IP=$SERVER_IP"
echo " LOG_DIR=$LOG_DIR"
echo " 请先启动服务端, 再启动本脚本"
echo "============================================================"

run_idx=0
pass=0
fail=0
failed_cases=()

for srv_mode in "${MODES[@]}"; do
	for cli_mode in "${MODES[@]}"; do
		run_idx=$((run_idx + 1))
		flag="$(gpu_mode_flag "$cli_mode")"
		log="${LOG_DIR}/$(printf '%02d' "$run_idx")_srv-${srv_mode}_cli-${cli_mode}.client.log"

		echo
		echo "------------------------------------------------------------"
		echo " [${run_idx}/9] CLIENT gpu-mode=${cli_mode}  (expect SERVER gpu-mode=${srv_mode})"
		echo " wait ${CLIENT_START_DELAY}s for server listen ..."
		echo " log: $log"
		echo "------------------------------------------------------------"
		sleep "$CLIENT_START_DELAY"

		cmd=(sudo "$RUN_SH" "$PERFTEST" write_lat_gpu)
		if [[ -n "$flag" ]]; then
			cmd+=("$flag")
		fi
		cmd+=(-d "$DEV" -s "$SIZE" -n "$ITERS" -I "$INLINE" --eid_idx "$EID_IDX" --ctp -S "$SERVER_IP")

		printf '+ %s\n' "${cmd[*]}" | tee "$log"
		"${cmd[@]}" 2>&1 | tee -a "$log"
		rc=${PIPESTATUS[0]}

		if [[ "$rc" -eq 0 ]]; then
			echo "[${run_idx}/9] PASS  server=${srv_mode} client=${cli_mode}" | tee -a "$log"
			pass=$((pass + 1))
		else
			echo "[${run_idx}/9] FAIL  server=${srv_mode} client=${cli_mode}  rc=${rc}" | tee -a "$log"
			fail=$((fail + 1))
			failed_cases+=("server=${srv_mode} client=${cli_mode} rc=${rc}")
		fi

		if [[ "$run_idx" -lt 9 ]]; then
			echo "sleep ${INTER_RUN_SLEEP}s before next connect ..."
			sleep "$INTER_RUN_SLEEP"
		fi
	done
done

echo
echo "============================================================"
echo " CLIENT done: ${pass} pass, ${fail} fail  (total ${run_idx})"
if [[ "$fail" -gt 0 ]]; then
	echo " failed:"
	printf '  - %s\n' "${failed_cases[@]}"
fi
echo " logs: $LOG_DIR"
echo "============================================================"

[[ "$fail" -eq 0 ]]
