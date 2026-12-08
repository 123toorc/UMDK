#!/bin/bash
#
# Stage 1 — CPU UDMA doorbell baseline (optional, needs liburma).
#
#   sudo ./01_cpu_db_baseline.sh
#   sudo DEV=udmac1d1e2 EID=0 ./01_cpu_db_baseline.sh
#
# DEV defaults to the first device under /sys/class/ubcore. Uses the default
# pgprot_noncached (Device-nGnRnE) doorbell mmap and verifies CQE + payload.
# CPU doorbell traffic goes over UB, not the GPU PCIe root port, so hisi_ptt
# on the NVIDIA root port will not capture it.
#
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=gda_env.sh
. "$HERE/gda_env.sh"
EID=${EID:-0}
TEST=${TEST:-$HERE/cpu_db_baseline}
STAMP=${STAMP:-/var/tmp/gda-ns-4090-stage1.ok}
MOCK=${MOCK:-0}

gda_pick_dev
if [ "$MOCK" = 1 ]; then
	echo "[mock] stage1 would run: $TEST $DEV $EID (dev $DEV_SRC)"
	exit 0
fi

gda_need_root
[ -x "$TEST" ] || die "$TEST missing — ./build.sh stage1 (needs liburma: I=<prefix> or LIBURMA=)"

echo "=== stage1: CPU doorbell baseline ==="
echo "dev=$DEV ($DEV_SRC) eid=$EID"
echo "NOTE: CPU doorbell stores travel over UB; hisi_ptt on the GPU root port will NOT see them."
"$TEST" "$DEV" "$EID"
rc=$?
if [ "$rc" = 0 ]; then
	date -Is >"$STAMP"
	echo "[stamp] wrote $STAMP"
fi
exit "$rc"
