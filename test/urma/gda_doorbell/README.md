# gda_doorbell — GPU / CPU doorbell controls

MetaX GPU doorbell probe plus CPU controls for the UB BA CHI snoop theory.

| `use_gpu` | Behavior |
|-----------|----------|
| `0` | CPU rings doorbell through today's Device-nGnRnE mapping (succeeds) |
| `1` | GPU dry-run + DRAM poke (no doorbell write) |
| `2` | GPU flood / PTT capture (`GDA_DB_MODE=none\|write\|read`) |
| `3` | **CPU snoop control**: one store after Normal Inner Shareable mmap |

## Why a Normal Inner Shareable doorbell mmap

Today `udma_mmap()` does `pgprot_noncached()` before remapping
`UDMA_MMAP_JETTY_DSQE` / `UDMA_MMAP_JFC_PAGE`. On arm64 that is
**Device-nGnRnE**, and a CPU access becomes CHI **ReadNoSnp / WriteNoSnp**.
That path works.

GPU inbound traffic has been observed / inferred as snoopable CHI
(`ReadOnce` / likely `WriteUnique*`). The BA then raises
`DEVICE_RAS_STATUS_3` bit 2 `lsa_resv_unsupport_chi_req`.

This control remaps the doorbell page as **Normal Inner Shareable
(cacheable)** so a CPU store should also produce snoopable CHI. If the
theory holds, the CPU one-shot hangs the same way as the GPU write.

### pgprot chosen (and why not writecombine)

| Helper / AttrIndx | Memory type | CHI (typical) | Used? |
|-------------------|-------------|-----------------|-------|
| `pgprot_noncached` → `MT_DEVICE_nGnRnE` | Device-nGnRnE | ReadNoSnp / WriteNoSnp | **default (works)** |
| `pgprot_writecombine` → `MT_NORMAL_NC` | Normal Non-Cacheable | still non-snoopable | **no** — not a snoop control |
| `__pgprot(... \| PTE_ATTRINDX(MT_NORMAL) \| PTE_SHARED)` | **Normal Inner Shareable** | snoopable (WriteUnique* / ReadOnce family) | **debug param** |

Same AttrIndx pattern as hugepage / reserved-SQ in `udma_ctx.c`, plus
explicit `PTE_SHARED` for Inner Shareable.

## Driver half (urma_driver) — land separately

GitHub MCP in this agent is **read-only**; shell git cannot push
`123toorc/urma_driver`. The full kernel change is shipped here as:

[`udma-db-mmap-normal-is.patch`](./udma-db-mmap-normal-is.patch)

Against `sp4_driver` @ `722ac3b54c22490e5ae7957736836334684acd4c`.

```bash
cd /path/to/urma_driver
git checkout sp4_driver
git apply /path/to/UMDK/test/urma/gda_doorbell/udma-db-mmap-normal-is.patch
# rebuild udma.ko, then:
sudo rmmod udma
sudo insmod /path/to/udma.ko db_mmap_normal_is=1   # plus your usual params
# confirm:
cat /sys/module/udma/parameters/db_mmap_normal_is   # must be 1 BEFORE userspace mmap
```

Module param: `db_mmap_normal_is` (bool, default `0`, sysfs mode `0644`).
When set, dmesg prints a `DEBUG db_mmap_normal_is=1: JETTY_DSQE ...` warn
on each doorbell mmap.

**Important:** the param is read at `mmap` time. Load with `=1` (or
`echo 1 > ...` **before** creating the URMA context / jetty that maps the
doorbell). Changing it after the page is already Device-mapped does nothing
until the next mmap.

## Userspace one-shot

Build (adjust include/lib paths to your UMDK install):

```bash
cd test/urma/gda_doorbell
# CPU-only modes 0/3 do not need MACA. Link urma as you usually do for this tree.
gcc -O2 -o gda_doorbell_test gda_doorbell_test.c \
  -I../../../src/urma/hw/udma \
  -I../../../src/urma/lib/urma/core/include \
  -I../../../src/urma/common/include \
  -lurma -ldl
```

Or use `./run_cpu_snoop_db.sh` after the binary exists.

### Control that still succeeds (Device path)

```bash
# udma.ko WITHOUT db_mmap_normal_is (or =0)
sudo ./gda_doorbell_test udmac1d1e2 0 0
```

### Snoop control (expect hang)

```bash
# udma.ko already loaded with db_mmap_normal_is=1
sudo ./run_cpu_snoop_db.sh
# or:
sudo ./gda_doorbell_test udmac1d1e2 0 3
```

Expect: machine hangs on the single CPU store. After BMC reset, inspect FDM /
mami faultmgr for:

- `DEVICE_RAS_STATUS_3` bit 2
- name / detail consistent with **`lsa_resv_unsupport_chi_req`**
- same signature as the GPU-inbound doorbell fatals

If the store returns and a CQE appears, the mapping was not snoopable (param
not active at mmap) or the BA accepted the request — treat as a negative
result for the theory.
