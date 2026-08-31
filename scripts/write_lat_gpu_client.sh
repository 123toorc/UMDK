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
# default = 不加 --gpu-mode (memalign)
#
# 每个 log 前两行:
#   1) 客户端命令
#   2) 服务端命令
# 其后空一行, 再接本次 urma_perftest 输出.
#
# 可用环境变量覆盖:
#   UMDK_DIR  DEV  SIZE  N  I  EID  SERVER_IP
#   CLIENT_START_DELAY  INTER_RUN_SLEEP

UMDK_DIR="${UMDK_DIR:-/home/tong/umdk_gpu_isolated}"
BASE_CMD="${UMDK_DIR}/run.sh ${UMDK_DIR}/bin/urma_perftest"
DEV="${DEV:-udmac0d1e2}"
SIZE="${SIZE:-4096}"
N="${N:-50000}"
I="${I:-0}"
EID="${EID:-0}"
CTP="--ctp"
SERVER_IP="${SERVER_IP:-141.61.84.151}"
CLIENT_START_DELAY="${CLIENT_START_DELAY:-8}"
INTER_RUN_SLEEP="${INTER_RUN_SLEEP:-3}"
SUB_CMD="write_lat_gpu"

modes=("default" "peermem" "proxy")

gpu_arg_for_mode() {
    case "$1" in
        default) echo "" ;;
        peermem) echo "--gpu-mode=peermem" ;;
        proxy) echo "--gpu-mode=proxy" ;;
        *) echo "" ;;
    esac
}

fmt_cmd() {
    echo "$1" | tr -s ' '
}

build_server_cmd() {
    local gpu_arg
    gpu_arg="$(gpu_arg_for_mode "$1")"
    fmt_cmd "sudo $BASE_CMD $SUB_CMD $gpu_arg -d $DEV -s $SIZE -n $N -I $I --eid_idx $EID $CTP"
}

build_client_cmd() {
    local gpu_arg
    gpu_arg="$(gpu_arg_for_mode "$1")"
    fmt_cmd "sudo $BASE_CMD $SUB_CMD $gpu_arg -d $DEV -s $SIZE -n $N -I $I --eid_idx $EID $CTP -S $SERVER_IP"
}

# ----- 自动创建递增运行目录 -----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RUNS_DIR="$SCRIPT_DIR/runs"
mkdir -p "$RUNS_DIR"

max_num=0
for d in "$RUNS_DIR"/run_*; do
    if [ -d "$d" ]; then
        num=$(basename "$d" | cut -d'_' -f2)
        num=$((10#$num))
        [ "$num" -gt "$max_num" ] && max_num=$num
    fi
done
next_num=$((max_num + 1))
RUN_DIR="$RUNS_DIR/$(printf "run_%03d" "$next_num")"
mkdir -p "$RUN_DIR"
echo "====> 本次结果将保存在: $RUN_DIR"

# ----- 创建内部目录结构 -----
for cli_mode in "${modes[@]}"; do
    mkdir -p "$RUN_DIR/client_results/lat/$cli_mode"
done

echo "============================================================"
echo " write_lat_gpu CLIENT  3x3 matrix (9 runs)"
echo " DEV=$DEV  SIZE=$SIZE  N=$N  SERVER_IP=$SERVER_IP"
echo " 请先启动服务端, 再启动本脚本"
echo "============================================================"

run_idx=0
pass=0
fail=0
failed_cases=()

for srv_mode in "${modes[@]}"; do
    for cli_mode in "${modes[@]}"; do
        run_idx=$((run_idx + 1))
        srv_file="${srv_mode// /_}"
        cli_file="${cli_mode// /_}"
        logfile="$RUN_DIR/client_results/lat/$cli_mode/client_${cli_file}_srv_${srv_file}_${SIZE}.log"

        server_cmd="$(build_server_cmd "$srv_mode")"
        client_cmd="$(build_client_cmd "$cli_mode")"

        echo
        echo "[$(date)] [${run_idx}/9] Starting client: srv_mode=$srv_mode, cli_mode=$cli_mode, size=$SIZE"
        echo "  client: $client_cmd"
        echo "  server: $server_cmd"
        echo "  wait ${CLIENT_START_DELAY}s for server listen ..."
        echo "  log: $logfile"
        sleep "$CLIENT_START_DELAY"

        echo "$client_cmd" > "$logfile"
        echo "$server_cmd" >> "$logfile"
        printf "\n" >> "$logfile"

        # shellcheck disable=SC2086
        $client_cmd >> "$logfile" 2>&1
        rc=$?

        if [ "$rc" -eq 0 ]; then
            echo "[$(date)] [${run_idx}/9] PASS  server=$srv_mode client=$cli_mode" | tee -a "$logfile"
            pass=$((pass + 1))
        else
            echo "[$(date)] [${run_idx}/9] FAIL  server=$srv_mode client=$cli_mode  rc=$rc" | tee -a "$logfile"
            fail=$((fail + 1))
            failed_cases+=("server=$srv_mode client=$cli_mode rc=$rc")
        fi

        if [ "$run_idx" -lt 9 ]; then
            echo "sleep ${INTER_RUN_SLEEP}s before next connect ..."
            sleep "$INTER_RUN_SLEEP"
        fi
    done
done

echo
echo "============================================================"
echo "[$(date)] All client tests completed. Results in: $RUN_DIR"
echo " CLIENT done: ${pass} pass, ${fail} fail  (total ${run_idx})"
if [ "$fail" -gt 0 ]; then
    echo " failed:"
    printf '  - %s\n' "${failed_cases[@]}"
fi
echo "============================================================"

[ "$fail" -eq 0 ]
