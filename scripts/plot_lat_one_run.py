#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""
画一个或多个 runs/run_* 下各 mode 的延迟曲线（可叠到同一张图）

- 输入一个或多个 run 编号 000-999（如 025、001 002），自动映射到 runs/run_025
- 图例/线条名为 mode 目录名（例如 H2H），不加 (run_001) 后缀
- 输出命名: run_025_avg.png 或 run_001_002_avg.png
- 点上不标注数值
- 识别两种 lat 日志:
    迭代: bytes iters t_min t_max t_median t_avg t_stdev 99% ...
    时长(-D): bytes iters t_avg pps  （仅 t_avg，对应 -m avg）
- 线性坐标；横坐标按 size 点位等距（标签仍为 1K/2K/...）
- 目录有啥 mode 就画啥（不跳过 Local PCIe）
- 自动找 server_results / client_results / 扁平目录下的 .log
  某个 run 没数据会跳过，不中断其它 run
- 默认叠加参考线:
    PCIe 3.0
    PCIe 4.0
  若任一目录已有同名则不再重复加
- 自动探测中文字体（扫 /usr/share/fonts 与脚本旁 fonts/）

用法:
  ./plot_lat_one_run.py 025
  ./plot_lat_one_run.py 001 002
  ./plot_lat_one_run.py 25 -m avg -o plots/one_run_lat --clean
  ./plot_lat_one_run.py 25 --no-ref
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

CUMEMCPY_H2D_P3_MODE_NAME = 'PCIe 3.0'
CUMEMCPY_H2D_P4_MODE_NAME = 'PCIe 4.0'

# CUDA H2D copy-engine（DMA）Avg.Time(us) — PCIe 3.0 x16
CUMEMCPY_H2D_P3_LAT_US = {
    1024: 8.5275,
    2048: 8.8864,
    4096: 9.3994,
    8192: 10.5880,
    16384: 12.8550,
    32768: 12.0922,
    65536: 14.6832,
    131072: 19.7686,
    262144: 29.9281,
    524288: 50.5577,
    1048576: 92.3722,
}

# CUDA H2D copy-engine（DMA）Avg.Time(us) — PCIe 4.0 x16
CUMEMCPY_H2D_P4_LAT_US = {
    1024: 5.2110,
    2048: 5.3149,
    4096: 5.4537,
    8192: 5.7098,
    16384: 6.3855,
    32768: 6.8132,
    65536: 7.9857,
    131072: 10.4875,
    262144: 15.7413,
    524288: 26.2334,
    1048576: 46.8114,
}


REF_SERIES = (
    (CUMEMCPY_H2D_P3_MODE_NAME, CUMEMCPY_H2D_P3_LAT_US),
    (CUMEMCPY_H2D_P4_MODE_NAME, CUMEMCPY_H2D_P4_LAT_US),
)
REF_MODE_NAMES = tuple(name for name, _ in REF_SERIES)

REF_STYLE = {
    CUMEMCPY_H2D_P3_MODE_NAME: dict(
        color='#f4a261', marker='x', linestyle='--', linewidth=2.5, markersize=8,
    ),
    CUMEMCPY_H2D_P4_MODE_NAME: dict(
        color='#e76f51', marker='x', linestyle='--', linewidth=2.5, markersize=8,
    ),
}

DEV_FLAG_RE = re.compile(r'(?:-d|--dev)\s+(\S+)')
DEV_BANNER_RE = re.compile(r'Device name\s*:\s*(\S+)', re.IGNORECASE)

_SKIP_PATH_PARTS = {
    '.', 'server_results', 'client_results',
    'lat', 'bw', 'write_lat', 'write_bw', 'lat_gpu', 'bw_gpu',
}
_BW_PATH_PARTS = {'bw', 'write_bw', 'bw_gpu'}
_LOG_EXTS = ('.log', '.txt', '.out')

_CJK_FILE_KEYS = (
    'wqy', 'microhei', 'zenhei', 'noto', 'cjk', 'sourcehan', 'source-han',
    'simhei', 'simsun', 'uming', 'ukai', 'droid', 'fallback', 'firefly',
    'arphic', 'wenquanyi',
)
_FONT_ROOTS = (
    '/usr/share/fonts',
    '/usr/local/share/fonts',
    os.path.expanduser('~/.fonts'),
    os.path.expanduser('~/.local/share/fonts'),
)
_FONT_EXTS = ('.ttf', '.ttc', '.otf', '.otc')
_FONTS_LATIN = (
    'DejaVu Sans',
    'Liberation Sans',
    'FreeSans',
    'Nimbus Sans',
)


def _font_search_roots():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    return (
        os.path.join(script_dir, 'fonts'),
        os.path.join(os.getcwd(), 'fonts'),
    ) + _FONT_ROOTS


def _iter_system_font_files():
    for root in _font_search_roots():
        if not os.path.isdir(root):
            continue
        for dirpath, _, files in os.walk(root):
            for fn in files:
                if fn.lower().endswith(_FONT_EXTS):
                    yield os.path.join(dirpath, fn)


def _looks_cjk_path(path):
    low = path.lower()
    return any(k in low for k in _CJK_FILE_KEYS)


def _probe_font_file(path):
    try:
        ft = font_manager.get_font(path)
        name = ft.family_name
        has_latin = (
            ft.get_char_index(ord('1')) != 0
            and ft.get_char_index(ord('K')) != 0
        )
        has_cjk = ft.get_char_index(ord('中')) != 0
        return name, has_latin, has_cjk
    except Exception:
        return None


def _register_font_file(path):
    try:
        font_manager.fontManager.addfont(path)
    except Exception:
        pass


def _latin_from_ttflist():
    names = {f.name for f in font_manager.fontManager.ttflist}
    for n in _FONTS_LATIN:
        if n in names:
            return n
    return 'DejaVu Sans'


def setup_chinese_font():
    complete = []
    cjk_only = []
    for path in _iter_system_font_files():
        if not _looks_cjk_path(path):
            continue
        probed = _probe_font_file(path)
        if not probed:
            continue
        name, has_latin, has_cjk = probed
        if not has_cjk:
            continue
        _register_font_file(path)
        if has_latin:
            complete.append((name, path))
        else:
            cjk_only.append((name, path))

    latin = _latin_from_ttflist()
    complete.sort(key=lambda x: (0 if 'wenquanyi' in x[0].lower()
                                 or 'noto' in x[0].lower()
                                 or 'micro hei' in x[0].lower()
                                 else 1, x[0].lower()))

    stack = []
    chosen = None
    if complete:
        chosen = complete[0][0]
        stack.append(chosen)
    if latin not in stack:
        stack.append(latin)
    if cjk_only:
        droid_name = cjk_only[0][0]
        if droid_name not in stack:
            stack.append(droid_name)

    plt.rcParams['font.family'] = 'sans-serif'
    plt.rcParams['font.sans-serif'] = stack
    plt.rcParams['axes.unicode_minus'] = False

    n_cjk = len(complete) + len(cjk_only)
    print(f"matplotlib CJK files registered: {n_cjk}")
    if chosen:
        print(f"matplotlib font: {chosen}  (fallback: {', '.join(stack[1:])})")
        return chosen
    extra = stack[1] if len(stack) > 1 else 'none'
    print(f"matplotlib font: {latin} + {extra}")
    return stack[0]


def human_readable_size(bytes_val):
    if bytes_val >= 1048576:
        return f"{bytes_val // 1048576}M"
    elif bytes_val >= 1024:
        return f"{bytes_val // 1024}K"
    else:
        return str(bytes_val)


def parse_run_id(s):
    if not re.fullmatch(r'\d{1,3}', str(s)):
        raise argparse.ArgumentTypeError(f"run id 必须是 0-999 的数字，收到: {s!r}")
    n = int(s)
    if n < 0 or n > 999:
        raise argparse.ArgumentTypeError(f"run id 超出范围 000-999: {s!r}")
    return n, f"run_{n:03d}"


def resolve_run_dir(runs_dir, run_tag):
    return os.path.normpath(os.path.join(runs_dir, run_tag))


def combined_run_stem(tags):
    """['run_001', 'run_002'] -> 'run_001_002'"""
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


def assign_series_names(df):
    if df.empty:
        return df
    df = df.copy()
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
    return bool(parts & _BW_PATH_PARTS) and 'lat' not in parts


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

        # -D 时长模式: bytes  iterations  t_avg[us]  pps  (有时 iters 为 0)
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


def _plot_groups(df):
    """Yield (legend_name, sub_df). Measured lines stay split by run; legend is mode only."""
    measured = df[df['run'] != 'ref']
    if not measured.empty:
        keys = measured[['mode', 'run']].drop_duplicates()
        keys = keys.sort_values(['mode', 'run'], kind='mergesort')
        for _, row in keys.iterrows():
            sub = measured[(measured['mode'] == row['mode']) & (measured['run'] == row['run'])]
            yield str(row['mode']), sub
    present = set(df['mode'].unique())
    for ref in REF_MODE_NAMES:
        if ref in present:
            yield ref, df[df['mode'] == ref]


def print_data(df):
    if df.empty:
        print("No data to print.")
        return
    print("\n===== Latency by Mode =====")
    for name, sub in _plot_groups(df):
        sub = sub.sort_values('bytes')
        labels = [human_readable_size(b) for b in sub['bytes'].tolist()]
        print(f"\nMode: {name}")
        print(f"  bytes: {sub['bytes'].tolist()}  (labels: {labels})")
        print(f"  Latency (us): {sub['lat_val'].tolist()}")
    print()


def plot_combined(df, outfile, metric='avg', title=None):
    if df.empty:
        print("No data to plot.")
        return

    groups = list(_plot_groups(df))
    n_series = len(groups)
    fig_h = 7 if n_series <= 10 else min(11, 7 + 0.25 * (n_series - 10))
    plt.figure(figsize=(12, fig_h))
    markers = ['o', 's', '^', 'D', 'v', 'p', '*', 'h']
    colors = plt.cm.tab10.colors

    all_bytes = sorted(df['bytes'].unique())
    size_to_x = {b: i for i, b in enumerate(all_bytes)}
    xtick_pos = list(range(len(all_bytes)))
    xtick_labels = [human_readable_size(b) for b in all_bytes]

    color_i = 0
    for name, sub in groups:
        sub = sub.sort_values('bytes')
        x = [size_to_x[b] for b in sub['bytes'].values]
        y = sub['lat_val'].values

        if name in REF_STYLE:
            style = dict(REF_STYLE[name])
            is_ref = (sub['run'] == 'ref').all()
            if not is_ref:
                style['linestyle'] = '-'
                style['marker'] = style.get('marker', 's')
            plt.plot(x, y, label=name, zorder=5, **style)
        else:
            plt.plot(
                x, y,
                marker=markers[color_i % len(markers)],
                linestyle='-',
                linewidth=2,
                markersize=8,
                label=name,
                color=colors[color_i % len(colors)],
            )
            color_i += 1

    plt.xlabel('Message Size')
    plt.ylabel(f'Latency {metric.upper()} (us)')
    plt.title(title or f'Latency ({metric}) by Mode')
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
            print(f"Error: not a directory: {run_dir}")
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
            print(f"WARNING: 没有解析到 lat 数据: {tag}。加 -v 看扫了哪些文件。")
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
        help='one or more run ids, e.g. 025  or  001 002',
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
                        help='不叠加参考线（PCIe 3.0 / PCIe 4.0）')
    parser.add_argument('--title', default=None)
    args = parser.parse_args()

    setup_chinese_font()

    print(f"metric: {args.metric}")
    print("scale: linear, x evenly spaced by size index")

    tags, df = collect_runs(
        args.runs_dir, args.run_id, args.type, args.metric, args.verbose
    )

    if not args.no_ref:
        existing = set(df['mode'].tolist())
        extra = []
        for name, lat_map in REF_SERIES:
            if name not in existing:
                extra.append(ref_lat_dataframe(name, lat_map))
        if extra:
            df = pd.concat([df] + extra, ignore_index=True)

    df = assign_series_names(df)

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
