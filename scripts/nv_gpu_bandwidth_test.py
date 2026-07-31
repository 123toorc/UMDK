#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Measure NVIDIA GPU memcpy bandwidth (H2D / D2H / D2D) across message sizes.

Uses CUDA Driver API via ctypes (libcuda.so.1 only — no nvcc / CUDA toolkit needed).

Example (Tesla V100 PCIe):
  ./scripts/nv_gpu_bandwidth_test.py
  ./scripts/nv_gpu_bandwidth_test.py --device 0 --iters 200 --warmup 20
  ./scripts/nv_gpu_bandwidth_test.py --sizes 1024,2048,4096 --csv out.csv
"""

from __future__ import annotations

import argparse
import ctypes
import csv
import os
import sys
import time
from typing import Callable, List, Optional, Sequence, Tuple


# ---- CUDA Driver API bindings ------------------------------------------------

CUDA_SUCCESS = 0
CU_MEMHOSTALLOC_PORTABLE = 0x01
CU_MEMHOSTALLOC_DEVICEMAP = 0x02
CU_MEMHOSTALLOC_WRITECOMBINED = 0x04

# cuEventCreate flags
CU_EVENT_DEFAULT = 0x0
CU_EVENT_BLOCKING_SYNC = 0x1
CU_EVENT_DISABLE_TIMING = 0x2


class CudaError(RuntimeError):
    pass


def _load_libcuda() -> ctypes.CDLL:
    candidates = [
        os.environ.get("LIBCUDA_PATH", ""),
        "libcuda.so.1",
        "libcuda.so",
        "/usr/lib/x86_64-linux-gnu/libcuda.so.1",
        "/usr/lib64/libcuda.so.1",
        "/usr/local/cuda/lib64/stubs/libcuda.so",
    ]
    last_err: Optional[OSError] = None
    for path in candidates:
        if not path:
            continue
        try:
            return ctypes.CDLL(path)
        except OSError as e:
            last_err = e
    raise CudaError(
        "cannot load libcuda.so.1 (NVIDIA driver). "
        f"last error: {last_err}. Set LIBCUDA_PATH if needed."
    )


class Cuda:
    def __init__(self) -> None:
        self.lib = _load_libcuda()
        self._bind()

    def _bind(self) -> None:
        L = self.lib

        def bind(name: str, argtypes, restype=ctypes.c_int):
            # Prefer _v2 symbols when present (memcpy / memalloc).
            fn = None
            for candidate in (name + "_v2", name):
                try:
                    fn = getattr(L, candidate)
                    break
                except AttributeError:
                    continue
            if fn is None:
                raise CudaError(f"missing CUDA symbol: {name}")
            fn.argtypes = argtypes
            fn.restype = restype
            return fn

        self.cuInit = bind("cuInit", [ctypes.c_uint])
        self.cuDeviceGet = bind("cuDeviceGet", [ctypes.POINTER(ctypes.c_int), ctypes.c_int])
        self.cuDeviceGetCount = bind("cuDeviceGetCount", [ctypes.POINTER(ctypes.c_int)])
        self.cuDeviceGetName = bind(
            "cuDeviceGetName", [ctypes.c_char_p, ctypes.c_int, ctypes.c_int]
        )
        self.cuCtxCreate = bind(
            "cuCtxCreate", [ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint, ctypes.c_int]
        )
        self.cuCtxDestroy = bind("cuCtxDestroy", [ctypes.c_void_p])
        self.cuMemAlloc = bind(
            "cuMemAlloc", [ctypes.POINTER(ctypes.c_ulonglong), ctypes.c_size_t]
        )
        self.cuMemFree = bind("cuMemFree", [ctypes.c_ulonglong])
        self.cuMemAllocHost = bind(
            "cuMemAllocHost", [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t]
        )
        self.cuMemFreeHost = bind("cuMemFreeHost", [ctypes.c_void_p])
        self.cuMemHostAlloc = bind(
            "cuMemHostAlloc",
            [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t, ctypes.c_uint],
        )
        self.cuMemcpyHtoD = bind(
            "cuMemcpyHtoD", [ctypes.c_ulonglong, ctypes.c_void_p, ctypes.c_size_t]
        )
        self.cuMemcpyDtoH = bind(
            "cuMemcpyDtoH", [ctypes.c_void_p, ctypes.c_ulonglong, ctypes.c_size_t]
        )
        self.cuMemcpyDtoD = bind(
            "cuMemcpyDtoD", [ctypes.c_ulonglong, ctypes.c_ulonglong, ctypes.c_size_t]
        )
        self.cuMemcpyHtoDAsync = bind(
            "cuMemcpyHtoDAsync",
            [ctypes.c_ulonglong, ctypes.c_void_p, ctypes.c_size_t, ctypes.c_void_p],
        )
        self.cuMemcpyDtoHAsync = bind(
            "cuMemcpyDtoHAsync",
            [ctypes.c_void_p, ctypes.c_ulonglong, ctypes.c_size_t, ctypes.c_void_p],
        )
        self.cuMemcpyDtoDAsync = bind(
            "cuMemcpyDtoDAsync",
            [ctypes.c_ulonglong, ctypes.c_ulonglong, ctypes.c_size_t, ctypes.c_void_p],
        )
        self.cuStreamCreate = bind(
            "cuStreamCreate", [ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint]
        )
        self.cuStreamDestroy = bind("cuStreamDestroy", [ctypes.c_void_p])
        self.cuStreamSynchronize = bind("cuStreamSynchronize", [ctypes.c_void_p])
        self.cuEventCreate = bind(
            "cuEventCreate", [ctypes.POINTER(ctypes.c_void_p), ctypes.c_uint]
        )
        self.cuEventDestroy = bind("cuEventDestroy", [ctypes.c_void_p])
        self.cuEventRecord = bind(
            "cuEventRecord", [ctypes.c_void_p, ctypes.c_void_p]
        )
        self.cuEventSynchronize = bind("cuEventSynchronize", [ctypes.c_void_p])
        self.cuEventElapsedTime = bind(
            "cuEventElapsedTime",
            [ctypes.POINTER(ctypes.c_float), ctypes.c_void_p, ctypes.c_void_p],
        )
        self.cuGetErrorString = None
        try:
            fn = getattr(L, "cuGetErrorString")
            fn.argtypes = [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p)]
            fn.restype = ctypes.c_int
            self.cuGetErrorString = fn
        except AttributeError:
            pass

    def check(self, rc: int, what: str) -> None:
        if rc == CUDA_SUCCESS:
            return
        msg = ""
        if self.cuGetErrorString is not None:
            p = ctypes.c_char_p()
            if self.cuGetErrorString(rc, ctypes.byref(p)) == CUDA_SUCCESS and p.value:
                msg = p.value.decode(errors="replace")
        raise CudaError(f"{what} failed: cudaError={rc}" + (f" ({msg})" if msg else ""))


# ---- helpers -----------------------------------------------------------------

DEFAULT_SIZES = (
    1024,
    2048,
    4096,
    8192,
    16384,
    32768,
    65536,
    131072,
    262144,
    524288,
    1048576,
)


def human_bytes(n: int) -> str:
    if n < 1024:
        return f"{n}B"
    if n < 1024 * 1024:
        return f"{n / 1024:.0f}KiB" if n % 1024 == 0 else f"{n / 1024:.2f}KiB"
    if n < 1024 * 1024 * 1024:
        return f"{n / (1024 * 1024):.0f}MiB" if n % (1024 * 1024) == 0 else f"{n / (1024 * 1024):.2f}MiB"
    return f"{n / (1024 ** 3):.2f}GiB"


def parse_sizes(s: str) -> List[int]:
    out: List[int] = []
    for part in s.replace(" ", "").split(","):
        if not part:
            continue
        part_l = part.lower()
        mul = 1
        for suffix, factor in (
            ("kib", 1024),
            ("mib", 1024 * 1024),
            ("gib", 1024 * 1024 * 1024),
            ("kb", 1024),
            ("mb", 1024 * 1024),
            ("gb", 1024 * 1024 * 1024),
            ("k", 1024),
            ("m", 1024 * 1024),
            ("g", 1024 * 1024 * 1024),
        ):
            if part_l.endswith(suffix):
                mul = factor
                part_l = part_l[: -len(suffix)]
                break
        try:
            n = int(float(part_l) * mul) if "." in part_l else int(part_l) * mul
        except ValueError as e:
            raise argparse.ArgumentTypeError(f"invalid size: {part}") from e
        if n <= 0:
            raise argparse.ArgumentTypeError(f"invalid size: {part}")
        out.append(n)
    if not out:
        raise argparse.ArgumentTypeError("empty --sizes")
    return out


def measure_bandwidth_gbps(
    cuda: Cuda,
    stream: ctypes.c_void_p,
    start_ev: ctypes.c_void_p,
    stop_ev: ctypes.c_void_p,
    nbytes: int,
    iters: int,
    warmup: int,
    launch: Callable[[], None],
) -> Tuple[float, float]:
    """Return (GB/s binary GiB-based? no — decimal GB/s = 1e9), avg latency us."""
    for _ in range(warmup):
        launch()
    cuda.check(cuda.cuStreamSynchronize(stream), "cuStreamSynchronize(warmup)")

    cuda.check(cuda.cuEventRecord(start_ev, stream), "cuEventRecord(start)")
    for _ in range(iters):
        launch()
    cuda.check(cuda.cuEventRecord(stop_ev, stream), "cuEventRecord(stop)")
    cuda.check(cuda.cuEventSynchronize(stop_ev), "cuEventSynchronize(stop)")

    ms = ctypes.c_float()
    cuda.check(
        cuda.cuEventElapsedTime(ctypes.byref(ms), start_ev, stop_ev),
        "cuEventElapsedTime",
    )
    total_s = ms.value / 1e3
    if total_s <= 0:
        return 0.0, 0.0
    total_bytes = nbytes * iters
    gbps = (total_bytes / total_s) / 1e9  # GB/s (decimal)
    lat_us = (total_s / iters) * 1e6
    return gbps, lat_us


def run_bench(
    device: int,
    sizes: Sequence[int],
    iters: int,
    warmup: int,
    pinned: bool,
    pageable: bool,
) -> List[dict]:
    cuda = Cuda()
    cuda.check(cuda.cuInit(0), "cuInit")

    count = ctypes.c_int()
    cuda.check(cuda.cuDeviceGetCount(ctypes.byref(count)), "cuDeviceGetCount")
    if count.value <= 0:
        raise CudaError("no CUDA devices found")
    if device < 0 or device >= count.value:
        raise CudaError(f"invalid --device {device}, available 0..{count.value - 1}")

    dev = ctypes.c_int()
    cuda.check(cuda.cuDeviceGet(ctypes.byref(dev), device), "cuDeviceGet")
    name_buf = ctypes.create_string_buffer(256)
    cuda.check(cuda.cuDeviceGetName(name_buf, 256, dev), "cuDeviceGetName")
    print(f"Device {device}: {name_buf.value.decode(errors='replace')}")
    print(f"iters={iters}  warmup={warmup}  pinned={pinned}  pageable={pageable}")
    print()

    ctx = ctypes.c_void_p()
    cuda.check(cuda.cuCtxCreate(ctypes.byref(ctx), 0, dev), "cuCtxCreate")

    stream = ctypes.c_void_p()
    cuda.check(cuda.cuStreamCreate(ctypes.byref(stream), 0), "cuStreamCreate")
    start_ev = ctypes.c_void_p()
    stop_ev = ctypes.c_void_p()
    cuda.check(cuda.cuEventCreate(ctypes.byref(start_ev), CU_EVENT_DEFAULT), "cuEventCreate")
    cuda.check(cuda.cuEventCreate(ctypes.byref(stop_ev), CU_EVENT_DEFAULT), "cuEventCreate")

    max_size = max(sizes)
    d_a = ctypes.c_ulonglong()
    d_b = ctypes.c_ulonglong()
    cuda.check(cuda.cuMemAlloc(ctypes.byref(d_a), max_size), "cuMemAlloc(d_a)")
    cuda.check(cuda.cuMemAlloc(ctypes.byref(d_b), max_size), "cuMemAlloc(d_b)")

    host_pinned = ctypes.c_void_p()
    host_pageable: Optional[ctypes.Array] = None
    if pinned:
        # Portable pinned host memory — fair PCIe bandwidth measurement.
        cuda.check(
            cuda.cuMemHostAlloc(
                ctypes.byref(host_pinned),
                max_size,
                CU_MEMHOSTALLOC_PORTABLE,
            ),
            "cuMemHostAlloc",
        )
    if pageable:
        host_pageable = (ctypes.c_ubyte * max_size)()

    rows: List[dict] = []

    # Header
    cols = [
        f"{'size':>10}",
        f"{'size_h':>8}",
    ]
    kinds: List[str] = []
    if pinned:
        kinds.extend(["H2D_pin", "D2H_pin"])
    if pageable:
        kinds.extend(["H2D_page", "D2H_page"])
    kinds.append("D2D")
    for k in kinds:
        cols.append(f"{k+'(GB/s)':>14}")
        cols.append(f"{k+'(us)':>12}")
    print(" ".join(cols))
    print("-" * len(" ".join(cols)))

    try:
        for nbytes in sizes:
            row: dict = {"size": nbytes, "size_h": human_bytes(nbytes)}

            def time_one(launch: Callable[[], None]) -> Tuple[float, float]:
                return measure_bandwidth_gbps(
                    cuda, stream, start_ev, stop_ev, nbytes, iters, warmup, launch
                )

            if pinned:
                hp = host_pinned

                def h2d_pin(hp=hp, n=nbytes):
                    cuda.check(
                        cuda.cuMemcpyHtoDAsync(d_a, hp, n, stream),
                        "cuMemcpyHtoDAsync",
                    )

                def d2h_pin(hp=hp, n=nbytes):
                    cuda.check(
                        cuda.cuMemcpyDtoHAsync(hp, d_a, n, stream),
                        "cuMemcpyDtoHAsync",
                    )

                gb, us = time_one(h2d_pin)
                row["H2D_pin_GBps"] = gb
                row["H2D_pin_us"] = us
                gb, us = time_one(d2h_pin)
                row["D2H_pin_GBps"] = gb
                row["D2H_pin_us"] = us

            if pageable and host_pageable is not None:
                # ctypes array: pass pointer via ctypes.addressof
                hp_addr = ctypes.cast(
                    ctypes.addressof(host_pageable), ctypes.c_void_p
                )

                def h2d_page(hp=hp_addr, n=nbytes):
                    cuda.check(
                        cuda.cuMemcpyHtoDAsync(d_a, hp, n, stream),
                        "cuMemcpyHtoDAsync(pageable)",
                    )

                def d2h_page(hp=hp_addr, n=nbytes):
                    cuda.check(
                        cuda.cuMemcpyDtoHAsync(hp, d_a, n, stream),
                        "cuMemcpyDtoHAsync(pageable)",
                    )

                gb, us = time_one(h2d_page)
                row["H2D_page_GBps"] = gb
                row["H2D_page_us"] = us
                gb, us = time_one(d2h_page)
                row["D2H_page_GBps"] = gb
                row["D2H_page_us"] = us

            def d2d(n=nbytes):
                cuda.check(
                    cuda.cuMemcpyDtoDAsync(d_b, d_a, n, stream),
                    "cuMemcpyDtoDAsync",
                )

            gb, us = time_one(d2d)
            row["D2D_GBps"] = gb
            row["D2D_us"] = us

            parts = [f"{nbytes:10d}", f"{human_bytes(nbytes):>8}"]
            for k in kinds:
                key_bw = "D2D_GBps" if k == "D2D" else f"{k}_GBps"
                key_us = "D2D_us" if k == "D2D" else f"{k}_us"
                parts.append(f"{row[key_bw]:14.3f}")
                parts.append(f"{row[key_us]:12.3f}")
            print(" ".join(parts))
            rows.append(row)
    finally:
        if pinned and host_pinned:
            cuda.cuMemFreeHost(host_pinned)
        cuda.cuMemFree(d_a)
        cuda.cuMemFree(d_b)
        cuda.cuEventDestroy(start_ev)
        cuda.cuEventDestroy(stop_ev)
        cuda.cuStreamDestroy(stream)
        cuda.cuCtxDestroy(ctx)

    print()
    print("Notes:")
    print("  - GB/s = decimal (bytes/s / 1e9). PCIe Gen3 x16 theoretical ~15.75 GB/s.")
    print("  - V100 PCIe H2D/D2H typically saturates near ~12 GB/s with large pinned transfers.")
    print("  - Small sizes (<64KiB) are latency-bound; bandwidth climbs with size.")
    print("  - D2D is on-device HBM2 bandwidth (much higher than PCIe).")
    return rows


def write_csv(path: str, rows: List[dict]) -> None:
    if not rows:
        return
    # stable column order
    keys = ["size", "size_h"]
    for k in rows[0]:
        if k not in keys:
            keys.append(k)
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)
    print(f"CSV written: {path}")


def main(argv: Optional[Sequence[str]] = None) -> int:
    p = argparse.ArgumentParser(
        description="NVIDIA GPU memcpy bandwidth test (H2D / D2H / D2D) over size sweep",
    )
    p.add_argument("--device", type=int, default=0, help="CUDA device index (default 0)")
    p.add_argument(
        "--sizes",
        type=parse_sizes,
        default=list(DEFAULT_SIZES),
        help="comma-separated byte sizes (default: 1KiB..1MiB powers of two)",
    )
    p.add_argument("--iters", type=int, default=200, help="timed iterations per size")
    p.add_argument("--warmup", type=int, default=20, help="warmup iterations per size")
    p.add_argument(
        "--no-pinned",
        action="store_true",
        help="skip pinned-host H2D/D2H (not recommended)",
    )
    p.add_argument(
        "--pageable",
        action="store_true",
        help="also measure pageable-host H2D/D2H",
    )
    p.add_argument("--csv", type=str, default="", help="optional CSV output path")
    args = p.parse_args(argv)

    pinned = not args.no_pinned
    if not pinned and not args.pageable:
        # still measure D2D
        pass

    # Host wall-clock fallback note: we use CUDA events for accurate GPU timing.
    t0 = time.time()
    try:
        rows = run_bench(
            device=args.device,
            sizes=args.sizes,
            iters=args.iters,
            warmup=args.warmup,
            pinned=pinned,
            pageable=args.pageable,
        )
    except CudaError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1
    except OSError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    if args.csv:
        write_csv(args.csv, rows)
    print(f"Done in {time.time() - t0:.2f}s")
    return 0


if __name__ == "__main__":
    sys.exit(main())
