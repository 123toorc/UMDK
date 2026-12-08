#!/bin/bash
#
# Read-only host check for gda_ns_4090. Prints GPU, root port, DevCtl,
# hisi_ptt coverage, IOMMU domain, NVIDIA registry, URMA device and hole
# status; exits non-zero with a reason when stage 2 cannot work.
#
#   sudo ./00_preflight.sh
#   sudo BDF=0000:81:00.0 PTT=hisi_ptt6_2 ./00_preflight.sh
#
set -uo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
# shellcheck source=gda_env.sh
. "$HERE/gda_env.sh"

gda_need_root
gda_preflight

hole=${HOLE_PA:-0x700000000000}
if python3 - "$hole" <<'EOF'
import re, sys
pa, hit = int(sys.argv[1], 0), False
for line in open('/proc/iomem'):
    m = re.match(r'\s*([0-9a-f]+)-([0-9a-f]+)', line)
    if m and int(m.group(2), 16) and int(m.group(1), 16) <= pa <= int(m.group(2), 16):
        print('           ' + line.rstrip())
        hit = True
sys.exit(0 if hit else 1)
EOF
then
	echo "hole       $hole is CLAIMED in /proc/iomem; HOLE cells will refuse (set HOLE_PA=)"
else
	echo "hole       $hole unclaimed in /proc/iomem (HOLE cells usable)"
fi
if [ -r /sys/module/nvidia/parameters/NVreg_RegistryDwords ]; then
	echo "nvreg      NVreg_RegistryDwords=$(cat /sys/module/nvidia/parameters/NVreg_RegistryDwords)"
fi
if ( unset DEV; gda_pick_dev ) >/dev/null 2>&1; then
	gda_pick_dev
	echo "urma dev   $DEV ($DEV_SRC; stage 1/3 only)"
else
	echo "urma dev   none under $UBCORE_SYSFS (stage 1/3 need DEV=; stage 2 does not)"
fi
[ -x "$HERE/ns_probe" ] && echo "ns_probe   built" || echo "ns_probe   NOT built: ./build.sh stage2"
echo "preflight OK"
