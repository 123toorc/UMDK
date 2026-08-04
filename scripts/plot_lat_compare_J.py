#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""
对比两个 runs/run_* 的延迟曲线（区别通常是 -J）

- 从 log 解析 -J / --jettys 与 -d / --dev
- 图片按 -d 命名，例如 lat_udmac0d1e2_avg.png
- 点上不标注数值
- 线性坐标；横坐标按 size 点位等距（标签仍为 1K/2K/...）
- 叠加参考线: Local PCIe（原 gdr_copy_to_mapping）

用法:
  ./plot_lat_compare_J.py runs/run_017 runs/run_018
  ./plot_lat_compare_J.py --run-a runs/run_017 --run-b runs/run_018 -m avg -o plots/compare_J_lat --clean
"""

import os
import re
import sys
import shutil
import argparse
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt

LAT_METRIC_MAP = {
    'avg': 5,
    'min': 2,
    'max': 3,
    'median': 4,
    '99': 7,
    '99.9': 8,
    '99.99': 9,
    '99.999': 10,
}

LOCAL_PCIE_MODE_NAME = 'Local PCIe'
REF_MODE_NAMES = (LOCAL_PCIE_MODE_NAME,)

# 原 gdr_copy_to_mapping 参考延迟 (us)
LOCAL_PCIE_LAT_US = {
    1024: 0.4230,
    2048: 0.7107,
    4096: 1.3082,
    8192: 2.5311,
    16384: 4.9992,
    32768: 9.6149,
    65536: 19.1963,
    131072: 37.0352,
    262144: 74.4552,
    524288: 145.3288,
    1048576: 267.9811,
}

J_FLAG_RE = re.compile(r'(?:-J|--jettys)\s+(\d+)')
J_BANNER_RE = re.compile(r'Number of jettys\s*:\s*(\d+)', re.IGNORECASE)
DEV_FLAG_RE = re.compile(r'(?:-d|--dev)\s+(\S+)')
DEV_BANNER_RE = re.compile(r'Device name\s*:\s*(\S+)', re.IGNORECASE)


def human_readable_size(bytes_val):
    if bytes_val >= 1048576:
        return f"{bytes_val // 1048576}M"
    elif bytes_val >= 1024:
        return f"{bytes_val // 1024}K"
    else:
        return str(bytes_val)


def safe_filename(name):
    name = name.strip().rstrip(',')
    return re.sub(r'[^\w.\-]+', '_', name)


def ref_lat_dataframe(name, lat_map):
    return pd.DataFrame([
        {
            'series': name,
            'mode': name,
            'jettys': 0,
            'bytes': b,
            'lat_val': us,
            'run': 'ref',
            'dev': None,
        }
        for b, us in sorted(lat_map.items())
    ])


def parse_jettys_from_log(lines):
    for line in lines[:8]:
        m = J_FLAG_RE.search(line)
        if m:
            return int(m.group(1))
    for line in lines:
        if 'urma_perftest' in line or '_lat' in line or '_bw' in line:
            m = J_FLAG_RE.search(line)
            if m:
                return int(m.group(1))
    for line in lines:
        m = J_BANNER_RE.search(line)
        if m:
            return int(m.group(1))
    return None


def parse_dev_from_log(lines):
    for line in lines[:8]:
        m = DEV_FLAG_RE.search(line)
        if m:
            return m.group(1)
    for line in lines:
        if 'urma_perftest' in line or '-d ' in line or '--dev ' in line:
            m = DEV_FLAG_RE.search(line)
            if m:
                return m.group(1)
    for line in lines:
        m = DEV_BANNER_RE.search(line)
        if m:
            return m.group(1)
    return None


def parse_lat_from_log(filepath, metric='avg', verbose=False):
    try:
        with open(filepath, 'r', encoding='utf-8', errors='ignore') as f:
            lines = f.readlines()
    except Exception as e:
        if verbose:
            print(f"  [ERROR] read {filepath}: {e}")
        return None

    jettys = parse_jettys_from_log(lines)
    dev = parse_dev_from_log(lines)
    idx = LAT_METRIC_MAP.get(metric, 5)

    for line in reversed(lines):
        stripped = line.lstrip()
        if not stripped or not stripped[0].isdigit():
            continue
        parts = stripped.split()
        if len(parts) < 11:
            continue
        try:
            bytes_val = int(parts[0])
            if idx >= len(parts):
                if verbose:
                    print(f"  [WARN] metric index {idx} out of range in {filepath}")
                return None
            lat_val = float(parts[idx])
            return {
                'bytes': bytes_val,
                'lat_val': lat_val,
                'jettys': jettys,
                'dev': dev,
            }
        except ValueError:
            continue
    return None


def collect_data(run_dir, result_type='server', metric='avg', run_tag=None, verbose=False):
    data = []
    run_name = os.path.basename(os.path.normpath(run_dir))
    if run_tag is None:
        run_tag = run_name

    for dirpath, _, filenames in os.walk(run_dir):
        if result_type == 'server' and 'server_results' not in dirpath:
            continue
        if result_type == 'client' and 'client_results' not in dirpath:
            continue
        if result_type is None and (
            'server_results' not in dirpath and 'client_results' not in dirpath
        ):
            continue

        parts = dirpath.split(os.sep)
        try:
            if 'server_results' in parts:
                idx = parts.index('server_results')
            elif 'client_results' in parts:
                idx = parts.index('client_results')
            else:
                continue
            if len(parts) <= idx + 2:
                continue
            test_type = parts[idx + 1]
            mode = parts[idx + 2]
        except ValueError:
            continue

        if test_type != 'lat':
            continue

        for fname in filenames:
            if not fname.endswith('.log'):
                continue
            filepath = os.path.join(dirpath, fname)
            if verbose:
                print(f"  Processing: {filepath}")
            result = parse_lat_from_log(filepath, metric, verbose)
            if not result:
                if verbose:
                    print(f"  No data in {filepath}")
                continue

            j = result['jettys']
            if j is None:
                series = f"{mode} ({run_tag})"
                j_val = -1
                if verbose:
                    print(f"  [WARN] no -J found in {filepath}, label by run name")
            else:
                series = f"{mode} (J={j})"
                j_val = j

            data.append({
                'series': series,
                'mode': mode,
                'jettys': j_val,
                'bytes': result['bytes'],
                'lat_val': result['lat_val'],
                'run': run_tag,
                'dev': result['dev'],
                'log': filepath,
            })
    return pd.DataFrame(data)


def pick_output_dev(df):
    if df.empty or 'dev' not in df.columns:
        return None
    vals = [d for d in df['dev'].tolist() if d]
    if not vals:
        return None
    return max(set(vals), key=vals.count)


def print_data(df):
    if df.empty:
        print("No data to print.")
        return
    print("\n===== Latency by Series =====")
    for series in sorted(df['series'].unique()):
        sub = df[df['series'] == series].sort_values('bytes')
        labels = [human_readable_size(b) for b in sub['bytes'].tolist()]
        print(f"\nSeries: {series}  (run={sub['run'].iloc[0]})")
        print(f"  bytes: {sub['bytes'].tolist()}  (labels: {labels})")
        print(f"  Latency (us): {sub['lat_val'].tolist()}")
    print()


def plot_combined(df, outfile, metric='avg', title=None):
    if df.empty:
        print("No data to plot.")
        return

    series_list = [s for s in sorted(df['series'].unique()) if s not in REF_MODE_NAMES]
    for ref in REF_MODE_NAMES:
        if ref in df['series'].unique():
            series_list.append(ref)

    plt.figure(figsize=(12, 7))
    markers = ['o', 's', '^', 'D', 'v', 'p', '*', 'h']
    colors = plt.cm.tab10.colors

    # 横坐标等距：用序号作 x，标签仍是真实 size
    all_bytes = sorted(df['bytes'].unique())
    size_to_x = {b: i for i, b in enumerate(all_bytes)}
    xtick_pos = list(range(len(all_bytes)))
    xtick_labels = [human_readable_size(b) for b in all_bytes]

    mode_color = {}
    color_i = 0
    for series in series_list:
        if series in REF_MODE_NAMES:
            continue
        mode = df[df['series'] == series]['mode'].iloc[0]
        if mode not in mode_color:
            mode_color[mode] = colors[color_i % len(colors)]
            color_i += 1

    for i, series in enumerate(series_list):
        sub = df[df['series'] == series].sort_values('bytes')
        x = [size_to_x[b] for b in sub['bytes'].values]
        y = sub['lat_val'].values

        if series == LOCAL_PCIE_MODE_NAME:
            plt.plot(x, y, marker='+', linestyle='-.', linewidth=2.5,
                     markersize=9, label=series, color='#2a9d8f', zorder=5)
        else:
            mode = sub['mode'].iloc[0]
            j = int(sub['jettys'].iloc[0]) if 'jettys' in sub.columns else -1
            linestyle = '-' if j <= 1 else '--'
            marker = markers[i % len(markers)]
            plt.plot(x, y, marker=marker, linestyle=linestyle, linewidth=2,
                     markersize=8, label=series, color=mode_color[mode])

    plt.xlabel('Message Size')
    plt.ylabel(f'Latency {metric.upper()} (us)')
    plt.title(title or f'Latency ({metric}) Compare by -J (+ Local PCIe)')
    plt.grid(True, linestyle='--', alpha=0.6)
    plt.legend(title='Series')
    plt.xticks(xtick_pos, xtick_labels, rotation=45)
    plt.xlim(-0.3, len(all_bytes) - 0.7)
    plt.ylim(bottom=0)
    plt.tight_layout()

    os.makedirs(os.path.dirname(outfile) or '.', exist_ok=True)
    plt.savefig(outfile, dpi=300)
    plt.close()
    print(f"Saved: {outfile}")


def resolve_runs(args):
    if args.run_a and args.run_b:
        return os.path.normpath(args.run_a), os.path.normpath(args.run_b)
    if len(args.dirs) == 2:
        return os.path.normpath(args.dirs[0]), os.path.normpath(args.dirs[1])
    print("需要指定两个 run 目录，例如:")
    print("  ./plot_lat_compare_J.py runs/run_017 runs/run_018")
    print("  ./plot_lat_compare_J.py --run-a runs/run_017 --run-b runs/run_018")
    sys.exit(2)


def main():
    parser = argparse.ArgumentParser(
        description='Compare latency of two runs/run_* (linear + evenly spaced x; labeled by -J)'
    )
    parser.add_argument('dirs', nargs='*', help='two run dirs')
    parser.add_argument('--run-a', help='first run dir')
    parser.add_argument('--run-b', help='second run dir')
    parser.add_argument('-o', '--output', default='plots/compare_J_lat',
                        help='output dir (default: plots/compare_J_lat)')
    parser.add_argument('-t', '--type', choices=['server', 'client'], default='server')
    parser.add_argument(
        '-m', '--metric',
        choices=['avg', 'min', 'max', 'median', '99', '99.9', '99.99', '99.999'],
        default='avg',
        help='Latency metric (default: avg)',
    )
    parser.add_argument('-v', '--verbose', action='store_true')
    parser.add_argument('--print-only', action='store_true')
    parser.add_argument('--clean', action='store_true')
    parser.add_argument('--no-ref', action='store_true',
                        help='不叠加 Local PCIe 参考线')
    parser.add_argument('--title', default=None)
    args = parser.parse_args()

    run_a, run_b = resolve_runs(args)
    for d in (run_a, run_b):
        if not os.path.isdir(d):
            print(f"Error: not a directory: {d}")
            sys.exit(1)

    tag_a = os.path.basename(run_a)
    tag_b = os.path.basename(run_b)
    print(f"run A: {run_a}")
    print(f"run B: {run_b}")
    print(f"metric: {args.metric}")
    print("scale: linear, x evenly spaced by size index")

    df_a = collect_data(run_a, args.type, args.metric, run_tag=tag_a, verbose=args.verbose)
    df_b = collect_data(run_b, args.type, args.metric, run_tag=tag_b, verbose=args.verbose)

    frames = [x for x in (df_a, df_b) if not x.empty]
    if not frames:
        print("ERROR: 两个 run 都没有解析到 lat 数据。加 -v 看路径。")
        sys.exit(1)

    df = pd.concat(frames, ignore_index=True)
    if not args.no_ref:
        df = pd.concat(
            [df, ref_lat_dataframe(LOCAL_PCIE_MODE_NAME, LOCAL_PCIE_LAT_US)],
            ignore_index=True,
        )

    for tag, sub in df.groupby('run'):
        if tag == 'ref':
            continue
        js = sorted(set(int(x) for x in sub['jettys'].tolist() if x >= 0))
        devs = sorted(set(d for d in sub['dev'].tolist() if d))
        print(f"[{tag}] modes={sorted(set(sub['mode']))} jettys={js} devs={devs}")

    print_data(df)

    if args.print_only:
        return

    out_dir = args.output
    if args.clean and os.path.isdir(out_dir):
        print(f"Removing old: {out_dir}")
        shutil.rmtree(out_dir)
    os.makedirs(out_dir, exist_ok=True)

    dev = pick_output_dev(df[df['run'] != 'ref'] if 'run' in df.columns else df)
    metric = args.metric
    if dev:
        png_name = f"lat_{safe_filename(dev)}_{metric}.png"
        csv_name = f"lat_{safe_filename(dev)}_{metric}.csv"
    else:
        print("WARNING: 未从 log 解析到 -d，回退默认文件名")
        png_name = f'lat_compare_J_{metric}.png'
        csv_name = f'lat_compare_J_{metric}.csv'

    outfile = os.path.join(out_dir, png_name)
    title = args.title or (
        f"Latency ({metric}) Compare: {tag_a} vs {tag_b}"
        + (f" ({dev})" if dev else "")
    )
    plot_combined(df, outfile, metric=metric, title=title)

    csv_path = os.path.join(out_dir, csv_name)
    df.sort_values(['mode', 'jettys', 'bytes']).to_csv(csv_path, index=False)
    print(f"Saved: {csv_path}")


if __name__ == '__main__':
    main()
