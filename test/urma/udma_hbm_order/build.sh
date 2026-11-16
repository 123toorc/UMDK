#!/bin/bash
#
# 构建 hbm_peek.ko（内核模块）、gpu_checker.o（GPU 算子）与 udma_order_test
#
#   ./build.sh       构建
#   ./build.sh -c    清理
#
# 环境变量：
#   U     UMDK 源码里的 src/urma 目录（取 urma_api.h）
#   I     liburma.so 所在前缀（$I/lib/liburma.so）
#   MACA  MACA 安装前缀
#   KDIR  内核构建目录，默认 /lib/modules/$(uname -r)/build
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

U=${U:-$(cd "$SCRIPT_DIR/../../../src/urma" && pwd)}
I=${I:-/home/g00953922/umdk_metax_isolated}
MACA=${MACA:-/opt/maca-3.9.0}
MXCC="$MACA/mxgpu_llvm/bin/mxcc"

if [ "${1:-}" = "-c" ]; then
	make clean >/dev/null 2>&1 || true
	rm -f udma_order_test gpu_checker.o
	exit 0
fi

for p in "$U/lib/urma/core/include/urma_api.h" "$I/lib/liburma.so" \
         "$MXCC" "$MACA/lib64/libmcruntime.so"; do
	[ -e "$p" ] || { echo "[error] 缺少 $p（设置 U / I / MACA）" >&2; exit 1; }
done

echo "[1/3] hbm_peek.ko"
make ${KDIR:+KDIR=$KDIR}
[ -s hbm_peek.ko ] || { echo "[error] 未产出 hbm_peek.ko" >&2; exit 1; }

# mxcc 不继承 gcc 的 C++ include 路径，必须显式给 GCC 12 的头文件；
# GCC 14 的 basic_string.h 与 MACA 的 __noinline__ 宏冲突，不能用。
echo "[2/3] gpu_checker.o"
"$MXCC" -x maca -c gpu_checker.mc -o gpu_checker.o \
	-I/usr/include/c++/12 \
	-I/usr/include/c++/12/aarch64-openEuler-linux
# mxcc 可能退出码为 0 却不产出 .o
[ -s gpu_checker.o ] || { echo "[error] mxcc 未产出 gpu_checker.o（静默失败）" >&2; exit 1; }

echo "[3/3] udma_order_test"
gcc -O2 -Wall -o udma_order_test udma_order_test.c gpu_checker.o \
	-I"$U/lib/urma/core/include" -I"$SCRIPT_DIR" \
	-L"$I/lib" -L"$MACA/lib64" -L"$MACA/lib" \
	-lurma -lmcruntime -lmccompiler -lstdc++ -ldl -lpthread \
	-Wl,-rpath,"$I/lib" -Wl,-rpath,"$MACA/lib64"

echo
echo "[done]"
echo "  insmod hbm_peek.ko            # cpu-read、cpu-db-hbm、neg-hbm、gpu-cq-hbm 需要"
echo "  ./udma_order_test -h          # 列出全部模式"
echo "  ./udma_order_test -m neg-hbm  # 先验证检测器有效（盲区最小的负对照）"
echo "  ./udma_order_test -m cpu-read"
echo "  ./udma_order_test -m cpu-db-hbm"
echo "  ./udma_order_test -m gpu-cq-dram"
echo "  ./udma_order_test -m gpu-cq-hbm   # 需要 STARS/CCU/UCP JFC，必要时 -J 指定 ID"
echo "  ./udma_order_test -m gpu-flag"
