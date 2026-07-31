#!/usr/bin/env python3
"""Fuse single-process BW and multi-process aggregate BW onto one chart.

Usage:
  python3 scripts/plot_bw_fusion.py runs/run_001 runs_asn/run_001
  python3 scripts/plot_bw_fusion.py --single runs/run_001 --asn runs_asn/run_001
  python3 scripts/plot_bw_fusion.py runs/run_001 runs_asn/run_001 -o plots/fusion_run_001

Layouts auto-detected:
  single:  <run>/(server_results/)?bw/<mode>/<size>/*.log
  asn:     <run>/bw/<mode>/<size>_nN/w*_server.log   (sum workers = aggregate)

Each mode is drawn as two series when both sides exist:
  default (single)
  default (agg n=2)
"""

from __future__ import annotations

import argparse
import re
import shutil
import sys
from collections import defaultdict
from pathlib import Path
from typing import Dict, List, Optional, Tuple

try:
    import matplotlib.pyplot as plt
except ImportError:
    print("matplotlib is required: pip install matplotlib", file=sys.stderr)
    sys.exit(1)

BW_AVG_RE = re.compile(
    r"BW\s+average\s*[:=]\s*([0-9]+(?:\.[0-9]+)?)\s*(MB/s|GB/s|MiB/s|GiB/s)?",
    re.IGNORECASE,
)
SIZE_DIR_RE = re.compile(r"^(\d+)(?:_n(\d+))?$")
MODE_ORDER = ("default", "h2d", "proxy", "peermem")

# Optional H2D reference (MB/s); GB/s * 1000 from prior V100 one-shot flood.
H2D_REF_MBPS = {
    1024: 410.0,
    2048: 780.0,
    4096: 1400.0,
    8192: 2300.0,
    16384: 3200.0,
    32768: 4100.0,
    65536: 5000.0,
    131072: 5600.0,
    262144: 6000.0,
    524288: 6200.0,
    1048576: 6300.0,
}


def parse_bw_avg_mbps(text: str) -> Optional[float]:
    m = BW_AVG_RE.search(text)
    if not m:
        return None
    val = float(m.group(1))
    unit = (m.group(2) or "MB/s").lower()
    if unit.startswith("g"):
        return val * 1000.0
    return val


def read_bw_from_log(path: Path) -> Optional[float]:
    try:
        text = path.read_text(errors="ignore")
    except OSError:
        return None
    return parse_bw_avg_mbps(text)


def detect_kind(run_dir: Path) -> str:
    """Return 'asn', 'single', or 'unknown'."""
    bw = run_dir / "bw"
    sr_bw = run_dir / "server_results" / "bw"
    if bw.is_dir():
        for p in bw.rglob("*_server.log"):
            if SIZE_DIR_RE.match(p.parent.name) and "_n" in p.parent.name:
                return "asn"
        for p in bw.rglob("*.log"):
            if SIZE_DIR_RE.match(p.parent.name) and "_n" not in p.parent.name:
                return "single"
    if sr_bw.is_dir():
        return "single"
    return "unknown"


def find_bw_root(run_dir: Path) -> Optional[Path]:
    for cand in (run_dir / "bw", run_dir / "server_results" / "bw"):
        if cand.is_dir():
            return cand
    return None


def load_single(run_dir: Path) -> Dict[str, Dict[int, float]]:
    """mode -> {size_bytes: bw_mbps}."""
    root = find_bw_root(run_dir)
    if root is None:
        raise FileNotFoundError(f"no bw/ under {run_dir}")

    out: Dict[str, Dict[int, float]] = defaultdict(dict)
    for mode_dir in sorted(p for p in root.iterdir() if p.is_dir()):
        mode = mode_dir.name
        for size_dir in sorted(p for p in mode_dir.iterdir() if p.is_dir()):
            m = SIZE_DIR_RE.match(size_dir.name)
            if not m or m.group(2) is not None:
                continue
            size = int(m.group(1))
            vals: List[float] = []
            for log in sorted(size_dir.glob("*.log")):
                # Prefer server-side averages when both exist.
                name = log.name.lower()
                if "client" in name and any(
                    "server" in x.name.lower() for x in size_dir.glob("*.log")
                ):
                    continue
                v = read_bw_from_log(log)
                if v is not None:
                    vals.append(v)
            if vals:
                out[mode][size] = sum(vals) / len(vals)
    return dict(out)


def load_asn_aggregate(run_dir: Path) -> Tuple[Dict[str, Dict[int, float]], Dict[str, int]]:
    """Return (mode -> {size: agg_mbps}, mode -> nproc used)."""
    root = find_bw_root(run_dir)
    if root is None:
        raise FileNotFoundError(f"no bw/ under {run_dir}")

    # mode,size -> list of (worker_tag, bw)
    buckets: Dict[Tuple[str, int], Dict[str, float]] = defaultdict(dict)
    nproc_seen: Dict[str, int] = {}

    for mode_dir in sorted(p for p in root.iterdir() if p.is_dir()):
        mode = mode_dir.name
        for size_dir in sorted(p for p in mode_dir.iterdir() if p.is_dir()):
            m = SIZE_DIR_RE.match(size_dir.name)
            if not m:
                continue
            size = int(m.group(1))
            n = int(m.group(2)) if m.group(2) else None
            if n is not None:
                nproc_seen[mode] = max(nproc_seen.get(mode, 0), n)

            for log in sorted(size_dir.glob("*_server.log")):
                v = read_bw_from_log(log)
                if v is None:
                    continue
                # worker key from filename prefix, e.g. w00_server.log
                key = log.name.split("_server", 1)[0]
                buckets[(mode, size)][key] = v

            # fallback: any *.log if no *_server.log matched
            if not buckets[(mode, size)]:
                for log in sorted(size_dir.glob("*.log")):
                    if "client" in log.name.lower():
                        continue
                    v = read_bw_from_log(log)
                    if v is None:
                        continue
                    buckets[(mode, size)][log.stem] = v

    out: Dict[str, Dict[int, float]] = defaultdict(dict)
    for (mode, size), workers in buckets.items():
        if workers:
            out[mode][size] = sum(workers.values())
            if mode not in nproc_seen:
                nproc_seen[mode] = len(workers)
    return dict(out), nproc_seen


def mode_sort_key(mode: str) -> Tuple[int, str]:
    try:
        return (MODE_ORDER.index(mode), mode)
    except ValueError:
        return (len(MODE_ORDER), mode)


def plot_fusion(
    single: Dict[str, Dict[int, float]],
    asn: Dict[str, Dict[int, float]],
    nproc: Dict[str, int],
    out_path: Path,
    title: str,
    show_h2d: bool,
) -> None:
    modes = sorted(set(single) | set(asn), key=mode_sort_key)
    if not modes:
        raise RuntimeError("no bandwidth data found in either run directory")

    fig, ax = plt.subplots(figsize=(10, 6))
    cmap = plt.get_cmap("tab10")

    for i, mode in enumerate(modes):
        color = cmap(i % 10)

        if mode in single and single[mode]:
            sizes = sorted(single[mode])
            ys = [single[mode][s] for s in sizes]
            ax.plot(
                sizes,
                ys,
                marker="o",
                linestyle="-",
                color=color,
                linewidth=2.0,
                markersize=5,
                label=f"{mode} (single)",
            )

        if mode in asn and asn[mode]:
            sizes = sorted(asn[mode])
            ys = [asn[mode][s] for s in sizes]
            n = nproc.get(mode)
            n_label = f"n={n}" if n else "agg"
            ax.plot(
                sizes,
                ys,
                marker="s",
                linestyle="--",
                color=color,
                linewidth=2.0,
                markersize=5,
                label=f"{mode} (agg {n_label})",
            )

    if show_h2d:
        sizes = sorted(H2D_REF_MBPS)
        ax.plot(
            sizes,
            [H2D_REF_MBPS[s] for s in sizes],
            marker="^",
            linestyle=":",
            color="0.35",
            linewidth=1.8,
            markersize=5,
            label="H2D ref (cuMemcpy)",
        )

    ax.set_xscale("log", base=2)
    ax.set_xlabel("message size (bytes)")
    ax.set_ylabel("bandwidth (MB/s)")
    ax.set_title(title)
    ax.grid(True, which="both", linestyle=":", alpha=0.5)
    ax.legend(loc="best", fontsize=9)
    fig.tight_layout()
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fig.savefig(out_path, dpi=150)
    plt.close(fig)


def resolve_pair(
    positional: List[str],
    single_arg: Optional[str],
    asn_arg: Optional[str],
) -> Tuple[Path, Path]:
    if single_arg and asn_arg:
        return Path(single_arg), Path(asn_arg)

    if len(positional) != 2:
        raise SystemExit(
            "need exactly two run dirs, e.g.\n"
            "  plot_bw_fusion.py runs/run_001 runs_asn/run_001\n"
            "or\n"
            "  plot_bw_fusion.py --single runs/run_001 --asn runs_asn/run_001"
        )

    a, b = Path(positional[0]), Path(positional[1])
    ka, kb = detect_kind(a), detect_kind(b)

    if ka == "single" and kb == "asn":
        return a, b
    if ka == "asn" and kb == "single":
        return b, a
    if single_arg or asn_arg:
        raise SystemExit("use both --single and --asn together")

    # Heuristic: path name contains asn → asn side
    def score_asn(p: Path) -> int:
        s = str(p).lower()
        return int("asn" in s) + int("runs_asn" in s)

    if score_asn(a) != score_asn(b):
        return (b, a) if score_asn(a) > score_asn(b) else (a, b)

    # Fallback: first = single, second = asn (as user example)
    print(
        f"warning: could not auto-detect layout "
        f"({a}={ka}, {b}={kb}); treating first as single, second as asn",
        file=sys.stderr,
    )
    return a, b


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Fuse single-process and aggregate ASN bandwidth onto one plot."
    )
    ap.add_argument(
        "runs",
        nargs="*",
        help="two run dirs: single and asn (order auto-detected when possible)",
    )
    ap.add_argument("--single", help="single-process run dir (e.g. runs/run_001)")
    ap.add_argument("--asn", help="aggregate ASN run dir (e.g. runs_asn/run_001)")
    ap.add_argument(
        "-o",
        "--outdir",
        default=None,
        help="output directory (default: plots_fusion/<single>__<asn>)",
    )
    ap.add_argument(
        "--clean",
        action="store_true",
        help="remove outdir before writing",
    )
    ap.add_argument(
        "--h2d-ref",
        action="store_true",
        help="overlay hard-coded H2D cuMemcpy reference curve",
    )
    ap.add_argument(
        "--title",
        default=None,
        help="plot title override",
    )
    args = ap.parse_args()

    single_dir, asn_dir = resolve_pair(args.runs, args.single, args.asn)
    if not single_dir.is_dir():
        raise SystemExit(f"single run dir not found: {single_dir}")
    if not asn_dir.is_dir():
        raise SystemExit(f"asn run dir not found: {asn_dir}")

    single = load_single(single_dir)
    asn, nproc = load_asn_aggregate(asn_dir)

    if args.outdir:
        outdir = Path(args.outdir)
    else:
        outdir = Path("plots_fusion") / f"{single_dir.name}__{asn_dir.name}"

    if args.clean and outdir.exists():
        shutil.rmtree(outdir)
    outdir.mkdir(parents=True, exist_ok=True)

    title = args.title or f"BW fusion: {single_dir} + {asn_dir}"
    out_png = outdir / "bw_fusion_combined_line.png"
    plot_fusion(single, asn, nproc, out_png, title, args.h2d_ref)

    # Also dump CSV for inspection
    csv_path = outdir / "bw_fusion.csv"
    all_sizes = sorted(
        {s for m in single.values() for s in m}
        | {s for m in asn.values() for s in m}
    )
    modes = sorted(set(single) | set(asn), key=mode_sort_key)
    with csv_path.open("w") as f:
        cols = ["size"]
        for mode in modes:
            cols.append(f"{mode}_single_MBps")
            n = nproc.get(mode)
            cols.append(f"{mode}_agg_n{n or 'X'}_MBps")
        f.write(",".join(cols) + "\n")
        for size in all_sizes:
            row = [str(size)]
            for mode in modes:
                sv = single.get(mode, {}).get(size)
                av = asn.get(mode, {}).get(size)
                row.append("" if sv is None else f"{sv:.3f}")
                row.append("" if av is None else f"{av:.3f}")
            f.write(",".join(row) + "\n")

    print(f"single: {single_dir}  modes={sorted(single)}")
    print(f"asn:    {asn_dir}  modes={sorted(asn)} nproc={nproc}")
    print(f"wrote {out_png}")
    print(f"wrote {csv_path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
