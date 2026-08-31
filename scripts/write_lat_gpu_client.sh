#!/bin/bash
#
# write_gpu 客户端矩阵脚本
# 与 write_lat_gpu_server.sh 按相同顺序跑:
#   test_type -> server_mode -> client_mode -> size
#
# 用法: 先启动服务端, 再启动本脚本.
#
# H2H          = 不加 --gpu-mode
# PeerMem      = --gpu-mode=peermem
# Local PCIe   = --gpu-mode=proxy
#
# 每个 log 前两行:
#   1) 客户端命令
#   2) 服务端命令

SERVER_IP="${SERVER_IP:-141.61.84.151}"
BASE_CMD="/home/tong/umdk_gpu_isolated/run.sh /home/tong/umdk_gpu_isolated/bin/urma_perftest"
DEV="${DEV:-udmac1d1e2}"
N="${N:-50000}"
I="${I:-0}"
EID="${EID:-0}"
CTP="--ctp"
# 每次连接前等待服务端 listen; 可设 CONNECT_DELAY=0 关掉
CONNECT_DELAY="${CONNECT_DELAY:-2}"

# 两边必须一致
test_types=("bw" "lat")
# bw: 不跑 Local PCIe(proxy)；lat: 三种都跑
sizes=(1024 2048 4096 8192 16384 32768 65536 131072 262144 524288 1048576)

gpu_arg_for_mode() {
    case "$1" in
        H2H) echo "" ;;
        PeerMem) echo "--gpu-mode=peermem" ;;
        "Local PCIe") echo "--gpu-mode=proxy" ;;
        *) echo "" ;;
    esac
}

modes_for_type() {
    case "$1" in
        bw) echo "H2H|PeerMem" ;;
        lat) echo "H2H|PeerMem|Local PCIe" ;;
        *) echo "H2H|PeerMem|Local PCIe" ;;
    esac
}

fmt_cmd() {
    echo "$1" | tr -s ' '
}

build_server_cmd() {
    local sub_cmd="$1"
    local gpu_arg="$2"
    local size="$3"
    fmt_cmd "$BASE_CMD $sub_cmd $gpu_arg -d $DEV -s $size -n $N -I $I --eid_idx $EID $CTP"
}

build_client_cmd() {
    local sub_cmd="$1"
    local gpu_arg="$2"
    local size="$3"
    fmt_cmd "$BASE_CMD $sub_cmd $gpu_arg -d $DEV -s $size -n $N -I $I --eid_idx $EID $CTP -S $SERVER_IP -J 1"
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
for t in "${test_types[@]}"; do
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for srv_mode in "${modes[@]}"; do
        srv_file="${srv_mode// /_}"
        for cli_mode in "${modes[@]}"; do
            cli_file="${cli_mode// /_}"
            mkdir -p "$RUN_DIR/client_results/$t/srv_${srv_file}_cli_${cli_file}"
        done
    done
done

echo "请先启动服务端, 再启动本脚本. 循环: type -> server_mode -> client_mode -> size"

for t in "${test_types[@]}"; do
    sub_cmd="write_${t}_gpu"
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for srv_mode in "${modes[@]}"; do
        srv_gpu_arg="$(gpu_arg_for_mode "$srv_mode")"
        srv_file="${srv_mode// /_}"
        for cli_mode in "${modes[@]}"; do
            cli_gpu_arg="$(gpu_arg_for_mode "$cli_mode")"
            cli_file="${cli_mode// /_}"
            for size in "${sizes[@]}"; do
                result_file="$RUN_DIR/client_results/$t/srv_${srv_file}_cli_${cli_file}/result_srv_${srv_file}_cli_${cli_file}_${size}.log"
                server_cmd="$(build_server_cmd "$sub_cmd" "$srv_gpu_arg" "$size")"
                client_cmd="$(build_client_cmd "$sub_cmd" "$cli_gpu_arg" "$size")"

                echo "[$(date)] Running client: type=$t, srv_mode=$srv_mode, cli_mode=$cli_mode, size=$size"
                echo "  client: $client_cmd"
                echo "  server: $server_cmd"
                if [ "${CONNECT_DELAY:-0}" -gt 0 ]; then
                    sleep "$CONNECT_DELAY"
                fi

                echo "$client_cmd" > "$result_file"
                echo "$server_cmd" >> "$result_file"
                printf "\n\n" >> "$result_file"

                # shellcheck disable=SC2086
                $client_cmd >> "$result_file" 2>&1

                echo "[$(date)] Client finished: type=$t, srv_mode=$srv_mode, cli_mode=$cli_mode, size=$size"
            done
        done
    done
done

echo "[$(date)] All client tests completed. Results in: $RUN_DIR"
