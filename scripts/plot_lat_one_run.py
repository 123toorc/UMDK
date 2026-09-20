#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""
画一个或多个 runs/run_* 下各 mode 的延迟曲线（叠到同一张图）

- 输入一个或多个 run 编号 000-999（如 025、030 031），自动映射到 runs/run_025
- 单 run 图例为 mode 名；多 run 图例为 "mode (run_030)"，参考线不加后缀
- 输出命名: run_025_avg.png 或 run_030_031_avg.png
- 点上不标注数值
- 识别两种 lat 日志:
    迭代: bytes iters t_min t_max t_median t_avg t_stdev 99% ...
    时长(-D): bytes iters t_avg pps  （仅 t_avg，对应 -m avg；iters 常为 0）
- 线性坐标；横坐标按 size 点位等距（标签仍为 1K/2K/...）
- 目录有啥 mode 就画啥（不跳过 Local PCIe）
- 自动找 server_results / client_results / 扁平目录下的 .log
  某个 run 没数据会跳过，不中断其它 run
- 某个 run 缺目录或没数据会跳过，不中断其它 run
- 可选叠加参考线: Local PCIe（gdr_copy_to_mapping）；若任一目录已有同名则不再重复加
- 自动探测中文字体，避免图例中文乱码

用法:
  ./plot_lat_one_run.py 025
  ./plot_lat_one_run.py 030 031
  ./plot_lat_one_run.py 25 -m avg -o plots/one_run_lat --clean
  ./plot_lat_one_run.py 030 031 --no-ref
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
from matplotlib import font_manager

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

LOCAL_PCIE_MODE_NAME = '本地PCIe'
REF_MODE_NAMES = (LOCAL_PCIE_MODE_NAME,)
REF_STYLE = {
    LOCAL_PCIE_MODE_NAME: dict(
        color='#2a9d8f', marker='+', linestyle='-.',
        linewidth=2.5, markersize=9,
    ),
}

# gdr_copy_to_mapping Avg.Time(us) — 新测数据
LOCAL_PCIE_LAT_US = {
    1024: 0.2698,
    2048: 0.2990,
    4096: 0.4693,
    8192: 0.7547,
    16384: 1.5029,
    32768: 3.0080,
    65536: 6.0161,
    131072: 12.0388,
    262144: 24.0800,
    524288: 48.1567,
    1048576: 96.3194,
}

DEV_FLAG_RE = re.compile(r'(?:-d|--dev)\s+(\S+)')
DEV_BANNER_RE = re.compile(r'Device name\s*:\s*(\S+)', re.IGNORECASE)

_SKIP_PATH_PARTS = {
    '.', 'server_results', 'client_results',
    'lat', 'bw', 'write_lat', 'write_bw', 'lat_gpu', 'bw_gpu',
    'read_lat', 'read_bw', 'send_lat', 'send_bw',
    'write_lat_gpu', 'read_lat_gpu', 'write_bw_gpu', 'read_bw_gpu',
}
_BW_PATH_PARTS = {'bw', 'write_bw', 'bw_gpu', 'read_bw', 'send_bw', 'write_bw_gpu', 'read_bw_gpu'}
_LOG_EXTS = ('.log', '.txt', '.out')


def setup_chinese_font():
    """优先选用系统里可用的中文字体，避免图例乱码。"""
    candidates = [
        'Noto Sans CJK SC',
        'Noto Sans CJK JP',
        'Source Han Sans SC',
        'WenQuanYi Micro Hei',
        'WenQuanYi Zen Hei',
        'SimHei',
        'Microsoft YaHei',
        'PingFang SC',
        'Arial Unicode MS',
        'Droid Sans Fallback',
    ]
    available = {f.name for f in font_manager.fontManager.ttflist}
    for name in candidates:
        if name in available:
            plt.rcParams['font.sans-serif'] = [name] + list(
                plt.rcParams.get('font.sans-serif', [])
            )
            plt.rcParams['axes.unicode_minus'] = False
            print(f"matplotlib font: {name}")
            return name

    print(
        "WARNING: 未找到中文字体，图例中文可能乱码。"
        "可安装: yum install -y wqy-microhei-fonts  或  apt install -y fonts-noto-cjk"
    )
    return None


def human_readable_size(bytes_val):
    if bytes_val >= 1048576:
        return f"{bytes_val // 1048576}M"
    elif bytes_val >= 1024:
        return f"{bytes_val // 1024}K"
    else:
        return str(bytes_val)


def parse_run_id(s):
    """接受 025 / 25，返回 (id_int, 'run_025')；范围 000-999。"""
    if not re.fullmatch(r'\d{1,3}', str(s)):
        raise argparse.ArgumentTypeError(f"run id 必须是 0-999 的数字，收到: {s!r}")
    n = int(s)
    if n < 0 or n > 999:
        raise argparse.ArgumentTypeError(f"run id 超出范围 000-999: {s!r}")
    return n, f"run_{n:03d}"


def resolve_run_dir(runs_dir, run_tag):
    return os.path.normpath(os.path.join(runs_dir, run_tag))


def combined_run_stem(tags):
    """['run_030', 'run_031'] -> 'run_030_031'"""
    return 'run_' + '_'.join(t.split('_', 1)[1] for t in tags)


def unique_parsed_ids(parsed_ids):
    tags = []
    out = []
    for item in parsed_ids:
        tag = item[1]
        if tag in tags:
            continue
        tags.append(tag)
        out.append(item)
    return out


def assign_series_names(df, multi_run):
    """单 run 用 mode；多 run 用 'mode (run_030)'，参考线保持原名。"""
    if df.empty:
        return df
    df = df.copy()
    if multi_run:
        is_ref = df['run'] == 'ref'
        df.loc[~is_ref, 'series'] = (
            df.loc[~is_ref, 'mode'].astype(str)
            + ' (' + df.loc[~is_ref, 'run'].astype(str) + ')'
        )
        df.loc[is_ref, 'series'] = df.loc[is_ref, 'mode']
    else:
        df['series'] = df['mode']
    return df


def ref_lat_dataframe(name, lat_map):
    return pd.DataFrame([
        {
            'series': name,
            'mode': name,
            'bytes': b,
            'lat_val': us,
            'run': 'ref',
            'dev': None,
        }
        for b, us in sorted(lat_map.items())
    ])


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


def _looks_like_bw_log(lines):
    text = ''.join(lines)
    return ('BW average' in text) or ('BW peak' in text) or ('Bandwidth Test' in text)


def _looks_like_duration_lat(lines):
    text = ''.join(lines)
    return ('t_avg[us]' in text and 'pps' in text) or ('t_avg[usec]' in text and 'pps' in text)


def infer_mode(dirpath, run_dir):
    rel = os.path.relpath(dirpath, run_dir)
    parts = [p for p in rel.split(os.sep) if p not in _SKIP_PATH_PARTS]
    if parts:
        return parts[-1]
    return os.path.basename(os.path.normpath(run_dir))


def _path_is_bw_dir(dirpath):
    parts = set(dirpath.split(os.sep))
    return bool(parts & _BW_PATH_PARTS) and not any(
        p in parts for p in ('lat', 'write_lat', 'read_lat', 'send_lat',
                             'lat_gpu', 'write_lat_gpu', 'read_lat_gpu')
    )


def parse_lat_from_log(filepath, metric='avg', verbose=False):
    try:
        with open(filepath, 'r', encoding='utf-8', errors='ignore') as f:
            lines = f.readlines()
    except Exception as e:
        if verbose:
            print(f"  [ERROR] read {filepath}: {e}")
        return None

    if _looks_like_bw_log(lines):
        if verbose:
            print(f"  skip BW log: {filepath}")
        return None

    dev = parse_dev_from_log(lines)
    idx = LAT_METRIC_MAP.get(metric, 5)
    duration = _looks_like_duration_lat(lines)

    for line in reversed(lines):
        stripped = line.lstrip()
        if not stripped or not stripped[0].isdigit():
            continue
        parts = stripped.split()
        if len(parts) < 4:
            continue
        try:
            bytes_val = int(parts[0])
        except ValueError:
            continue

        # -D 时长模式: bytes  iterations  t_avg[us]  pps  (iters 常为 0)
        if duration or len(parts) == 4:
            if metric != 'avg':
                if verbose:
                    print(f"  [WARN] duration log only has t_avg, skip metric={metric}: {filepath}")
                return None
            try:
                lat_val = float(parts[2])
            except ValueError:
                continue
            return {
                'bytes': bytes_val,
                'lat_val': lat_val,
                'dev': dev,
            }

        # 迭代模式: bytes iters t_min t_max t_median t_avg t_stdev 99 99.9 99.99 99.999
        if len(parts) < 8:
            continue
        use_idx = idx if idx < len(parts) else 5
        if use_idx >= len(parts):
            if verbose:
                print(f"  [WARN] metric index {idx} out of range in {filepath}")
            return None
        try:
            lat_val = float(parts[use_idx])
            return {
                'bytes': bytes_val,
                'lat_val': lat_val,
                'dev': dev,
            }
        except ValueError:
            continue
    return None


def collect_data(run_dir, result_type='server', metric='avg', run_tag=None, verbose=False):
    data = []
    n_logs = 0
    if run_tag is None:
        run_tag = os.path.basename(os.path.normpath(run_dir))

    has_server = os.path.isdir(os.path.join(run_dir, 'server_results'))
    has_client = os.path.isdir(os.path.join(run_dir, 'client_results'))

    for dirpath, _, filenames in os.walk(run_dir):
        if _path_is_bw_dir(dirpath):
            continue

        if result_type == 'server':
            if has_server and 'server_results' not in dirpath.split(os.sep):
                continue
            if (not has_server) and has_client:
                continue
        elif result_type == 'client':
            if has_client and 'client_results' not in dirpath.split(os.sep):
                continue
            if (not has_client) and has_server:
                continue

        mode = infer_mode(dirpath, run_dir)
        for fname in filenames:
            low = fname.lower()
            if not low.endswith(_LOG_EXTS):
                continue
            filepath = os.path.join(dirpath, fname)
            n_logs += 1
            if verbose:
                print(f"  Processing: {filepath}")
            result = parse_lat_from_log(filepath, metric, verbose)
            if not result:
                if verbose:
                    print(f"  No lat data in {filepath}")
                continue

            series_mode = mode
            if mode == run_tag:
                stem = re.sub(r'[_-]?\d+$', '', os.path.splitext(fname)[0])
                if stem:
                    series_mode = stem

            data.append({
                'series': series_mode,
                'mode': series_mode,
                'bytes': result['bytes'],
                'lat_val': result['lat_val'],
                'run': run_tag,
                'dev': result['dev'],
                'log': filepath,
            })

    if not data:
        print(f"  [{run_tag}] scanned {n_logs} log file(s), parsed 0  "
              f"(server_results={has_server} client_results={has_client})")
    elif verbose:
        print(f"  [{run_tag}] scanned {n_logs} log file(s), parsed {len(data)}")
    return pd.DataFrame(data)


def _series_plot_order(df):
    measured = df[df['run'] != 'ref'][['series', 'mode', 'run']].drop_duplicates()
    measured = measured.sort_values(['mode', 'run'], kind='mergesort')
    series_list = measured['series'].tolist()
    present = set(df['series'].unique())
    for ref in REF_MODE_NAMES:
        if ref in present:
            series_list.append(ref)
    return series_list


def print_data(df):
    if df.empty:
        print("No data to print.")
        return
    print("\n===== Latency by Mode =====")
    for series in _series_plot_order(df):
        sub = df[df['series'] == series].sort_values('bytes')
        labels = [human_readable_size(b) for b in sub['bytes'].tolist()]
        print(f"\nMode: {series}  (run={sub['run'].iloc[0]})")
        print(f"  bytes: {sub['bytes'].tolist()}  (labels: {labels})")
        print(f"  Latency (us): {sub['lat_val'].tolist()}")
    print()


def plot_combined(df, outfile, metric='avg', title=None):
    if df.empty:
        print("No data to plot.")
        return

    series_list = _series_plot_order(df)
    n_series = len(series_list)
    fig_h = 7 if n_series <= 10 else min(11, 7 + 0.25 * (n_series - 10))
    plt.figure(figsize=(12, fig_h))
    markers = ['o', 's', '^', 'D', 'v', 'p', '*', 'h']
    colors = plt.cm.tab10.colors

    all_bytes = sorted(df['bytes'].unique())
    size_to_x = {b: i for i, b in enumerate(all_bytes)}
    xtick_pos = list(range(len(all_bytes)))
    xtick_labels = [human_readable_size(b) for b in all_bytes]

    color_i = 0
    for series in series_list:
        sub = df[df['series'] == series].sort_values('bytes')
        x = [size_to_x[b] for b in sub['bytes'].values]
        y = sub['lat_val'].values

        if series in REF_STYLE:
            style = dict(REF_STYLE[series])
            is_ref = (sub['run'] == 'ref').all()
            if not is_ref:
                style['linestyle'] = '-'
                style['marker'] = 's'
                style['linewidth'] = 2
                style['markersize'] = 8
            plt.plot(x, y, label=series, zorder=5, **style)
        else:
            plt.plot(
                x, y,
                marker=markers[color_i % len(markers)],
                linestyle='-',
                linewidth=2,
                markersize=8,
                label=series,
                color=colors[color_i % len(colors)],
            )
            color_i += 1

    plt.xlabel('Message Size')
    plt.ylabel(f'Latency {metric.upper()} (us)')
    plt.title(title or f'Latency ({metric}) by Mode (+ Local PCIe)')
    plt.grid(True, linestyle='--', alpha=0.6)
    legend_ncol = 1 if n_series <= 8 else 2
    plt.legend(title='Mode', ncol=legend_ncol, fontsize=8 if n_series > 8 else 10)
    plt.xticks(xtick_pos, xtick_labels, rotation=45)
    plt.xlim(-0.3, len(all_bytes) - 0.7)
    plt.ylim(bottom=0)
    plt.tight_layout()

    os.makedirs(os.path.dirname(outfile) or '.', exist_ok=True)
    plt.savefig(outfile, dpi=300)
    plt.close()
    print(f"Saved: {outfile}")


def collect_runs(runs_dir, parsed_ids, result_type, metric, verbose):
    frames = []
    tags = []
    missing = []
    empty = []
    for _, tag in unique_parsed_ids(parsed_ids):
        run_dir = resolve_run_dir(runs_dir, tag)
        if not os.path.isdir(run_dir):
            missing.append(run_dir)
            print(f"WARNING: not a directory: {run_dir}，跳过")
            continue
        print(f"run: {run_dir}")
        df = collect_data(
            run_dir, result_type, metric, run_tag=tag, verbose=verbose
        )
        if df.empty and result_type == 'server':
            print(f"  [{tag}] retry client_results")
            df = collect_data(
                run_dir, 'client', metric, run_tag=tag, verbose=verbose
            )
        if df.empty:
            empty.append(tag)
            print(f"WARNING: 没有解析到 lat 数据: {tag}。加 -v 看路径。跳过")
            continue
        frames.append(df)
        tags.append(tag)

    if not frames:
        print("ERROR: 所有 run 都没有解析到 lat 数据。")
        if missing:
            print("  缺目录:", missing)
        if empty:
            print("  有目录但无 lat:", empty)
        sys.exit(1)

    return tags, pd.concat(frames, ignore_index=True)


def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    default_runs_dir = os.path.join(script_dir, 'runs')

    parser = argparse.ArgumentParser(
        description='Plot latency modes of one or more runs on one figure'
    )
    parser.add_argument(
        'run_id', nargs='+', type=parse_run_id,
        help='one or more run ids, e.g. 025  or  030 031',
    )
    parser.add_argument('--runs-dir', default=default_runs_dir,
                        help=f'runs 根目录 (default: {default_runs_dir})')
    parser.add_argument('-o', '--output', default='plots/one_run_lat',
                        help='output dir (default: plots/one_run_lat)')
    parser.add_argument('-t', '--type', choices=['server', 'client'], default='server',
                        help='优先读 server_results；没有数据会自动再试 client_results')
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

    setup_chinese_font()

    print(f"metric: {args.metric}")
    print("scale: linear, x evenly spaced by size index")

    tags, df = collect_runs(
        args.runs_dir, args.run_id, args.type, args.metric, args.verbose
    )
    multi_run = len(tags) > 1

    if not args.no_ref and LOCAL_PCIE_MODE_NAME not in set(df['mode'].tolist()):
        df = pd.concat(
            [df, ref_lat_dataframe(LOCAL_PCIE_MODE_NAME, LOCAL_PCIE_LAT_US)],
            ignore_index=True,
        )

    df = assign_series_names(df, multi_run)

    modes = sorted(set(df['mode'].tolist()))
    devs = sorted(set(d for d in df['dev'].tolist() if d))
    print(f"[{'+'.join(tags)}] modes={modes} devs={devs}")

    print_data(df)

    if args.print_only:
        return

    out_dir = args.output
    if args.clean and os.path.isdir(out_dir):
        print(f"Removing old: {out_dir}")
        shutil.rmtree(out_dir)
    os.makedirs(out_dir, exist_ok=True)

    metric = args.metric
    stem = combined_run_stem(tags)
    outfile = os.path.join(out_dir, f"{stem}_{metric}.png")
    title = args.title or f"Latency ({metric}) Modes: {' + '.join(tags)}"
    plot_combined(df, outfile, metric=metric, title=title)

    csv_path = os.path.join(out_dir, f"{stem}_{metric}.csv")
    df.sort_values(['run', 'mode', 'bytes']).to_csv(csv_path, index=False)
    print(f"Saved: {csv_path}")


if __name__ == '__main__':
    main()
