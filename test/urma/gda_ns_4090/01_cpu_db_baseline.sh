#!/bin/bash
#
# Stage 1 — CPU UDMA doorbell baseline (safe).
#
#   sudo ./01_cpu_db_baseline.sh
#   sudo DEV=udmac1d1e2 EID=0 ./01_cpu_db_baseline.sh
#
# Uses the default pgprot_noncached (Device-nGnRnE) doorbell mmap. Verifies CQE
# and payload. CPU doorbell traffic goes over UB, not the GPU PCIe RP — PTT on
# the NVIDIA root port will not capture it.
#
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
TEST=${TEST:-$HERE/cpu_db_baseline}
STAMP=${STAMP:-/var/tmp/gda-ns-4090-stage1.ok}
MOCK=${MOCK:-0}

die() { echo "$*" >&2; exit 1; }

if [ "$MOCK" = 1 ]; then
	echo "[mock] stage1 would run: $TEST $DEV $EID"
	echo "[mock] NOTE: CPU doorbell stores travel over UB, not the GPU PCIe RP."
	echo "[mock] NOTE: hisi_ptt on the NVIDIA RP will NOT see these writes."
	mkdir -p "$(dirname "$STAMP")"
	echo mock >"$STAMP"
	exit 0
fi

[ "$(id -u)" = 0 ] || die "need root (sudo)"
[ -x "$TEST" ] || die "$TEST missing — run: ./build.sh stage1 (set I=... for liburma)"

echo "=== stage1: CPU doorbell baseline ==="
echo "dev=$DEV eid=$EID"
echo "NOTE: CPU doorbell stores travel over UB, not the GPU PCIe root port."
echo "NOTE: hisi_ptt filtered on the NVIDIA RP will NOT see these writes."
echo

"$TEST" "$DEV" "$EID"
rc=$?
if [ "$rc" = 0 ]; then
	mkdir -p "$(dirname "$STAMP")"
	date -Is >"$STAMP"
	echo "[stamp] wrote $STAMP"
fi
exit "$rc"
