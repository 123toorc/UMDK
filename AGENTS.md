# AGENTS.md

## Cursor Cloud specific instructions

This section captures durable, non-obvious facts for developing UMDK in the Cursor Cloud VM
(generic Ubuntu 24.04 x86_64, kernel `6.12.94+`). The update script already installs all apt
build/test dependencies listed below, so focus on the caveats here rather than re-installing.

### Scope of what runs in this environment
- Only the **UMDK userspace stack** (URMA + URPC libraries, tools, examples) builds and runs here.
- **Kernel modules do not build here** and are out of scope: the `urma_driver` repo, the UMS kmod
  under `src/usock`, and the UDMA userspace provider. There are no kernel headers for `6.12.94+`,
  `urma_driver/Kconfig` gates `UB` support on `ARM64`/openEuler UB kernels, and the target UB NIC
  hardware is absent. The `URMA_IOMMU` repo is a placeholder (no source).
- Real URMA traffic (`urma_perftest`, `urma_admin` device ops, `urma_sample`) needs loaded
  `ubcore`/`uburma` modules and UB hardware, so those tools build and print usage but cannot move
  data here.

### Build with gcc, not the default clang (critical)
- This VM's default `cc`/`c++` point to **clang 18**, but UMDK targets **gcc**. Building with the
  default clang fails because the CMake flags pass linker options (`-Wl,-z,noexecstack,...`) at
  compile time and clang rejects them under `-Werror`. Always configure with `CC=gcc CXX=g++`.

### Userspace build (URMA + URPC)
- Do **not** run a bare `cmake ..` — that enables `usock`/UMS which invokes kbuild and needs kernel
  headers. Use the selective flags (see `doc/en/urma/URMA QuickStart Guide.md` and `umdk.spec`):
  ```
  cd src && mkdir -p build && cd build
  CC=gcc CXX=g++ cmake .. -DBUILD_ALL=disable -DBUILD_URMA=enable -DBUILD_URPC=enable -DBUILD_UDMA=disable
  make -j$(nproc)
  sudo make install && sudo ldconfig   # installs libs to /usr/lib64, headers to /usr/include/ub/umdk
  ```
- `-DBUILD_UDMA=disable` is required here (the UDMA provider links `libummu`, which is not available).

### Running the URPC unit tests (offline dev tests)
- The gtest suites include `/usr/include/ub/umdk/urma` and link the installed `liburma`/`urpc`, so
  run `sudo make install` (above) first.
- They also link **mockcpp**, which is **not in apt**. Build it once from source and install to
  `/usr/local` (needed for `test/urpc` and `test/urma`):
  ```
  git clone --depth 1 https://github.com/sinojelly/mockcpp.git
  cd mockcpp && mkdir b && cd b && cmake .. -DCMAKE_INSTALL_PREFIX=/usr/local && make -j$(nproc) && sudo make install && sudo ldconfig
  ```
- Build + run: `cd test/urpc && mkdir build && cd build && CC=gcc CXX=g++ cmake .. && make -j$(nproc)`,
  then run `protocol/test_protocol`, `util/test_util`, `umq/test_umq` (147 tests pass) with
  `LD_LIBRARY_PATH=/usr/lib64:/usr/local/lib`. The wrapper `test/urpc/umdk_urpc_ut.sh` runs the full
  ASAN+coverage flow.
- Known limitations (mockcpp/toolchain, not repo bugs): `test_core` and `test_lib` use mockcpp global
  function-mocking, which SEGVs on this hardened toolchain (CET `endbr64` + PIE); additionally
  `test_lib` only links against the ASAN/debug build of the lib (symbols like `queue_ctx_get` are
  inlined away in release). `test/urma`'s gtest references source files that are not present in the
  repo (`bond/bondp_bitmap_gtest.cpp`, `bond/bondp_topo_info_gtest.cpp`) so it does not build as-is.

### Lint
- Lint is `clang-format` against the root `.clang-format` (e.g. `clang-format --dry-run --Werror <file>`).
