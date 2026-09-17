# URMA — 沐曦 (MetaX) GPU 段与内核 PR #21 对齐

内核侧（`123toorc/urma_driver` PR #21）把 GPU pin 收成厂商无关的 `ops->pin/unpin`。选卡是 **`udma.ko` 模块参数**，不是用户态 ucmd：

```bash
insmod metax.ko
insmod udma.ko gpu_vendor=metax
insmod udma_metax_p2p_bridge.ko
```

用户态 ABI **不变**：`urma_seg_cfg_t.is_gpu_seg` → `struct udma_register_seg_ucmd { is_gpu_seg, reserved }`，走 `udrv_data`。`reserved` 必须保持 0，不要塞 vendor id。

## perftest

```bash
urma_perftest write_bw_gpu --gpu-mode=metax -d <ub_dev>
urma_perftest write_bw_gpu --use_metax=0    -d <ub_dev>
```

- `mcSetDevice` + `mcMalloc`（`dlopen libmcruntime.so`，编译不链 MACA）
- 长度和 GPU VA 都按 64KB 对齐（内核 PAGE_SIZE + MACA `gdr_pin` GPU page；NVIDIA peermem 同样 64KB）
- `is_gpu_seg=1`，内核 `metax_p2p_acquire_mem` pin
- 没有 MACA 时 fallback `memalign`（与 peermem 无 CUDA 时相同）

库搜索：`PERFTEST_METAX_LIB`、`$MACA_PATH/{lib,lib64}`、`/opt/maca`、`/usr/local/maca`、默认 linker path。

## write_lat 走 MACA GDR BAR（不要 mcMemcpy 门铃）

数据面仍是 `mcMalloc` + 内核 `metax_p2p`。门铃要 CPU 映射 GPU last-byte：用 **沐曦 `libgdrapi` + `mcMemRemap`**，不是 NVIDIA gdrcopy。

### 环境（node3 isolate）

不要重跑 `isolate_umdk_gpu.sh`（它会拷 NVIDIA `libgdrapi` / 打开 `UMDK_GDR_HOOK`）。手改现有 isolate：不要 `UMDK_GDR_HOOK`、不要 NVIDIA `libcuda`/`libgdrapi`、**不要** `PERFTEST_DISABLE_GDRCOPY=1`。沐曦 `libgdrapi` **要留在** `metax_lib`（或 `$MACA_PATH/lib`）。

编译后只拷新的 `urma_perftest` 进 `$ISO/bin/`，不要整包 isolate 覆盖 `run.sh`。

```bash
ISO=/home/tong/umdk_gpu_isolated
MACA=/opt/maca-3.7.0

# 1) 符号必须在 runtime 里，否则 BAR 仍会失败（代码会退回 mcMemcpy，不再 abort）
nm -D "$MACA/lib/libmcruntime.so" | grep mcMemRemap
# 需要看到 T 或 W 的 mcMemRemap。若只有 libgdrapi 的 UND、runtime 没有，升级 MACA。

# 2) 内核侧 GDR 设备（名称以 SDK 为准）
lsmod | grep -iE 'gdr|metax'
ls /dev/gdr* /dev/nvidia-uvm /dev/mx* 2>/dev/null || true

# 3) isolate 库：URMA 在 lib/，MACA 在 metax_lib（含 libgdrapi）
rm -f "$ISO/lib"/libgdrapi.so* "$ISO/lib/libgdr_geforce_hook.so"
rsync -a --delete "$MACA/lib/" "$ISO/lib/metax_lib/"

# 4) run.sh
cat > "$ISO/run.sh" << 'EOF'
#!/usr/bin/env bash
set -euo pipefail
ISO="$(cd "$(dirname "$0")" && pwd)"
export MACA_PATH="${MACA_PATH:-/opt/maca-3.7.0}"
export PATH="$MACA_PATH/bin:${PATH:-}"
export LD_LIBRARY_PATH="$ISO/lib:$ISO/lib/urma:$ISO/lib/metax_lib"
unset LD_PRELOAD
export UMDK_GDR_HOOK=0
unset PERFTEST_DISABLE_GDRCOPY
export PERFTEST_GDRCOPY_LIB="${PERFTEST_GDRCOPY_LIB:-$MACA_PATH/lib/libgdrapi.so.2}"
exec "$@"
EOF
chmod +x "$ISO/run.sh"
```

### 代码行为

1. `dlopen(libmcruntime, RTLD_GLOBAL)`  
2. `dlopen(MACA libgdrapi, RTLD_NOW)`——缺 `mcMemRemap` 时返回失败，**不 abort**  
3. `mcMalloc` 多分配 64KB，注册 VA 按 GPU page 对齐后再 `gdr_pin` / `gdr_map`  
4. 成功：`write_lat` last-byte 走 `gdr_copy_to/from_mapping` + `mfence`（`path=gdr-copy`）  
5. 无 copy API / selftest 失败：1B `mcMemcpy`（`path=memcpy`）。**禁止**对 WC BAR 做 `*ptr` 忙等——store 到不了 HBM，两端会永远不出结果  
6. 默认 60s 等不到门铃会 TIMEOUT 并打印 `got` / `memcpy_peek`（`PERFTEST_WRITE_LAT_FLAG_TIMEOUT_S=0` 关闭）

确认：

```bash
$ISO/run.sh $ISO/bin/urma_perftest write_lat_gpu --gpu-mode=metax \
  -d udmac0d1e2 -s 4096 -n 2000 -I 0 --eid_idx 0 --ctp
# stderr 分配阶段: [gdrcopy] ... copy_to=yes / BAR map OK / BAR selftest OK
# stdout 结果表头与数据行之间不应再插入 [write_lat] handshake / path= 日志
# MACA 的 gdr_get_info 可能 mapped_size=0，代码会 WARN 后仍用 gdr_map
# 卡在 handshake：对端必须是同一份 UMDK 的 write_lat / write_lat_gpu（先起 server，不要 -S）
```

若仍是 `bar=d2h-fallback`（门铃还在走 mcMemcpy）：

1. `nm -D $MACA/lib/libmcruntime.so | grep mcMemRemap` 必须是 `T`/`W`，不能只有 `libgdrapi` 的 `UND`
2. SDK 的 GDR kmod 要加载，`gdr_open` 不能 FAIL
3. `LD_LIBRARY_PATH` 里不要有 NVIDIA `libgdrapi`；`UMDK_GDR_HOOK=0`
4. 确认新二进制：`strings $ISO/bin/urma_perftest | grep "BAR selftest OK"`

测延迟时 `-DPERFTEST_ENABLE_GPU_DEBUG=OFF`。ON 时 gdr-verify 会在开跑前 plant/zero/dump GPU 缓冲；**BAR 已映射时走 `gdr_copy_*`，禁止 `mcMemcpy`**（MACA 对 GDR VA 做 `mcMemcpy` 会卡在 `mxkwCreateQueueBlock`，表格永远出不来）。

## gdr-verify（读 GPU 内容）

`write_lat_gpu` 的 content verifier 由 **编译开关** 打开，不是 CLI：

```bash
# 在 src/ 的 build 目录；已有 CMakeCache 时必须显式 -D，否则会沿用旧的 OFF
cmake -DPERFTEST_ENABLE_GPU_DEBUG=ON ..
make urma_perftest -j
```

确认二进制里有 verifier：

```bash
strings bin/urma_perftest | grep -E "gdr-verify|test GDR write|GPU_RECV_UNWRITTEN"
```

跑 `write_lat_gpu --gpu-mode=metax` 时 stderr 应出现：

- `[gdr-verify] PERFTEST_ENABLE_GPU_DEBUG=1`
- `GPU buf ... ZEROED ... path=gdr-copy`（BAR 映射时；不要再出现 `mxkwCreateQueueBlock` 超时）
- `GPU planted "test GDR write"` / `GPU recv prefilled with "GPU_RECV_UNWRITTEN"`
- 结束后 dump：`PASS: saw magic`（WRITE 落到 GPU）或 `FAIL: still INIT mark`（没落到 GPU）

这条路径会读 recv，**不要拿这时的 `t_avg` 当性能数**。测 latency 用 `-DPERFTEST_ENABLE_GPU_DEBUG=OFF`。

若 ON 仍卡在 gdr-verify banner 之后、刷 `mxkwCreateQueueBlock`：二进制还是旧的（仍对 BAR VA 调 `mcMemcpy`）。确认 `strings` 有 `gdr_copy if BAR mapped`，并把新 `urma_perftest` 拷进 `$ISO/bin/`。

## 不要和 PR #38 混用

另一份用户态草稿把 `reserved` 改成 `gpu_vendor` 并让内核按 ucmd 分发。那和 PR #21 不一致：本树按内核模块参数选卡。
