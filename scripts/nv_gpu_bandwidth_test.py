#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""
NVIDIA GPU memcpy aggregate bandwidth + latency per message size.

Floods async H2D/D2H/D2D copies (multi-stream + queue depth) and reports
one aggregate GB/s and average us/copy per size.

  ./scripts/nv_gpu_bandwidth_test.py
  ./scripts/nv_gpu_bandwidth_test.py --duplex --csv /tmp/bw.csv
  ./scripts/nv_gpu_bandwidth_test.py --verbose   # full streams×depth grid
"""

from __future__ import annotations

import argparse
import ctypes
import csv
import os
import sys
from typing import Callable, Dict, List, Optional, Sequence, Tuple


CUDA_SUCCESS = 0
CU_MEMHOSTALLOC_PORTABLE = 0x01
CU_EVENT_DEFAULT = 0x0
CU_STREAM_NON_BLOCKING = 0x1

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

# Fixed concurrency used to measure aggregate BW (not swept unless --verbose).
DEFAULT_STREAMS = 8
DEFAULT_DEPTH = 128

# One-shot latency: single stream, sync each copy.
DEFAULT_LAT_ITERS = 200
DEFAULT_LAT_WARMUP = 20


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
        f"cannot load libcuda.so.1 (NVIDIA driver). last error: {last_err}"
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
        self.cuCtxSynchronize = bind("cuCtxSynchronize", [])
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
        self.cuEventRecord = bind("cuEventRecord", [ctypes.c_void_p, ctypes.c_void_p])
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


def measure_flood(
    cuda: Cuda,
    streams: Sequence[ctypes.c_void_p],
    start_ev: ctypes.c_void_p,
    stop_evs: Sequence[ctypes.c_void_p],
    nbytes: int,
    nstreams: int,
    depth: int,
    iters: int,
    warmup: int,
    launch_one: Callable[[int], None],
) -> Tuple[float, float]:
    """
    Return (aggregate_GBps, us_per_copy).
    us_per_copy = wall_time / total_copies  (effective avg under flood).
    """
    copies_per_stream = iters * depth
    total_copies = copies_per_stream * nstreams

    for _ in range(max(1, warmup)):
        for i in range(nstreams):
            for _d in range(max(1, min(depth, 8))):
                launch_one(i)
    for i in range(nstreams):
        cuda.check(cuda.cuStreamSynchronize(streams[i]), "sync warmup")

    cuda.check(cuda.cuCtxSynchronize(), "cuCtxSynchronize(pre)")
    cuda.check(cuda.cuEventRecord(start_ev, streams[0]), "cuEventRecord(start)")

    for _ in range(iters):
        for i in range(nstreams):
            for _d in range(depth):
                launch_one(i)

    for i in range(nstreams):
        cuda.check(cuda.cuEventRecord(stop_evs[i], streams[i]), f"stop[{i}]")
    for i in range(nstreams):
        cuda.check(cuda.cuEventSynchronize(stop_evs[i]), f"sync[{i}]")

    max_ms = 0.0
    for i in range(nstreams):
        ms = ctypes.c_float()
        cuda.check(
            cuda.cuEventElapsedTime(ctypes.byref(ms), start_ev, stop_evs[i]),
            f"elapsed[{i}]",
        )
        if ms.value > max_ms:
            max_ms = ms.value

    total_s = max_ms / 1e3
    if total_s <= 0 or total_copies <= 0:
        return 0.0, 0.0
    gbps = (nbytes * total_copies / total_s) / 1e9
    us_copy = (total_s / total_copies) * 1e6
    return gbps, us_copy


def measure_oneshot_lat(
    cuda: Cuda,
    stream: ctypes.c_void_p,
    start_ev: ctypes.c_void_p,
    stop_ev: ctypes.c_void_p,
    iters: int,
    warmup: int,
    launch_one: Callable[[int], None],
) -> float:
    """
    One-shot latency (us): enqueue one copy on stream 0, sync each time.
    Closer to 'per-op latency' than flood us/copy.
    """
    for _ in range(max(1, warmup)):
        launch_one(0)
        cuda.check(cuda.cuStreamSynchronize(stream), "lat warmup sync")

    cuda.check(cuda.cuCtxSynchronize(), "lat pre sync")
    cuda.check(cuda.cuEventRecord(start_ev, stream), "lat start")
    for _ in range(iters):
        launch_one(0)
        cuda.check(cuda.cuStreamSynchronize(stream), "lat sync")
    cuda.check(cuda.cuEventRecord(stop_ev, stream), "lat stop")
    cuda.check(cuda.cuEventSynchronize(stop_ev), "lat stop sync")

    ms = ctypes.c_float()
    cuda.check(
        cuda.cuEventElapsedTime(ctypes.byref(ms), start_ev, stop_ev),
        "lat elapsed",
    )
    if iters <= 0 or ms.value <= 0:
        return 0.0
    return (ms.value * 1e3) / iters  # ms -> us / iters


class BenchCtx:
    def __init__(self, cuda: Cuda, device: int, max_streams: int, max_size: int) -> None:
        self.cuda = cuda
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
            cuda.check(
                cuda.cuStreamCreate(ctypes.byref(s), CU_STREAM_NON_BLOCKING),
                "cuStreamCreate",
            )
            self.streams.append(s)
            ev = ctypes.c_void_p()
            cuda.check(cuda.cuEventCreate(ctypes.byref(ev), CU_EVENT_DEFAULT), "cuEventCreate")
            self.stop_evs.append(ev)

        self.start_ev = ctypes.c_void_p()
        cuda.check(
            cuda.cuEventCreate(ctypes.byref(self.start_ev), CU_EVENT_DEFAULT),
            "cuEventCreate(start)",
        )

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
    depths: Sequence[int],
    iters: int,
    warmup: int,
    lat_iters: int,
    lat_warmup: int,
    do_h2d: bool,
    do_d2h: bool,
    do_d2d: bool,
    do_duplex: bool,
    verbose: bool,
) -> List[dict]:
    max_streams = max(stream_counts)
    max_size = max(sizes)
    cuda = Cuda()
    bench = BenchCtx(cuda, device, max_streams, max_size)

    kind_cols: List[str] = []
    if do_h2d:
        kind_cols.append("H2D")
    if do_d2h:
        kind_cols.append("D2H")
    if do_duplex:
        kind_cols.append("DUPLEX")
    if do_d2d:
        kind_cols.append("D2D")

    if verbose:
        print(
            f"# device={bench.device} {bench.dev_name}  "
            f"streams={list(stream_counts)} depth={list(depths)} "
            f"iters={iters} lat_iters={lat_iters}",
            file=sys.stderr,
        )

    # best BW per size; keep matching flood us + oneshot lat for that BW point
    best_by_size: Dict[int, dict] = {}

    try:
        for nbytes in sizes:
            for nstreams in stream_counts:
                for depth in depths:

                    def time_dir(launch_one: Callable[[int], None]) -> Tuple[float, float]:
                        return measure_flood(
                            cuda,
                            bench.streams,
                            bench.start_ev,
                            bench.stop_evs,
                            nbytes,
                            nstreams,
                            depth,
                            iters,
                            warmup,
                            launch_one,
                        )

                    def lat_dir(launch_one: Callable[[int], None]) -> float:
                        return measure_oneshot_lat(
                            cuda,
                            bench.streams[0],
                            bench.start_ev,
                            bench.stop_evs[0],
                            lat_iters,
                            lat_warmup,
                            launch_one,
                        )

                    measured_bw: Dict[str, float] = {}
                    measured_us: Dict[str, float] = {}
                    measured_lat: Dict[str, float] = {}

                    if do_h2d:
                        def launch_h2d(i: int, n=nbytes):
                            cuda.check(
                                cuda.cuMemcpyHtoDAsync(
                                    bench.d_a[i],
                                    bench.h_pin[i],
                                    n,
                                    bench.streams[i],
                                ),
                                "H2D",
                            )

                        gb, us = time_dir(launch_h2d)
                        measured_bw["H2D"] = gb
                        measured_us["H2D"] = us
                        measured_lat["H2D"] = lat_dir(launch_h2d)

                    if do_d2h:
                        def launch_d2h(i: int, n=nbytes):
                            cuda.check(
                                cuda.cuMemcpyDtoHAsync(
                                    bench.h_pin[i],
                                    bench.d_a[i],
                                    n,
                                    bench.streams[i],
                                ),
                                "D2H",
                            )

                        gb, us = time_dir(launch_d2h)
                        measured_bw["D2H"] = gb
                        measured_us["D2H"] = us
                        measured_lat["D2H"] = lat_dir(launch_d2h)

                    if do_duplex:
                        def launch_duplex(i: int, n=nbytes):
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
                        measured_bw["DUPLEX"] = gb
                        measured_us["DUPLEX"] = us
                        measured_lat["DUPLEX"] = lat_dir(launch_duplex)

                    if do_d2d:
                        def launch_d2d(i: int, n=nbytes):
                            cuda.check(
                                cuda.cuMemcpyDtoDAsync(
                                    bench.d_b[i],
                                    bench.d_a[i],
                                    n,
                                    bench.streams[i],
                                ),
                                "D2D",
                            )

                        gb, us = time_dir(launch_d2d)
                        measured_bw["D2D"] = gb
                        measured_us["D2D"] = us
                        measured_lat["D2D"] = lat_dir(launch_d2d)

                    if verbose:
                        parts = [
                            f"{nbytes:10d}",
                            f"{human_bytes(nbytes):>8}",
                            f"{nstreams:7d}",
                            f"{depth:6d}",
                        ]
                        for k in kind_cols:
                            parts.append(f"{measured_bw[k]:10.3f}")
                            parts.append(f"{measured_lat[k]:10.3f}")
                        print(" ".join(parts), file=sys.stderr)

                    cur = best_by_size.get(nbytes)
                    if cur is None:
                        row = {
                            "size": nbytes,
                            "size_h": human_bytes(nbytes),
                        }
                        for k in measured_bw:
                            row[f"{k}_GBps"] = measured_bw[k]
                            row[f"{k}_us"] = measured_us[k]
                            row[f"{k}_lat_us"] = measured_lat[k]
                        best_by_size[nbytes] = row
                    else:
                        for k, v in measured_bw.items():
                            key = f"{k}_GBps"
                            if v > cur.get(key, 0.0):
                                cur[key] = v
                                cur[f"{k}_us"] = measured_us[k]
                                cur[f"{k}_lat_us"] = measured_lat[k]
    finally:
        bench.close()

    rows = [best_by_size[s] for s in sizes if s in best_by_size]

    # Compact table: BW + one-shot latency per direction
    hdr = [f"{'size':>10}", f"{'size_h':>8}"]
    for k in kind_cols:
        hdr.append(f"{k+'(GB/s)':>12}")
        hdr.append(f"{k+'(us)':>10}")
    print(" ".join(hdr))
    for row in rows:
        parts = [f"{row['size']:10d}", f"{row['size_h']:>8}"]
        for k in kind_cols:
            parts.append(f"{row[f'{k}_GBps']:12.3f}")
            parts.append(f"{row[f'{k}_lat_us']:10.3f}")
        print(" ".join(parts))

    return rows


def write_csv(path: str, rows: List[dict]) -> None:
    if not rows:
        return
    keys = list(rows[0].keys())
    with open(path, "w", newline="") as f:
        w = csv.DictWriter(f, fieldnames=keys)
        w.writeheader()
        w.writerows(rows)


def main(argv: Optional[Sequence[str]] = None) -> int:
    p = argparse.ArgumentParser(
        description="Per-size NVIDIA GPU memcpy bandwidth (GB/s) and latency (us)",
    )
    p.add_argument("--device", type=int, default=0)
    p.add_argument("--sizes", type=parse_sizes, default=list(DEFAULT_SIZES))
    p.add_argument(
        "--streams",
        type=parse_int_list,
        default=[DEFAULT_STREAMS],
        help=f"CUDA streams (default: {DEFAULT_STREAMS}; list = take best per size)",
    )
    p.add_argument(
        "--depth",
        type=parse_int_list,
        default=[DEFAULT_DEPTH],
        help=f"outstanding copies/stream/iter (default: {DEFAULT_DEPTH})",
    )
    p.add_argument("--iters", type=int, default=50)
    p.add_argument("--warmup", type=int, default=5)
    p.add_argument(
        "--lat-iters",
        type=int,
        default=DEFAULT_LAT_ITERS,
        help=f"one-shot latency iterations (default: {DEFAULT_LAT_ITERS})",
    )
    p.add_argument(
        "--lat-warmup",
        type=int,
        default=DEFAULT_LAT_WARMUP,
        help=f"one-shot latency warmup (default: {DEFAULT_LAT_WARMUP})",
    )
    p.add_argument("--no-h2d", action="store_true")
    p.add_argument("--no-d2h", action="store_true")
    p.add_argument("--no-d2d", action="store_true", help="skip D2D (default: measure)")
    p.add_argument("--duplex", action="store_true")
    p.add_argument(
        "--only",
        choices=("h2d", "d2h", "d2d", "duplex", "pcie"),
        default="",
    )
    p.add_argument(
        "--verbose",
        action="store_true",
        help="print streams×depth grid to stderr; stdout still one row/size",
    )
    p.add_argument("--csv", type=str, default="")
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

    try:
        rows = run_bench(
            device=args.device,
            sizes=args.sizes,
            stream_counts=args.streams,
            depths=args.depth,
            iters=args.iters,
            warmup=args.warmup,
            lat_iters=args.lat_iters,
            lat_warmup=args.lat_warmup,
            do_h2d=do_h2d,
            do_d2h=do_d2h,
            do_d2d=do_d2d,
            do_duplex=do_duplex,
            verbose=args.verbose,
        )
    except CudaError as e:
        print(f"ERROR: {e}", file=sys.stderr)
        return 1

    if args.csv:
        write_csv(args.csv, rows)
    return 0


if __name__ == "__main__":
    sys.exit(main())
