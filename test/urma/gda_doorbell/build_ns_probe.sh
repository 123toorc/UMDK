#!/bin/bash
#
# 构建 ns_probe（不依赖 URMA）。
#   MACA  默认 /opt/maca-3.9.0
#
set -euo pipefail
cd "$(dirname "$0")"

MACA=${MACA:-/opt/maca-3.9.0}
MXCXX="$MACA/mxgpu_llvm/bin/mxcc"

for p in "$MXCXX" "$MACA/lib64/libmcruntime.so"; do
	[ -e "$p" ] || { echo "[error] missing $p (set MACA)" >&2; exit 1; }
done

rm -f ns_probe.o ns_probe
# mxcc 不继承 gcc 的 C++ include 路径，GCC 14 的头文件和 MACA 的 __noinline__ 冲突，只能用 12
"$MXCXX" -x maca -c ns_probe.mc -o ns_probe.o \
	-I/usr/include/c++/12 \
	-I/usr/include/c++/12/aarch64-openEuler-linux
# mxcc 可能退出码为 0 却不产出 .o
[ -s ns_probe.o ] || { echo "[error] mxcc produced no ns_probe.o" >&2; exit 1; }

gcc -O2 -o ns_probe ns_probe.o \
	-L"$MACA/lib64" -L"$MACA/lib" \
	-lmcruntime -lmccompiler -lstdc++ -ldl -lpthread -lm \
	-Wl,-rpath,"$MACA/lib64"
[ -x ns_probe ] || { echo "[error] link failed" >&2; exit 1; }
echo "[done] ./ns_probe"
