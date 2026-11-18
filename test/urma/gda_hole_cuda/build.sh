#!/bin/bash
#
# 编译 CUDA 版的空洞/BAR 洪泛测试。只依赖 CUDA，不依赖 URMA。
#
#   ./build.sh                      # 默认 /usr/local/cuda，sm_80（A100）
#   CUDA_HOME=/opt/cuda ./build.sh
#   ARCH=sm_90 ./build.sh           # 换卡时改架构
set -e
cd "$(dirname "$0")"

CUDA_HOME=${CUDA_HOME:-/usr/local/cuda}
NVCC=${NVCC:-$CUDA_HOME/bin/nvcc}
ARCH=${ARCH:-sm_80}

echo "[check] 依赖"
if [ ! -x "$NVCC" ]; then
	echo "  MISSING $NVCC (set CUDA_HOME or NVCC)" >&2
	exit 1
fi
echo "  OK   $NVCC ($("$NVCC" --version | tail -1))"
for t in perf python3; do
	if command -v $t >/dev/null; then
		echo "  OK   $t"
	else
		echo "  WARN $t not found, ptt_capture.sh needs it"
	fi
done

echo "[1/1] 编译 gda_hole_cuda.cu ($ARCH)"
"$NVCC" -O2 -arch="$ARCH" -o gda_hole_cuda gda_hole_cuda.cu
echo "      -> $(stat -c %s gda_hole_cuda) B"
chmod +x ptt_capture.sh

cat <<'EOF'

[done] 构建成功

先确认驱动给卡设的 DMA 掩码（A100 预期 47）：
  cat /sys/bus/pci/devices/<BDF>/dma_mask_bits

运行（都要 root）：
  sudo TARGET_PA=0x700000000000 ./ptt_capture.sh        # 只彩排，不碰目标
  sudo HOLE=0x700000000000 ./ptt_capture.sh              # 2^47 以下的空洞
  sudo HOLE=0x400000000000 ./ptt_capture.sh
  sudo HOLE=0xc00000000000 ./ptt_capture.sh              # 2^47 以上，预期 CUDA 拒绝注册
  sudo PTT_FILTER=port HOLE=... ./ptt_capture.sh         # 同时抓完成包
EOF
