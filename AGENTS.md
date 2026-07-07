# AGENTS.md

## Cursor Cloud specific instructions

UMDK is the userspace **Unified Memory Development Kit** (URMA / URPC / ULOCK / USOCK / CAM). On the
Cursor Cloud VM (Ubuntu 24.04 x86_64) the **URMA userspace SDK builds and its tools run**; the
hardware/kernel-dependent pieces do not (see limitations below).

### Services / components
- **URMA** (`src/urma`) — core memory-semantics comm libraries (`liburma.so`, `liburma_common.so`,
  `liburma_ubagg.so`, `libtpsa.so`) plus tools (`urma_admin`, `urma_perftest`, `urma_ping`) and the
  `urma_sample` example. This is the primary buildable/runnable component here.
- **URPC / ULOCK(dlock) / USOCK(ums) / CAM** — additional feature areas. `usock`/`ums` builds a kernel
  module and `cam` targets Ascend NPU + the `catlass` submodule, so neither builds on this VM.

### Build (URMA userspace SDK)
Standard CMake build, documented in `README.md` (§3) and `umdk.spec` `%build`. Out-of-source example:
```
mkdir -p cmake_build && cd cmake_build
cmake ../src -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_ALL=disable -DBUILD_URMA=enable -DBUILD_UDMA=disable
make -j$(nproc)
sudo make install && sudo ldconfig     # libs -> /usr/lib64, tools -> /usr/bin
```
- `-DBUILD_UDMA=disable` is required on this VM: the UDMA hardware provider needs openEuler kernel
  UB/`ummu` headers that are not present. The rest of URMA is pure userspace.
- Libraries install under `/usr/lib64` (+ `/lib64/urma/liburma_ubagg.so`); a `/etc/ld.so.conf.d/umdk.conf`
  containing `/usr/lib64` + `ldconfig` makes the tools resolve their libs.

### GOTCHA: compiler must be GCC, not Clang
The repo hardcodes GCC and uses GCC-only flags (e.g. `-Wtrampolines`, `-Werror`). On this image the
`cc`/`c++` alternatives may point at **clang**, which then fails (`cannot find -lstdc++`, unknown
warnings). The environment sets both alternatives to GCC (`update-alternatives --set cc /usr/bin/gcc`,
`update-alternatives --set c++ /usr/bin/g++`); the update script re-applies this. If a build suddenly
fails on `-lstdc++` or unknown `-W` flags, verify `cc`/`c++` resolve to gcc/g++.

### Run / hello-world
No UB (UnifiedBus) hardware or `ubcore` kernel module exists on the VM, so there is no data-transfer
path. The meaningful smoke test is device enumeration, which exercises the real library code path:
```
urma_admin -h
urma_admin show      # opens /sys/class/ubcore; correctly reports no devices on this VM
urma_perftest --help
```
`urma_sample` / real perftest and the `test/intergration_test` suite need **two UB-connected hosts**
(see `test/intergration_test/README.ch.md`) and cannot run here.

### Lint
`.clang-format` (repo root) is authoritative. Check a file with:
`clang-format --dry-run --Werror <file>`.

### Tests (limitation)
The C/C++ unit tests (`test/urma`, `test/urpc`, `test/ulock`, `test/usock`; runners like
`test/urma/script/urma_UT.sh`) link `libgtest.a` **and `libmockcpp.a`**. `mockcpp` is neither vendored
nor packaged, and the upstream `sinojelly/mockcpp` does not compile against the modern gtest 1.14 /
gcc-13 toolchain on this image, so these unit tests are currently not runnable here without patching a
third-party library. `test/cam` pytest tests require Ascend NPU hardware.
