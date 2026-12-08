# gda_ns_4090 — does the RTX 4090 set PCIe No Snoop? (hisi_ptt)

Stage 2 is the main result and needs only CUDA + hisi_ptt. Stages 1 and 3
are optional URMA doorbell experiments.

| Script | What | Needs |
|--------|------|-------|
| `00_preflight.sh` | read-only host check | root |
| `02_gpu_safe_ns_matrix.sh` | **No Snoop matrix** (RAM + IoMemory) | CUDA, perf, hisi_ptt |
| `01_cpu_db_baseline.sh` | CPU UDMA doorbell baseline | liburma |
| `03_gpu_doorbell_ptt.sh` | GPU rings UDMA doorbell — **can hang without PAB 0x01DC4403** | liburma, `GDA_GPU_DB=1` |

Nothing is tied to one host: GPU BDF, root port, PTT unit, perf CPU,
requester filter, URMA device, liburma prefix and CUDA arch are detected
and printed; override with `BDF= PTT= PTT_FILTER=req|port REQ= CPU= DEV=
I= LIBURMA= ARCH=` (see `gda_env.sh`).

## Build (as your user, not sudo)

```bash
cd test/urma/gda_ns_4090
./build.sh stage2                          # ns_probe, CUDA only
./build.sh                                 # + stage1/3 if liburma is found
I=$HOME/umdk_gpu_isolated ./build.sh       # explicit isolate prefix
```

## Run

```bash
sudo ./00_preflight.sh
sudo ./02_gpu_safe_ns_matrix.sh                 # RAM + hole read
sudo HOLE_WRITE=1 ./02_gpu_safe_ns_matrix.sh    # + IoMemory posted writes
```

Preflight prints DevCtl, the GPU root port, which `hisi_ptt*` covers it,
the IOMMU domain type and NVIDIA `RegistryDwords`, and refuses when no PTT
lists the GPU in `requester_filters/` or the IOMMU domain translates (DMA*).
Stage 2 also aborts if the first cell sees no PTT traffic.

## Stage 2 cells

DevCtl Enable No Snoop `NS_MODES="off on"` ×

| reg | target | op/count | why |
|-----|--------|----------|-----|
| `mapped`, `default` | own pinned DRAM page | write+read, 100000 | coherent RAM: ns=0 expected |
| `hole` (`HOLE=1`, default) | unclaimed low PA `0x700000000000` (`HOLE_PA=`), IoMemory | read, 200 | non-coherent read |
| `holew` (`HOLE_WRITE=1`) | same hole, IoMemory | posted write, 64 | non-coherent write |
| `iofile` (`IO_FILE=`) | page `IO_OFF` of a PCI BAR `resourceN`, dword `IO_REG` | `IO_OP`, 64 | write target you own |

The NVIDIA driver sets DevCtl bit 11 at CUDA init
(`kbifInitPcieDeviceControlStatus`). The probe therefore sets the requested
bit itself after CUDA init, right before the target kernel, and logs DevCtl
at target start/end (`DevCtl@target` column). The original value is restored
on exit. All targets must be below 2^47 (no UB space).

The low hole read was survived on node1 (TODEF error response from
DISP_PCIE); a posted write to it goes the same path. PTT records the TLP at
the root port before the RC decodes it, so the NS bit is visible either way.

### Reading `summary.tsv` / `report.txt`

`status` is one token: `NS1_SEEN` (some target TLP had NS=1), `NS0_ONLY`
(exact expected count, all NS=0), `NS0_TARGET_INCOMPLETE`, `NO_TARGET_TLP`,
`REG_REFUSED` (CUDA refused the registration, nothing sent), `NOFLOW`,
`PROBE_FAILED`, `DECODE_FAILED`; `+DEVCTL_CHANGED` if DevCtl moved during
the target kernel. `target` judges the target counts (`COMPLETE`, or
`W=PARTIAL/R=...`), separately from `warm`, `tail/flush` and `capture`
(`partial_perf` = perf.data damaged or AUX data lost; packets are still
decoded). `gpu_ns1_any` counts NS=1 on any address from the GPU. Each cell dir
has `run.log`, `tlp.txt`, `raw.err` and `pages.txt` (top GPU pages).

### Why pinned RAM and IoMemory show ns=0 on the stock driver

The GMMU PTE aperture decides NS: `SYS_COH` → snooped, `SYS_NONCOH` → No
Snoop (when DevCtl allows). On non-fully-coherent GPUs (Ada) RM picks it from
the `NVOS46_FLAGS_CACHE_SNOOP` flag that libcuda passes when mapping
(`dmaAllocMapping_GM107`). The `nv_module_netlab` key
`NVreg_RegistryDwords="RmSysmemNoSnoop=0x11"` forces `SYS_NONCOH` for
IoMemory mappings only and logs each mapping's aperture in dmesg.

### Decoder self-check

```bash
./ptt_selftest.py                           # synthetic NS=1 packets must decode
./ptt_selftest.py --count-ns1 <cell>/ptt.data
```

## Stage 1 / 3

Stage 1: two `urma_post` WRITE loopbacks through the default Device-nGnRnE
doorbell mmap. CPU doorbell stores go over UB, so PTT on the GPU root port
does not see them. Stage 3 refuses without `GDA_GPU_DB=1` and the stage 2
stamp (`FORCE=1` skips the stamp).

Stage 3 doorbell registration (`GDA_DB_REG`, default `auto`), tried in order,
none of which touches the doorbell:

| method | what | notes |
|--------|------|-------|
| `udma` | `cudaHostRegister(IoMemory)` on the liburma doorbell mmap | |
| `devmem` | mmap the doorbell PA via `/dev/mem`, `IoMemory` on it | PA from pagemap or `GDA_DB_PA`; `EPERM` = `IO_STRICT_DEVMEM`, boot `iomem=relaxed` |
| `mapped` | `cudaHostRegister(Mapped)` on the liburma mmap | `SYS_NONCOH` only with `RmSysmemNoSnoop` 0x2 |

`run.log` shows the doorbell VMA flags, PA and bit width; a PA wider than the
GPU `dma_mask_bits` needs an IOMMU (`dmesg`: `Failed to DMA map MMIO range`).
New kernel lines land in `<out>/dmesg.txt`. A `GDA_DB_MODE=none` rehearsal
that registers writes the method to `/var/tmp/gda-ns-4090-db-reg.ok`;
`write`/`read` refuse without it (`FORCE=1` overrides) and reuse that method.

## Mock (no GPU)

```bash
./mock_run.sh   # fake sysfs + mock lspci/setpci/perf/ns_probe in mock/
```
