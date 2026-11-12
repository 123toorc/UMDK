#!/bin/bash
#
# 构建 hbm_peek.ko（内核模块）与 udma_order_test（用户态）
#
#   ./build.sh       构建
#   ./build.sh -c    清理
#
# 环境变量：
#   U     UMDK 源码里的 src/urma 目录（取 urma_api.h）
#   I     liburma.so 所在前缀（$I/lib/liburma.so）
#   KDIR  内核构建目录，默认 /lib/modules/$(uname -r)/build
#
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
cd "$SCRIPT_DIR"

U=${U:-$(cd "$SCRIPT_DIR/../../../src/urma" && pwd)}
I=${I:-/home/g00953922/umdk_metax_isolated}

if [ "${1:-}" = "-c" ]; then
	make clean >/dev/null 2>&1 || true
	rm -f udma_order_test
	exit 0
fi

for p in "$U/lib/urma/core/include/urma_api.h" "$I/lib/liburma.so"; do
	[ -e "$p" ] || { echo "[error] 缺少 $p（设置 U / I）" >&2; exit 1; }
done

echo "[1/2] hbm_peek.ko"
make ${KDIR:+KDIR=$KDIR}
[ -s hbm_peek.ko ] || { echo "[error] 未产出 hbm_peek.ko" >&2; exit 1; }

echo "[2/2] udma_order_test"
gcc -O2 -Wall -o udma_order_test udma_order_test.c \
	-I"$U/lib/urma/core/include" -I"$SCRIPT_DIR" \
	-L"$I/lib" -lurma -ldl -lpthread \
	-Wl,-rpath,"$I/lib"

echo
echo "[done]"
echo "  sudo insmod hbm_peek.ko"
echo "  sudo -E ./udma_order_test -d udmac1d1e2 -s 0x100000 -n 100000 -m flag"
