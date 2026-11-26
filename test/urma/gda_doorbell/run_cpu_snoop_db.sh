#!/bin/bash
#
# CPU one-shot doorbell ring through Normal Inner Shareable mmap.
#
# Prerequisites:
#   1. Apply udma-db-mmap-normal-is.patch to urma_driver sp4_driver and rebuild.
#   2. sudo insmod udma.ko db_mmap_normal_is=1 ...
#   3. Build ./gda_doorbell_test
#
# WARNING: if the BA rejects snoopable CHI, this hangs the box (BMC reset).
# Look for FDM DEVICE_RAS_STATUS_3 bit2 lsa_resv_unsupport_chi_req.
#
set -u

DEV=${DEV:-udmac1d1e2}
EID=${EID:-0}
TEST=${TEST:-./gda_doorbell_test}
HERE=$(cd "$(dirname "$0")" && pwd)
PARAM=/sys/module/udma/parameters/db_mmap_normal_is

if [ "$(id -u)" != 0 ]; then
	echo "need root (sudo)" >&2
	exit 1
fi

if [ ! -x "$TEST" ] && [ -x "$HERE/gda_doorbell_test" ]; then
	TEST=$HERE/gda_doorbell_test
fi
if [ ! -x "$TEST" ]; then
	echo "missing $TEST — build gda_doorbell_test first (see README.md)" >&2
	exit 1
fi

if [ ! -r "$PARAM" ]; then
	echo "missing $PARAM — udma.ko without db_mmap_normal_is patch?" >&2
	exit 1
fi

val=$(cat "$PARAM")
if [ "$val" != "1" ]; then
	echo "db_mmap_normal_is=$val (need 1 before jetty mmap)" >&2
	echo "  sudo rmmod udma; sudo insmod udma.ko db_mmap_normal_is=1 ..." >&2
	exit 1
fi

echo "=== CPU snoop doorbell one-shot ==="
echo "dev=$DEV eid=$EID db_mmap_normal_is=$val"
echo "WARNING: expect hang + lsa_resv_unsupport_chi_req if theory holds"
echo
exec "$TEST" "$DEV" "$EID" 3
