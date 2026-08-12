#!/bin/bash

BASE_CMD="/home/tong/umdk_gpu_isolated/run.sh /home/tong/umdk_gpu_isolated/bin/urma_perftest"
DEV="udmac1d1e2"
N=50000
I=0
EID=0
CTP="--ctp"

test_types=("bw" "lat")
# 显示名 / 目录名；实际 --gpu-mode 在下面映射
# bw: 不跑 Local PCIe(proxy)；lat: 三种都跑
modes_all=("H2H" "PeerMem" "Local PCIe")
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
        mkdir -p "$RUN_DIR/server_results/$t/$mode"
    done
done

# ----- 执行测试（服务器端传递 --gpu-mode）-----
for t in "${test_types[@]}"; do
    sub_cmd="write_${t}_gpu"
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for mode in "${modes[@]}"; do
        gpu_arg="$(gpu_arg_for_mode "$mode")"
        for size in "${sizes[@]}"; do
            # 文件名里空格换成下划线，避免不好处理
            mode_file="${mode// /_}"
            logfile="$RUN_DIR/server_results/$t/$mode/server_${mode_file}_${size}.log"
            echo "[$(date)] Starting server: type=$t, mode=$mode, size=$size"
            cmd="$BASE_CMD $sub_cmd -d $DEV -s $size -n $N -I $I --eid_idx $EID $CTP -J 4"

            echo "$cmd" > "$logfile"
            printf "\n\n" >> "$logfile"

            # shellcheck disable=SC2086
            $cmd >> "$logfile" 2>&1

            echo "[$(date)] Server finished: type=$t, mode=$mode, size=$size"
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
        mkdir -p "$RUN_DIR/server_results/$t/$mode"
    done
done

# ----- 执行测试（服务器端传递 --gpu-mode）-----
for t in "${test_types[@]}"; do
    sub_cmd="write_${t}_gpu"
    IFS='|' read -r -a modes <<< "$(modes_for_type "$t")"
    for mode in "${modes[@]}"; do
        gpu_arg="$(gpu_arg_for_mode "$mode")"
        for size in "${sizes[@]}"; do
            # 文件名里空格换成下划线，避免不好处理
            mode_file="${mode// /_}"
            logfile="$RUN_DIR/server_results/$t/$mode/server_${mode_file}_${size}.log"
            echo "[$(date)] Starting server: type=$t, mode=$mode, size=$size"
            cmd="$BASE_CMD $sub_cmd -d $DEV -s $size -n $N -I $I --eid_idx $EID $CTP -J 1"

            echo "$cmd" > "$logfile"
            printf "\n\n" >> "$logfile"

            # shellcheck disable=SC2086
            $cmd >> "$logfile" 2>&1

            echo "[$(date)] Server finished: type=$t, mode=$mode, size=$size"
        done
    done
done
echo "[$(date)] All server tests completed. Results in: $RUN_DIR"
