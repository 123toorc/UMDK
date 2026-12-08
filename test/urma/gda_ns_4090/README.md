# gda_ns_4090 — RTX 4090 No Snoop / doorbell stages

Three separate, sudo-run stages. Safe first. Reuses PTT decode / warm-up gate /
sink flush / DevCtl save-restore patterns from `gda_ns_cuda` and `gda_doorbell`.

| Stage | Script | Risk |
|-------|--------|------|
| 1 | `01_cpu_db_baseline.sh` | Safe — CPU Device-nGnRnE doorbell |
| 2 | `02_gpu_safe_ns_matrix.sh` | Safe — pinned DRAM (± optional hole IoMemory) |
| 3 | `03_gpu_doorbell_ptt.sh` | **Dangerous** — needs `GDA_GPU_DB=1` |

## Build (on the 4090 host)

Point `I` at the isolate prefix (`lib/liburma.so`). **Compile without
`sudo` / `run.sh`** — those flip `$HOME` to `/root` and make the script pick
system `/usr/lib64/liburma`, which is wrong for isolate workflows.

```bash
cd test/urma/gda_ns_4090
# after ./isolate_umdk_gpu.sh → /home/tong/umdk_gpu_isolated:
I=/home/tong/umdk_gpu_isolated CUDA_HOME=/usr/local/cuda ARCH=sm_89 ./build.sh
# or:
LIBURMA=/home/tong/umdk_gpu_isolated/lib/liburma.so ./build.sh
# CUDA-only (no URMA):
./build.sh stage2
```

Then run stage1 with the isolate runner if you want that `liburma`:

```bash
sudo /home/tong/umdk_gpu_isolated/run.sh ./01_cpu_db_baseline.sh
```

## Run (exact order)

```bash
sudo ./01_cpu_db_baseline.sh
sudo ./02_gpu_safe_ns_matrix.sh
sudo HOLE=1 ./02_gpu_safe_ns_matrix.sh
sudo GDA_GPU_DB=1 GDA_DB_MODE=none ./03_gpu_doorbell_ptt.sh
# only after stage 2 + host PAB 0x01DC4403 if you accept hang risk:
sudo GDA_GPU_DB=1 GDA_DB_MODE=write ./03_gpu_doorbell_ptt.sh
```

### Stage 1 notes

Two `urma_post` WRITE loopbacks (CQE + payload). liburma rings the doorbell
through the default Device-nGnRnE mmap. Raw WQE-copy replay is not used (it
returns `ACK_TIMEOUT_ERR` / status=9 on this stack).

CPU doorbell stores go over **UB**, not the GPU PCIe root port. `hisi_ptt` on
the NVIDIA RP will **not** see them — the script prints that.

### Stage 2 notes

Matrix: DevCtl No Snoop off/on × Mapped/Default. Summary columns `MWr/MRd ns=0|1`
plus sink warm/tail MWr (capture completeness). `HOLE=1` tries IoMemory on
`0x700000000000`; if GeForce refuses, status is `REG_REFUSED`.

### Stage 3 notes

Refuses unless `GDA_GPU_DB=1`. Also expects stage-2 stamp unless `FORCE=1`.
Without RC PAB windows set to `0x01DC4403`, a GPU doorbell write can hang the
box (`lsa_resv_unsupport_chi_req`). PAB changes host inbound CHI attributes;
endpoint TLP NS may still be 0.

## Mock (no GPU)

```bash
./mock_run.sh
```
