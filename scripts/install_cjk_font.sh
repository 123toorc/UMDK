#!/usr/bin/env bash
# 不依赖可用 yum 仓库：把文泉驿微米黑装到用户目录或脚本旁 fonts/
# 用法:
#   ./install_cjk_font.sh
#   ./install_cjk_font.sh /path/to/wqy-microhei.ttc

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DEST_DIR="${DEST_DIR:-$HOME/.local/share/fonts}"
SCRIPT_FONTS="$SCRIPT_DIR/fonts"
mkdir -p "$DEST_DIR" "$SCRIPT_FONTS"

unset_proxy() {
    unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY no_proxy NO_PROXY
    export http_proxy= https_proxy= HTTP_PROXY= HTTPS_PROXY=
}

install_file() {
    local src="$1"
    local base
    base="$(basename "$src")"
    cp -f "$src" "$DEST_DIR/$base"
    cp -f "$src" "$SCRIPT_FONTS/$base"
    echo "installed: $DEST_DIR/$base"
    echo "installed: $SCRIPT_FONTS/$base"
}

if [ "${1:-}" != "" ]; then
    install_file "$1"
    command -v fc-cache >/dev/null && fc-cache -f "$DEST_DIR" || true
    echo "done. 再跑 plot 脚本即可。"
    exit 0
fi

# 1) yum 直连仓库（跳过坏掉的 3128 代理）
if command -v yum >/dev/null 2>&1; then
    echo "try yum without proxy..."
    if unset_proxy; yum install -y wqy-microhei-fonts --setopt=proxy= ; then
        echo "yum install ok"
        exit 0
    fi
    echo "yum still failed, try local/copy/wget..."
fi

# 2) 本机 / 其它节点已经有字体
for p in \
    /usr/share/fonts/truetype/wqy/wqy-microhei.ttc \
    /usr/share/fonts/wqy-microhei/wqy-microhei.ttc \
    /usr/share/fonts/wqy/wqy-microhei.ttc
do
    if [ -f "$p" ]; then
        install_file "$p"
        command -v fc-cache >/dev/null && fc-cache -f "$DEST_DIR" || true
        echo "copied existing $p"
        exit 0
    fi
done

# 3) 直连下载（同样清掉代理）
unset_proxy
URLS=(
    "https://github.com/anthonyfok/fonts-wqy-microhei/raw/master/wqy-microhei.ttc"
    "https://sourceforge.net/projects/wqy/files/wqy-microhei/0.2.0-beta/wqy-microhei-0.2.0-beta.tar.gz"
)
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
if command -v curl >/dev/null; then
    if curl -fsSL --noproxy '*' --connect-timeout 20 \
        "${URLS[0]}" -o "$tmp/wqy-microhei.ttc"; then
        install_file "$tmp/wqy-microhei.ttc"
        command -v fc-cache >/dev/null && fc-cache -f "$DEST_DIR" || true
        echo "downloaded ${URLS[0]}"
        exit 0
    fi
fi

cat <<EOF
未能自动获取字体。yum 报 3128 超时是 HTTP 代理不通，不是包不存在。

可任选其一:
  1) 清代理再装:
       unset http_proxy https_proxy HTTP_PROXY HTTPS_PROXY
       sudo yum install -y wqy-microhei-fonts --setopt=proxy=

  2) 从已有字体的机器拷:
       scp node3:/usr/share/fonts/truetype/wqy/wqy-microhei.ttc .
       $0 ./wqy-microhei.ttc

  3) 把 ttc 放到:
       $SCRIPT_FONTS/wqy-microhei.ttc
EOF
exit 1
