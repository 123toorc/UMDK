#!/bin/bash

SERVER_IP="141.61.84.151"
BASE_CMD="/home/tong/umdk_gpu_isolated/run.sh /home/tong/umdk_gpu_isolated/bin/urma_perftest"
DEV="udmac1d1e2"
N=50000
I=0
EID=0
CTP="--ctp"

test_types=("bw" "lat")
sizes=(1024 2048 4096 8192 16384 32768 65536 131072 262144 524288 1048576)

# bw: 不跑 Local PCIe(proxy)；lat: 三种都跑
# 客户端永远不加 --gpu-mode，mode 只用于结果目录分类（需与 server 侧对齐）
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

# ----- 自动创建递增运行目录 -----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RUNS_DIR="$SCRIPT_DIR/runs"
mkdir -p "$RUNS_DIR"

max_num=0
for d in "$RUNS_DIR"/run_*; do
    if [ -d "$d" ]; then
        num=$(basename "$d" | cut -d'_' -f2)
        num=$((10#$num))
        [ $num -gt $max_num ] && max_num=$num
    fi
done
next_num=$((max_num + 1))
RUN_DIR="$RUNS_DIR/$(printf "run_%03d" $next_num)"
mkdir -p "$RUN_DIR"
echo "====> 本次结果将保存在: $RUN_DIR"

# ----- 创建内部目录结构 -----
for t in "${test_types[@]}"; do
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for mode in "${modes[@]}"; do
        mkdir -p "$RUN_DIR/client_results/$t/$mode"
    done
done

# ----- 执行测试（客户端永远不加 --gpu-mode）-----
for t in "${test_types[@]}"; do
    sub_cmd="write_${t}_gpu"
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for mode in "${modes[@]}"; do
        gpu_arg="$(gpu_arg_for_mode "$mode")"
        for size in "${sizes[@]}"; do
            mode_file="${mode// /_}"
            result_file="$RUN_DIR/client_results/$t/$mode/result_${mode_file}_${size}.log"
            echo "[$(date)] Running client: type=$t, mode=$mode, size=$size (no --gpu-mode)"
            cmd="$BASE_CMD $sub_cmd $gpu_arg -d $DEV -s $size -n $N -I $I --eid_idx $EID $CTP -S $SERVER_IP -J 4"

            echo "$cmd" > "$result_file"
            printf "\n\n" >> "$result_file"

            # shellcheck disable=SC2086
            $cmd >> "$result_file" 2>&1

            echo "[$(date)] Client finished: type=$t, mode=$mode, size=$size"
        done
    done
done

# ----- 自动创建递增运行目录 -----
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RUNS_DIR="$SCRIPT_DIR/runs"
mkdir -p "$RUNS_DIR"

max_num=0
for d in "$RUNS_DIR"/run_*; do
    if [ -d "$d" ]; then
        num=$(basename "$d" | cut -d'_' -f2)
        num=$((10#$num))
        [ $num -gt $max_num ] && max_num=$num
    fi
done
next_num=$((max_num + 1))
RUN_DIR="$RUNS_DIR/$(printf "run_%03d" $next_num)"
mkdir -p "$RUN_DIR"
echo "====> 本次结果将保存在: $RUN_DIR"

# ----- 创建内部目录结构 -----
for t in "${test_types[@]}"; do
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for mode in "${modes[@]}"; do
        mkdir -p "$RUN_DIR/client_results/$t/$mode"
    done
done

# ----- 执行测试（客户端永远不加 --gpu-mode）-----
for t in "${test_types[@]}"; do
    sub_cmd="write_${t}_gpu"
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for mode in "${modes[@]}"; do
        gpu_arg="$(gpu_arg_for_mode "$mode")"
        for size in "${sizes[@]}"; do
            mode_file="${mode// /_}"
            result_file="$RUN_DIR/client_results/$t/$mode/result_${mode_file}_${size}.log"
            echo "[$(date)] Running client: type=$t, mode=$mode, size=$size (no --gpu-mode)"
            cmd="$BASE_CMD $sub_cmd $gpu_arg -d $DEV -s $size -n $N -I $I --eid_idx $EID $CTP -S $SERVER_IP -J 4"

            echo "$cmd" > "$result_file"
            printf "\n\n" >> "$result_file"

            # shellcheck disable=SC2086
            $cmd >> "$result_file" 2>&1

            echo "[$(date)] Client finished: type=$t, mode=$mode, size=$size"
        done
    done
done

echo "[$(date)] All client tests completed. Results in: $RUN_DIR"
