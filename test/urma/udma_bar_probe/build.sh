#!/bin/bash
#
# 构建 udma_pa_bridge.ko（内核模块）与 udma_bar_probe（用户态）
#
#   ./build.sh       构建
#   ./build.sh -c    清理
#
# 环境变量：
#   U             UMDK 源码里的 src/urma 目录（取 urma_api.h）
#   I             liburma.so 所在前缀（$I/lib/liburma.so）
#   KDIR          内核构建目录，默认 /lib/modules/$(uname -r)/build
#   UDMA_SYMVERS  udma.ko 构建目录下的 Module.symvers（可选，不给则 insmod 时按名字解析）
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

U=${U:-$(cd "$SCRIPT_DIR/../../../src/urma" && pwd)}
I=${I:-/home/g00953922/umdk_metax_isolated}

if [ "${1:-}" = "-c" ]; then
	make clean >/dev/null 2>&1 || true
	rm -f udma_bar_probe
	exit 0
fi

for p in "$U/lib/urma/core/include/urma_api.h" "$I/lib/liburma.so"; do
	[ -e "$p" ] || { echo "[error] 缺少 $p（设置 U / I）" >&2; exit 1; }
done

echo "[1/2] udma_pa_bridge.ko"
make ${KDIR:+KDIR=$KDIR} ${UDMA_SYMVERS:+UDMA_SYMVERS=$UDMA_SYMVERS}
[ -s udma_pa_bridge.ko ] || { echo "[error] 未产出 udma_pa_bridge.ko" >&2; exit 1; }

echo "[2/2] udma_bar_probe"
gcc -O2 -Wall -o udma_bar_probe udma_bar_probe.c \
	-I"$U/lib/urma/core/include" \
	-L"$I/lib" -lurma -lpthread \
	-Wl,-rpath,"$I/lib"

echo
echo "[done]"
echo "  sudo TARGET_PA=0x800020800000 ./run_bar_probe.sh            # 对照 + 彩排，不碰目标"
echo "  sudo TARGET_PA=0x800020800000 OP=read ./run_bar_probe.sh    # UDMA 真读目标"
