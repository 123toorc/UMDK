#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""
画单个或多个 runs/run_* 下各 mode 的 BW 曲线（可叠加比较）

纵轴单位: GB/s（log 中 BW average[MB/sec] / 1024）
默认绘制 PCIe 3.0 (16 GB/s) 和 PCIe 4.0 (32 GB/s) 理论带宽参考线（可用 --no-ref 关闭）
输出: run_xxx.png / combined.png 及对应 CSV
自动探测中文字体，避免图例中文乱码；Droid Sans Fallback 缺 ASCII，不当首选。
图例固定在绘图区上方左侧，避免挡住顶部的 PCIe 4.0 参考线。

用法:
  ./plot_bw_one_run.py 025
  ./plot_bw_one_run.py 025 026 027 -o plots/compare
  ./plot_bw_one_run.py 25 26 --no-ref --clean
"""

import os
import re
import sys
import shutil
import argparse
import itertools
import pandas as pd
import matplotlib
matplotlib.use('Agg')
import matplotlib.pyplot as plt
from matplotlib import font_manager

# PCIe 理论带宽常量
PCIE30_NAME = 'PCIe 3.0 x16 理论带宽'
PCIE30_BW = 16.0
PCIE40_NAME = 'PCIe 4.0 x16 理论带宽'
PCIE40_BW = 32.0

DEV_FLAG_RE = re.compile(r'(?:-d|--dev)\s+(\S+)')
DEV_BANNER_RE = re.compile(r'Device name\s*:\s*(\S+)', re.IGNORECASE)

# 文件名关键字：系统里实际 family name 经常和「Noto Sans CJK SC」对不上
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
    """脚本旁 fonts/ 优先，yum 装不上时把 ttc 丢进这里即可。"""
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
    """返回 (family_name, has_latin, has_cjk) ；失败则 None。"""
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
    """
    扫描 /usr/share/fonts 等目录，把 CJK ttf/ttc 注册进 matplotlib，
    不依赖 family 名必须等于 'Noto Sans CJK SC'。
    """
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
    if not cjk_only:
        print(
            "WARNING: 系统里没有中文字体文件。"
            "把 wqy-microhei.ttc 放到脚本旁 fonts/ 即可。"
        )
    return stack[0]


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
    tag = f"run_{n:03d}"
    return n, tag


def resolve_run_dir(runs_dir, run_tag):
    return os.path.normpath(os.path.join(runs_dir, run_tag))


def mbps_to_gbps(mbps):
    return float(mbps) / 1024.0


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


def parse_bw_from_log(filepath, verbose=False):
    try:
        with open(filepath, 'r', encoding='utf-8', errors='ignore') as f:
            lines = f.readlines()
    except Exception as e:
        if verbose:
            print(f"  [ERROR] read {filepath}: {e}")
        return None

    dev = parse_dev_from_log(lines)

    for line in reversed(lines):
        stripped = line.lstrip()
        if not stripped or not stripped[0].isdigit():
            continue
        parts = stripped.split()
        if len(parts) < 5:
            continue
        try:
            bytes_val = int(parts[0])
            bw_mbps = float(parts[3])
            return {
                'bytes': bytes_val,
                'bw_avg': mbps_to_gbps(bw_mbps),
                'dev': dev,
            }
        except ValueError:
            continue
    return None


def collect_data(run_dir, result_type='server', run_tag=None, verbose=False):
    data = []
    if run_tag is None:
        run_tag = os.path.basename(os.path.normpath(run_dir))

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

        if test_type != 'bw':
            continue

        for fname in filenames:
            if not fname.endswith('.log'):
                continue
            filepath = os.path.join(dirpath, fname)
            if verbose:
                print(f"  Processing: {filepath}")
            result = parse_bw_from_log(filepath, verbose)
            if not result:
                if verbose:
                    print(f"  No data in {filepath}")
                continue

            data.append({
                'series': mode,
                'mode': mode,
                'bytes': result['bytes'],
                'bw_avg': result['bw_avg'],
                'run': run_tag,
                'dev': result['dev'],
                'log': filepath,
            })
    return pd.DataFrame(data)


def print_data(df):
    if df.empty:
        print("No data to print.")
        return
    print("\n===== BW by Run and Mode (GB/s) =====")
    for run in sorted(df['run'].unique()):
        sub_run = df[df['run'] == run]
        print(f"\nRun: {run}")
        for mode in sorted(sub_run['series'].unique()):
            sub = sub_run[sub_run['series'] == mode].sort_values('bytes')
            labels = [human_readable_size(b) for b in sub['bytes'].tolist()]
            print(f"  Mode: {mode}")
            print(f"    bytes: {sub['bytes'].tolist()}  (labels: {labels})")
            print(f"    BW avg (GB/s): {[round(v, 4) for v in sub['bw_avg'].tolist()]}")
    print()


def plot_combined(df, outfile, title=None, show_ref=True):
    if df.empty:
        print("No data to plot.")
        return

    runs = sorted(df['run'].unique())
    modes = sorted(df['series'].unique())

    cmap = plt.cm.tab10
    if len(runs) > 10:
        cmap = plt.cm.tab20
    colors = [cmap(i % cmap.N) for i in range(len(runs))]
    color_map = {run: colors[i] for i, run in enumerate(runs)}

    linestyles = ['-', '--', '-.', ':']
    markers = ['o', 's', '^', 'D', 'v', 'p', '*', 'h']
    style_cycle = itertools.cycle([(ls, mk) for ls in linestyles for mk in markers])
    style_map = {mode: next(style_cycle) for mode in modes}

    plt.figure(figsize=(12, 8))
    multi_run = len(runs) > 1

    for run in runs:
        for mode in modes:
            sub = df[(df['run'] == run) & (df['series'] == mode)].sort_values('bytes')
            if sub.empty:
                continue
            linestyle, marker = style_map[mode]
            label = mode if not multi_run else f"{mode} ({run})"
            plt.plot(
                sub['bytes'].values,
                sub['bw_avg'].values,
                marker=marker,
                linestyle=linestyle,
                linewidth=2,
                markersize=8,
                label=label,
                color=color_map[run],
            )

    if show_ref:
        plt.axhline(
            y=PCIE30_BW,
            color='blue',
            linestyle='--',
            linewidth=2,
            label=f'{PCIE30_NAME} ({PCIE30_BW} GB/s)',
            zorder=5,
        )
        plt.axhline(
            y=PCIE40_BW,
            color='red',
            linestyle='--',
            linewidth=2,
            label=f'{PCIE40_NAME} ({PCIE40_BW} GB/s)',
            zorder=5,
        )

    plt.xlabel('Message Size')
    plt.ylabel('BW average (GB/s)')
    plt.grid(True, linestyle='--', alpha=0.6)
    plt.xscale('log')
    all_bytes = sorted(df['bytes'].unique())
    xtick_labels = [human_readable_size(b) for b in all_bytes]
    if all_bytes:
        plt.xticks(all_bytes, xtick_labels, rotation=45)
    y_top = float(df['bw_avg'].max())
    if show_ref:
        y_top = max(y_top, PCIE40_BW)
    plt.ylim(bottom=0, top=y_top * 1.05 if y_top > 0 else 1)

    # 标题 + 图例都放在坐标轴上方，避免挡住顶部的 PCIe 4.0 红线
    ax = plt.gca()
    fig = plt.gcf()
    handles, labels = ax.get_legend_handles_labels()
    fig.suptitle(title or 'BW by Mode (+ PCIe theoretical limits)', y=0.98)
    fig.legend(
        handles,
        labels,
        title='Mode (Run)' if multi_run else 'Mode',
        loc='upper left',
        bbox_to_anchor=(0.08, 0.94),
        bbox_transform=fig.transFigure,
        frameon=True,
        ncol=2 if len(handles) > 5 else 1,
    )
    fig.subplots_adjust(top=0.72, bottom=0.12, left=0.08, right=0.98)

    os.makedirs(os.path.dirname(outfile) or '.', exist_ok=True)
    plt.savefig(outfile, dpi=300)
    plt.close()
    print(f"Saved: {outfile}")


def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    default_runs_dir = os.path.join(script_dir, 'runs')

    parser = argparse.ArgumentParser(
        description='Plot BW modes of one or more runs (GB/s; no J=N suffix)'
    )
    parser.add_argument('run_ids', nargs='+', help='run ids, e.g. 025 or 025 026 027')
    parser.add_argument('--runs-dir', default=default_runs_dir,
                        help=f'runs 根目录 (default: {default_runs_dir})')
    parser.add_argument('-o', '--output', default='plots/one_run',
                        help='output dir (default: plots/one_run)')
    parser.add_argument('-t', '--type', choices=['server', 'client'], default='server')
    parser.add_argument('-v', '--verbose', action='store_true')
    parser.add_argument('--print-only', action='store_true')
    parser.add_argument('--clean', action='store_true')
    parser.add_argument('--no-ref', action='store_true',
                        help='不叠加 PCIe 3.0/4.0 理论带宽参考线')
    parser.add_argument('--title', default=None)
    args = parser.parse_args()

    setup_chinese_font()

    tags = []
    for rid in args.run_ids:
        _, tag = parse_run_id(rid)
        tags.append(tag)

    all_dfs = []
    for tag in tags:
        run_dir = resolve_run_dir(args.runs_dir, tag)
        if not os.path.isdir(run_dir):
            print(f"Warning: directory not found: {run_dir}, skipping")
            continue
        print(f"Processing: {run_dir}")
        df = collect_data(run_dir, args.type, run_tag=tag, verbose=args.verbose)
        if not df.empty:
            all_dfs.append(df)
        else:
            print(f"Warning: no data parsed from {run_dir}")

    if not all_dfs:
        print("ERROR: No data collected from any run. Check paths with -v.")
        sys.exit(1)

    df = pd.concat(all_dfs, ignore_index=True)

    print_data(df)

    if args.print_only:
        return

    out_dir = args.output
    if args.clean and os.path.isdir(out_dir):
        print(f"Removing old: {out_dir}")
        shutil.rmtree(out_dir)
    os.makedirs(out_dir, exist_ok=True)

    if len(tags) == 1:
        outfile = os.path.join(out_dir, f"{tags[0]}.png")
        csv_path = os.path.join(out_dir, f"{tags[0]}.csv")
        title = args.title or f"BW Modes: {tags[0]}"
    else:
        outfile = os.path.join(out_dir, "combined.png")
        csv_path = os.path.join(out_dir, "combined.csv")
        title = args.title or f"BW Modes: {', '.join(tags)}"

    plot_combined(
        df,
        outfile,
        title=title,
        show_ref=not args.no_ref,
    )

    df.sort_values(['run', 'mode', 'bytes']).to_csv(csv_path, index=False)
    print(f"Saved: {csv_path}")


if __name__ == '__main__':
    main()
