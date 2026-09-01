#!/usr/bin/env python3
# -*- coding: utf-8 -*-

"""
画单个 runs/run_* 下各 mode 的 BW 曲线

纵轴单位: GB/s（log 中 BW average[MB/sec] / 1024）
Local PCIe: 固定 16 GB/s 水平参考线
输出: run_025.png / run_025.csv
自动探测中文字体，避免图例中文乱码；Droid Sans Fallback 缺 ASCII，不当首选。

用法:
  ./plot_bw_one_run.py 025
  ./plot_bw_one_run.py 25 -o plots/one_run --clean
  ./plot_bw_one_run.py 25 --no-ref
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

LOCAL_PCIE_MODE_NAME = 'PCIe理论带宽'
LOCAL_PCIE_BW_GBPS = 16.0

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

    首选：同时含中文 + ASCII 的字体（文泉驿 / Noto）
    否则：DejaVu Sans（1K）+ Droid Sans Fallback（中文回退）
    """
    complete = []   # (name, path) 中英都有
    cjk_only = []   # (name, path) 仅中文（如 Droid Sans Fallback）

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
    # 文泉驿 / Noto 排前面，Droid 不当首选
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
    print(
        f"matplotlib font: {latin} + {extra}  "
        f"(未找到含 ASCII 的中文字体，用回退链)"
    )
    if not cjk_only:
        print(
            "WARNING: 系统里没有中文字体文件。\n"
            "  yum 走代理失败时不要死磕仓库，把 wqy-microhei.ttc 放到脚本旁 fonts/ 即可。\n"
            "  或: sudo yum install -y wqy-microhei-fonts --setopt=proxy=\n"
            "  然后: rm -rf ~/.cache/matplotlib"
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
                'series': mode,  # 目录 mode 名原样使用，不带 J=N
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
    print("\n===== BW by Mode (GB/s) =====")
    for series in sorted(df['series'].unique()):
        sub = df[df['series'] == series].sort_values('bytes')
        labels = [human_readable_size(b) for b in sub['bytes'].tolist()]
        print(f"\nMode: {series}  (run={sub['run'].iloc[0]})")
        print(f"  bytes: {sub['bytes'].tolist()}  (labels: {labels})")
        print(f"  BW avg (GB/s): {[round(v, 4) for v in sub['bw_avg'].tolist()]}")
    print()


def plot_combined(df, outfile, title=None, show_ref=True, local_pcie_gbps=LOCAL_PCIE_BW_GBPS):
    if df.empty:
        print("No data to plot.")
        return

    series_list = sorted(df['series'].unique())

    plt.figure(figsize=(12, 7))
    markers = ['o', 's', '^', 'D', 'v', 'p', '*', 'h']
    colors = plt.cm.tab10.colors

    all_bytes = sorted(df['bytes'].unique())
    xtick_labels = [human_readable_size(b) for b in all_bytes]

    for i, series in enumerate(series_list):
        sub = df[df['series'] == series].sort_values('bytes')
        plt.plot(
            sub['bytes'].values,
            sub['bw_avg'].values,
            marker=markers[i % len(markers)],
            linestyle='-',
            linewidth=2,
            markersize=8,
            label=series,
            color=colors[i % len(colors)],
        )

    if show_ref:
        plt.axhline(
            y=local_pcie_gbps,
            color='#2a9d8f',
            linestyle='-.',
            linewidth=2.5,
            label=f'{LOCAL_PCIE_MODE_NAME} ({local_pcie_gbps:g} GB/s)',
            zorder=5,
        )

    plt.xlabel('Message Size')
    plt.ylabel('BW average (GB/s)')
    plt.title(title or 'BW by Mode (+ Local PCIe)')
    plt.grid(True, linestyle='--', alpha=0.6)
    plt.legend(title='Mode')
    plt.xscale('log')
    if all_bytes:
        plt.xticks(all_bytes, xtick_labels, rotation=45)
    plt.ylim(bottom=0)
    plt.tight_layout()

    os.makedirs(os.path.dirname(outfile) or '.', exist_ok=True)
    plt.savefig(outfile, dpi=300)
    plt.close()
    print(f"Saved: {outfile}")


def main():
    script_dir = os.path.dirname(os.path.abspath(__file__))
    default_runs_dir = os.path.join(script_dir, 'runs')

    parser = argparse.ArgumentParser(
        description='Plot BW modes of one run (GB/s; no J=N suffix)'
    )
    parser.add_argument('run_id', help='run id, e.g. 025 or 25')
    parser.add_argument('--runs-dir', default=default_runs_dir,
                        help=f'runs 根目录 (default: {default_runs_dir})')
    parser.add_argument('-o', '--output', default='plots/one_run',
                        help='output dir (default: plots/one_run)')
    parser.add_argument('-t', '--type', choices=['server', 'client'], default='server')
    parser.add_argument('-v', '--verbose', action='store_true')
    parser.add_argument('--print-only', action='store_true')
    parser.add_argument('--clean', action='store_true')
    parser.add_argument('--no-ref', action='store_true',
                        help='不叠加 Local PCIe 参考线')
    parser.add_argument('--ref-gbps', type=float, default=LOCAL_PCIE_BW_GBPS,
                        help=f'Local PCIe 参考带宽 GB/s (default: {LOCAL_PCIE_BW_GBPS})')
    parser.add_argument('--title', default=None)
    args = parser.parse_args()

    setup_chinese_font()

    _, tag = parse_run_id(args.run_id)
    run_dir = resolve_run_dir(args.runs_dir, tag)

    if not os.path.isdir(run_dir):
        print(f"Error: not a directory: {run_dir}")
        sys.exit(1)

    print(f"run: {run_dir}")

    df = collect_data(run_dir, args.type, run_tag=tag, verbose=args.verbose)
    if df.empty:
        print("ERROR: 没有解析到 BW。加 -v 看路径。")
        sys.exit(1)

    modes = sorted(set(df['mode'].tolist()))
    devs = sorted(set(d for d in df['dev'].tolist() if d))
    print(f"[{tag}] modes={modes} devs={devs}")

    print_data(df)

    if args.print_only:
        return

    out_dir = args.output
    if args.clean and os.path.isdir(out_dir):
        print(f"Removing old: {out_dir}")
        shutil.rmtree(out_dir)
    os.makedirs(out_dir, exist_ok=True)

    outfile = os.path.join(out_dir, f"{tag}.png")
    title = args.title or f"BW Modes: {tag}"
    plot_combined(
        df,
        outfile,
        title=title,
        show_ref=not args.no_ref,
        local_pcie_gbps=args.ref_gbps,
    )

    csv_path = os.path.join(out_dir, f"{tag}.csv")
    df.sort_values(['mode', 'bytes']).to_csv(csv_path, index=False)
    print(f"Saved: {csv_path}")


if __name__ == '__main__':
    main()
