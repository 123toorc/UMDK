#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
Measure NVIDIA GPU memcpy bandwidth (H2D / D2H / D2D) across message sizes
and concurrent CUDA streams.

Uses CUDA Driver API via ctypes (libcuda.so.1 only — no nvcc / CUDA toolkit needed).

Examples (Tesla V100 PCIe):
  # single-stream baseline (default sizes 1KiB..1MiB)
  ./scripts/nv_gpu_bandwidth_test.py

  # concurrent: 1/2/4/8 streams × each size  →  find peak BW per granularity
  ./scripts/nv_gpu_bandwidth_test.py --streams 1,2,4,8 --csv /tmp/v100_bw.csv

  # also measure bidirectional (H2D+D2H overlapping on half/half streams)
  ./scripts/nv_gpu_bandwidth_test.py --streams 1,2,4,8 --duplex

  ./scripts/nv_gpu_bandwidth_test.py --device 0 --iters 500 --warmup 50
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
CU_EVENT_DEFAULT = 0x0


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
        self.cuMemFreeHost = bind("cuMemFreeHost", [ctypes.c_void_p])
        self.cuMemHostAlloc = bind(
            "cuMemHostAlloc",
            [ctypes.POINTER(ctypes.c_void_p), ctypes.c_size_t, ctypes.c_uint],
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

DEFAULT_STREAMS = (1, 2, 4, 8)


def human_bytes(n: int) -> str:
    if n < 1024:
        return f"{n}B"
    if n < 1024 * 1024:
        return f"{n / 1024:.0f}KiB" if n % 1024 == 0 else f"{n / 1024:.2f}KiB"
    if n < 1024 * 1024 * 1024:
        return (
            f"{n / (1024 * 1024):.0f}MiB"
            if n % (1024 * 1024) == 0
            else f"{n / (1024 * 1024):.2f}MiB"
        )
    return f"{n / (1024 ** 3):.2f}GiB"


def parse_int_list(s: str) -> List[int]:
    """Parse '1,2,4,8' or '1 2 4 8' into positive ints."""
    parts = s.replace(" ", ",").split(",")
    out: List[int] = []
    for part in parts:
        if not part:
            continue
        n = int(part)
        if n <= 0:
            raise argparse.ArgumentTypeError(f"invalid positive int: {part}")
        out.append(n)
    if not out:
        raise argparse.ArgumentTypeError("empty list")
    return out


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


def measure_concurrent(
    cuda: Cuda,
    streams: Sequence[ctypes.c_void_p],
    start_ev: ctypes.c_void_p,
    stop_evs: Sequence[ctypes.c_void_p],
    nbytes: int,
    nstreams: int,
    iters: int,
    warmup: int,
    launch_round: Callable[[], None],
) -> Tuple[float, float, float]:
    """
    Issue `launch_round()` which enqueues one copy on each of nstreams streams.
    Aggregate BW = (nbytes * nstreams * iters) / elapsed.

    Returns: (aggregate_GBps, per_copy_us, wall_ms)
    """
    for _ in range(warmup):
        launch_round()
    for s in streams[:nstreams]:
        cuda.check(cuda.cuStreamSynchronize(s), "cuStreamSynchronize(warmup)")

    # Record start on stream 0, then flood all streams, then stop on each stream.
    cuda.check(cuda.cuEventRecord(start_ev, streams[0]), "cuEventRecord(start)")
    for _ in range(iters):
        launch_round()
    for i in range(nstreams):
        cuda.check(
            cuda.cuEventRecord(stop_evs[i], streams[i]),
            f"cuEventRecord(stop[{i}])",
        )
    for i in range(nstreams):
        cuda.check(cuda.cuEventSynchronize(stop_evs[i]), f"cuEventSynchronize(stop[{i}])")

    # Elapsed = max over streams of (stop_i - start). start is on stream 0;
    # CUDA events in the same context are globally ordered in time, so this works.
    max_ms = 0.0
    for i in range(nstreams):
        ms = ctypes.c_float()
        cuda.check(
            cuda.cuEventElapsedTime(ctypes.byref(ms), start_ev, stop_evs[i]),
            f"cuEventElapsedTime[{i}]",
        )
        if ms.value > max_ms:
            max_ms = ms.value

    total_s = max_ms / 1e3
    if total_s <= 0:
        return 0.0, 0.0, 0.0
    total_bytes = nbytes * nstreams * iters
    gbps = (total_bytes / total_s) / 1e9
    # average time per individual copy
    per_copy_us = (total_s / iters) * 1e6  # one "round" across all streams
    return gbps, per_copy_us, max_ms


class BenchCtx:
    """GPU resources sized for max concurrency."""

    def __init__(self, cuda: Cuda, device: int, max_streams: int, max_size: int) -> None:
        self.cuda = cuda
        self.max_streams = max_streams
        self.max_size = max_size

        cuda.check(cuda.cuInit(0), "cuInit")
        count = ctypes.c_int()
        cuda.check(cuda.cuDeviceGetCount(ctypes.byref(count)), "cuDeviceGetCount")
        if count.value <= 0:
            raise CudaError("no CUDA devices found")
        if device < 0 or device >= count.value:
            raise CudaError(f"invalid --device {device}, available 0..{count.value - 1}")

        self.dev = ctypes.c_int()
        cuda.check(cuda.cuDeviceGet(ctypes.byref(self.dev), device), "cuDeviceGet")
        name_buf = ctypes.create_string_buffer(256)
        cuda.check(cuda.cuDeviceGetName(name_buf, 256, self.dev), "cuDeviceGetName")
        self.dev_name = name_buf.value.decode(errors="replace")
        self.device = device

        self.ctx = ctypes.c_void_p()
        cuda.check(cuda.cuCtxCreate(ctypes.byref(self.ctx), 0, self.dev), "cuCtxCreate")

        self.streams: List[ctypes.c_void_p] = []
        self.stop_evs: List[ctypes.c_void_p] = []
        for _ in range(max_streams):
            s = ctypes.c_void_p()
            cuda.check(cuda.cuStreamCreate(ctypes.byref(s), 0), "cuStreamCreate")
            self.streams.append(s)
            ev = ctypes.c_void_p()
            cuda.check(cuda.cuEventCreate(ctypes.byref(ev), CU_EVENT_DEFAULT), "cuEventCreate")
            self.stop_evs.append(ev)

        self.start_ev = ctypes.c_void_p()
        cuda.check(
            cuda.cuEventCreate(ctypes.byref(self.start_ev), CU_EVENT_DEFAULT),
            "cuEventCreate(start)",
        )

        # Per-stream buffers so concurrent copies don't serialize on one allocation.
        self.d_a: List[ctypes.c_ulonglong] = []
        self.d_b: List[ctypes.c_ulonglong] = []
        self.h_pin: List[ctypes.c_void_p] = []
        for _ in range(max_streams):
            da = ctypes.c_ulonglong()
            db = ctypes.c_ulonglong()
            cuda.check(cuda.cuMemAlloc(ctypes.byref(da), max_size), "cuMemAlloc(d_a)")
            cuda.check(cuda.cuMemAlloc(ctypes.byref(db), max_size), "cuMemAlloc(d_b)")
            self.d_a.append(da)
            self.d_b.append(db)
            hp = ctypes.c_void_p()
            cuda.check(
                cuda.cuMemHostAlloc(
                    ctypes.byref(hp), max_size, CU_MEMHOSTALLOC_PORTABLE
                ),
                "cuMemHostAlloc",
            )
            self.h_pin.append(hp)

    def close(self) -> None:
        c = self.cuda
        for hp in self.h_pin:
            c.cuMemFreeHost(hp)
        for da in self.d_a:
            c.cuMemFree(da)
        for db in self.d_b:
            c.cuMemFree(db)
        c.cuEventDestroy(self.start_ev)
        for ev in self.stop_evs:
            c.cuEventDestroy(ev)
        for s in self.streams:
            c.cuStreamDestroy(s)
        c.cuCtxDestroy(self.ctx)


def run_bench(
    device: int,
    sizes: Sequence[int],
    stream_counts: Sequence[int],
    iters: int,
    warmup: int,
    do_h2d: bool,
    do_d2h: bool,
    do_d2d: bool,
    do_duplex: bool,
) -> List[dict]:
    max_streams = max(stream_counts)
    max_size = max(sizes)
    cuda = Cuda()
    bench = BenchCtx(cuda, device, max_streams, max_size)

    print(f"Device {bench.device}: {bench.dev_name}")
    print(
        f"iters={iters}  warmup={warmup}  "
        f"streams={list(stream_counts)}  sizes={ [human_bytes(s) for s in sizes] }"
    )
    dirs = []
    if do_h2d:
        dirs.append("H2D")
    if do_d2h:
        dirs.append("D2H")
    if do_d2d:
        dirs.append("D2D")
    if do_duplex:
        dirs.append("DUPLEX(H2D+D2H)")
    print(f"directions={dirs}")
    print()
    print(
        "Aggregate GB/s = (size × streams × iters) / wall_time. "
        "Higher streams help small packets hide PCIe latency."
    )
    print()

    # Header
    kind_cols: List[str] = []
    if do_h2d:
        kind_cols.append("H2D")
    if do_d2h:
        kind_cols.append("D2H")
    if do_duplex:
        kind_cols.append("DUPLEX")
    if do_d2d:
        kind_cols.append("D2D")

    hdr = [f"{'size':>10}", f"{'size_h':>8}", f"{'streams':>7}"]
    for k in kind_cols:
        hdr.append(f"{k+'(GB/s)':>14}")
        hdr.append(f"{k+'(round_us)':>14}")
    print(" ".join(hdr))
    print("-" * len(" ".join(hdr)))

    rows: List[dict] = []
    # Track best aggregate BW per direction for summary
    best: dict = {k: (0.0, 0, 0) for k in kind_cols}  # dir -> (gbps, size, streams)

    try:
        for nbytes in sizes:
            for nstreams in stream_counts:
                row: dict = {
                    "size": nbytes,
                    "size_h": human_bytes(nbytes),
                    "streams": nstreams,
                }

                def time_dir(launch_round: Callable[[], None]) -> Tuple[float, float]:
                    gb, round_us, _ = measure_concurrent(
                        cuda,
                        bench.streams,
                        bench.start_ev,
                        bench.stop_evs,
                        nbytes,
                        nstreams,
                        iters,
                        warmup,
                        launch_round,
                    )
                    return gb, round_us

                if do_h2d:
                    def launch_h2d(n=nbytes, ns=nstreams):
                        for i in range(ns):
                            cuda.check(
                                cuda.cuMemcpyHtoDAsync(
                                    bench.d_a[i], bench.h_pin[i], n, bench.streams[i]
                                ),
                                "H2D",
                            )

                    gb, us = time_dir(launch_h2d)
                    row["H2D_GBps"] = gb
                    row["H2D_round_us"] = us
                    if gb > best["H2D"][0]:
                        best["H2D"] = (gb, nbytes, nstreams)

                if do_d2h:
                    def launch_d2h(n=nbytes, ns=nstreams):
                        for i in range(ns):
                            cuda.check(
                                cuda.cuMemcpyDtoHAsync(
                                    bench.h_pin[i], bench.d_a[i], n, bench.streams[i]
                                ),
                                "D2H",
                            )

                    gb, us = time_dir(launch_d2h)
                    row["D2H_GBps"] = gb
                    row["D2H_round_us"] = us
                    if gb > best["D2H"][0]:
                        best["D2H"] = (gb, nbytes, nstreams)

                if do_duplex:
                    # Even streams H2D, odd streams D2H → bidirectional PCIe load.
                    # Need at least 2 streams; with 1 stream fall back to H2D only counted once.
                    def launch_duplex(n=nbytes, ns=nstreams):
                        for i in range(ns):
                            if i % 2 == 0:
                                cuda.check(
                                    cuda.cuMemcpyHtoDAsync(
                                        bench.d_a[i],
                                        bench.h_pin[i],
                                        n,
                                        bench.streams[i],
                                    ),
                                    "DUPLEX-H2D",
                                )
                            else:
                                cuda.check(
                                    cuda.cuMemcpyDtoHAsync(
                                        bench.h_pin[i],
                                        bench.d_a[i],
                                        n,
                                        bench.streams[i],
                                    ),
                                    "DUPLEX-D2H",
                                )

                    gb, us = time_dir(launch_duplex)
                    row["DUPLEX_GBps"] = gb
                    row["DUPLEX_round_us"] = us
                    if gb > best["DUPLEX"][0]:
                        best["DUPLEX"] = (gb, nbytes, nstreams)

                if do_d2d:
                    def launch_d2d(n=nbytes, ns=nstreams):
                        for i in range(ns):
                            cuda.check(
                                cuda.cuMemcpyDtoDAsync(
                                    bench.d_b[i], bench.d_a[i], n, bench.streams[i]
                                ),
                                "D2D",
                            )

                    gb, us = time_dir(launch_d2d)
                    row["D2D_GBps"] = gb
                    row["D2D_round_us"] = us
                    if gb > best["D2D"][0]:
                        best["D2D"] = (gb, nbytes, nstreams)

                parts = [
                    f"{nbytes:10d}",
                    f"{human_bytes(nbytes):>8}",
                    f"{nstreams:7d}",
                ]
                for k in kind_cols:
                    parts.append(f"{row[f'{k}_GBps']:14.3f}")
                    parts.append(f"{row[f'{k}_round_us']:14.3f}")
                print(" ".join(parts))
                rows.append(row)
            # blank line between sizes for readability when many stream counts
            if len(stream_counts) > 1:
                print()
    finally:
        bench.close()

    print("Peak aggregate bandwidth:")
    for k in kind_cols:
        gb, sz, ns = best[k]
        print(f"  {k:8s}  {gb:8.3f} GB/s   @ size={human_bytes(sz):>8}  streams={ns}")
    print()
    print("Notes:")
    print("  - GB/s = decimal (bytes/s / 1e9). PCIe Gen3 x16 theoretical ~15.75 GB/s one-way.")
    print("  - Small packets: raise --streams to hide launch/PCIe latency and climb toward peak.")
    print("  - DUPLEX = half streams H2D + half D2H; aggregate can exceed one-way PCIe peak.")
    print("  - D2D is on-device HBM; concurrent streams help until copy engine / HBM saturates.")
    return rows


def write_csv(path: str, rows: List[dict]) -> None:
    if not rows:
        return
    keys = ["size", "size_h", "streams"]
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
        description=(
            "NVIDIA GPU memcpy bandwidth test with concurrent CUDA streams "
            "(size × concurrency sweep)"
        ),
    )
    p.add_argument("--device", type=int, default=0, help="CUDA device index (default 0)")
    p.add_argument(
        "--sizes",
        type=parse_sizes,
        default=list(DEFAULT_SIZES),
        help="comma-separated byte sizes (default: 1KiB..1MiB powers of two)",
    )
    p.add_argument(
        "--streams",
        type=parse_int_list,
        default=list(DEFAULT_STREAMS),
        help="comma-separated concurrent CUDA stream counts (default: 1,2,4,8)",
    )
    p.add_argument("--iters", type=int, default=200, help="timed rounds per (size,streams)")
    p.add_argument("--warmup", type=int, default=20, help="warmup rounds")
    p.add_argument(
        "--no-h2d", action="store_true", help="skip host→device pinned bandwidth"
    )
    p.add_argument(
        "--no-d2h", action="store_true", help="skip device→host pinned bandwidth"
    )
    p.add_argument("--no-d2d", action="store_true", help="skip device→device bandwidth")
    p.add_argument(
        "--duplex",
        action="store_true",
        help="also measure bidirectional (even streams H2D, odd D2H)",
    )
    p.add_argument(
        "--only",
        choices=("h2d", "d2h", "d2d", "duplex", "pcie"),
        default="",
        help="run only one direction group: h2d|d2h|d2d|duplex|pcie(H2D+D2H)",
    )
    p.add_argument("--csv", type=str, default="", help="optional CSV output path")
    args = p.parse_args(argv)

    do_h2d = not args.no_h2d
    do_d2h = not args.no_d2h
    do_d2d = not args.no_d2d
    do_duplex = args.duplex

    if args.only:
        do_h2d = do_d2h = do_d2d = do_duplex = False
        if args.only == "h2d":
            do_h2d = True
        elif args.only == "d2h":
            do_d2h = True
        elif args.only == "d2d":
            do_d2d = True
        elif args.only == "duplex":
            do_duplex = True
        elif args.only == "pcie":
            do_h2d = do_d2h = True

    if max(args.streams) > 64:
        print("WARNING: >64 streams is usually diminishing returns", file=sys.stderr)

    t0 = time.time()
    try:
        rows = run_bench(
            device=args.device,
            sizes=args.sizes,
            stream_counts=args.streams,
            iters=args.iters,
            warmup=args.warmup,
            do_h2d=do_h2d,
            do_d2h=do_d2h,
            do_d2d=do_d2d,
            do_duplex=do_duplex,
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
