# GeForce / RTX 4090D GDR hook（UMDK 隔离目录用）

`isolate_umdk_gpu.sh` 会在这里 `make`，把 `libgdr_geforce_hook.so` 拷进
`$HOME/umdk_gpu_isolated/lib/`，并由生成的 `run.sh` 只给测试进程设
`LD_PRELOAD`。不要在 shell 里 `export LD_PRELOAD`，打开文件 / `cat`
isolate 脚本不会加载这个 so。

```bash
./isolate_umdk_gpu.sh build $HOME/umdk_gpu_isolated
$HOME/umdk_gpu_isolated/run.sh \
  $HOME/umdk_gpu_isolated/bin/urma_perftest write_lat_gpu \
  --gpu-mode=peermem -d udmac0d1e2 ...
```

关掉 hook：`UMDK_GDR_HOOK=0 .../run.sh ...`

`urma_perftest` 用 `dlopen(libcuda)` + `dlsym(handle, "cuMemAlloc_v2")`。
这个 so 拦截 `dlsym` 和 NVIDIA RM `ioctl`，把 `cuMemAlloc` 换成 VMM 并
`REGISTER_VIDMEM`，这样后面的 `gdr_pin_buffer` 和 UDMA `get_pages` 才能过。
