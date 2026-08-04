#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
#
# URMA write_bw_gpu 客户端：按相同设备顺序连接服务端，记录哪些 -d 能通。
#
# 用法:
#   ./write_bw_gpu_client.sh                         # 连默认 IP，测全部设备
#   ./write_bw_gpu_client.sh 141.61.84.151           # 指定服务端 IP
#   ./write_bw_gpu_client.sh 141.61.84.151 udmac1d1e2
#   SERVER_IP=141.61.84.151 ./write_bw_gpu_client.sh udmac0d1e3
#
# 注意: 先起 write_bw_gpu_server.sh，再起本脚本；两边 DEVICES / BETWEEN_SEC 保持一致。

set -u

UMDK_ROOT="${UMDK_ROOT:-/home/tong/umdk_gpu_isolated}"
RUN_SH="${RUN_SH:-$UMDK_ROOT/run.sh}"
PERFTEST="${PERFTEST:-$UMDK_ROOT/bin/urma_perftest}"

SIZE="${SIZE:-4096}"
ITERS="${ITERS:-50000}"
INLINE="${INLINE:-0}"
EID_IDX="${EID_IDX:-0}"
JETTY="${JETTY:-2}"

# 与用户样例一致：client 默认不加 --gpu-mode；需要时可 export CLIENT_GPU_MODE=peermem
CLIENT_GPU_MODE="${CLIENT_GPU_MODE:-}"

TIMEOUT_SEC="${TIMEOUT_SEC:-180}"
BETWEEN_SEC="${BETWEEN_SEC:-8}"
# 启动前等待，给 server 第一个设备留出拉起时间
INITIAL_WAIT_SEC="${INITIAL_WAIT_SEC:-5}"

DEFAULT_SERVER_IP="141.61.84.151"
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
Usage: $0 [server_ip] [device ...]
   or: $0 [device ...]          # uses SERVER_IP / default IP

Env:
  UMDK_ROOT / SERVER_IP / CLIENT_GPU_MODE
  SIZE/ITERS/INLINE/EID_IDX/JETTY
  TIMEOUT_SEC BETWEEN_SEC INITIAL_WAIT_SEC
  DEVICES
EOF
	exit 0
fi

SERVER_IP="${SERVER_IP:-$DEFAULT_SERVER_IP}"
ARGS=("$@")

# 第一个参数若像 IP，则当作 SERVER_IP
if [[ ${#ARGS[@]} -gt 0 && "${ARGS[0]}" =~ ^[0-9]+\.[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
	SERVER_IP="${ARGS[0]}"
	ARGS=("${ARGS[@]:1}")
fi

if [[ ${#ARGS[@]} -gt 0 ]]; then
	DEVICES=("${ARGS[@]}")
elif [[ -n "${DEVICES:-}" ]]; then
	# shellcheck disable=SC2206
	DEVICES=($DEVICES)
else
	DEVICES=("${DEFAULT_DEVICES[@]}")
fi

if [[ ! -x "$RUN_SH" ]]; then
	echo "ERROR: run.sh not found/executable: $RUN_SH" >&2
	exit 1
fi
if [[ ! -x "$PERFTEST" ]]; then
	echo "ERROR: urma_perftest not found/executable: $PERFTEST" >&2
	exit 1
fi

LOG_DIR="${LOG_DIR:-./write_bw_gpu_logs}"
mkdir -p "$LOG_DIR"
STAMP="$(date +%Y%m%d_%H%M%S)"
SUMMARY="$LOG_DIR/client_summary_${STAMP}.txt"

echo "=== write_bw_gpu CLIENT ==="
echo "SERVER_IP=$SERVER_IP  UMDK_ROOT=$UMDK_ROOT  TIMEOUT=${TIMEOUT_SEC}s"
echo "params: -s $SIZE -n $ITERS -I $INLINE --eid_idx $EID_IDX --ctp -J $JETTY"
if [[ -n "$CLIENT_GPU_MODE" ]]; then
	echo "CLIENT_GPU_MODE=$CLIENT_GPU_MODE"
else
	echo "CLIENT_GPU_MODE=<none> (match sample cmd)"
fi
echo "devices: ${DEVICES[*]}"
echo "summary -> $SUMMARY"
echo

echo "Waiting ${INITIAL_WAIT_SEC}s for server first device..."
sleep "$INITIAL_WAIT_SEC"

pass=0
fail=0
ok_list=()
bad_list=()

for dev in "${DEVICES[@]}"; do
	log="$LOG_DIR/client_${dev}_${STAMP}.log"
	echo "------------------------------------------------------------"
	echo "[CLIENT] device=$dev -> $SERVER_IP  (log: $log)"
	echo "------------------------------------------------------------"

	cmd=(
		sudo "$RUN_SH" "$PERFTEST" write_bw_gpu
	)
	if [[ -n "$CLIENT_GPU_MODE" ]]; then
		cmd+=(--gpu-mode="$CLIENT_GPU_MODE")
	fi
	cmd+=(
		-d "$dev"
		-s "$SIZE"
		-n "$ITERS"
		-I "$INLINE"
		--eid_idx "$EID_IDX"
		--ctp
		-S "$SERVER_IP"
		-J "$JETTY"
	)

	echo "+ ${cmd[*]}" | tee "$log"
	set +e
	timeout --foreground "$TIMEOUT_SEC" "${cmd[@]}" 2>&1 | tee -a "$log"
	rc=${PIPESTATUS[0]}
	set -e

	if [[ $rc -eq 0 ]]; then
		echo "[CLIENT] $dev PASS (rc=0)" | tee -a "$SUMMARY"
		ok_list+=("$dev")
		pass=$((pass + 1))
	elif [[ $rc -eq 124 ]]; then
		echo "[CLIENT] $dev TIMEOUT (${TIMEOUT_SEC}s, rc=124)" | tee -a "$SUMMARY"
		bad_list+=("$dev")
		fail=$((fail + 1))
	else
		echo "[CLIENT] $dev FAIL (rc=$rc)" | tee -a "$SUMMARY"
		bad_list+=("$dev")
		fail=$((fail + 1))
	fi

	echo
	sleep "$BETWEEN_SEC"
done

{
	echo "=== CLIENT DONE: pass=$pass fail=$fail ==="
	echo "OK  devices: ${ok_list[*]:-<none>}"
	echo "BAD devices: ${bad_list[*]:-<none>}"
} | tee -a "$SUMMARY"

# 有失败时非 0，方便脚本判断
[[ $fail -eq 0 ]]
