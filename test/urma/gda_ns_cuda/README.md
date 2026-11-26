# gda_ns_cuda — NVIDIA No Snoop PTT matrix

CUDA counterpart of MetaX `gda_doorbell` `ns_probe`. On MetaX every TLP left
with `ns=0` even with DevCtl No Snoop+. NVIDIA `cudaHostRegisterIoMemory` is
expected to use SYS_NONCOH and set the TLP NS bit when Enable No Snoop is on.

Standalone CUDA (no URMA). Auto-detects NVIDIA BDF (`10de:`), `hisi_ptt`
requester filter, and the PTT `cpumask` CPU.

## Build

```bash
./build.sh
# or: CUDA_HOME=/path/to/cuda ARCH=sm_80 ./build.sh
```

## Run

```bash
sudo ./ptt_ns_matrix.sh
sudo HOLE=1 ./ptt_ns_matrix.sh
```

Matrix: DevCtl No Snoop off/on × `mapped` / `default` DRAM pages. `HOLE=1`
adds a read-only cell at `0x700000000000` (`/dev/mem` O_SYNC +
`cudaHostRegisterIoMemory`), only if `/proc/iomem` does not claim it.

## Reading `ns=1`

Summary columns `MWr ns=0` / `MWr ns=1` / `MRd ns=0` / `MRd ns=1` count TLPs
to the printed target PA. With No Snoop **on**, IoMemory (hole) traffic is
expected to show `ns=1`; Mapped/Default DRAM may stay `ns=0` depending on
coherency. Sink `warm MWr` / `tail MWr` must be non-zero or the capture is
incomplete (`INCOMPLETE_CAPTURE`). Per-cell decode: `raw.txt` / `tlp.txt`
lines end with `ns=0` or `ns=1`.
