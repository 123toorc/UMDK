# shellcheck shell=bash
#
# Host auto-detection shared by 00/01/02/03. Source it; every value can be
# overridden from the environment:
#
#   BDF      NVIDIA GPU (default: first 10de: VGA/3D/Display function)
#   RP       root port above BDF (default: walked from sysfs)
#   PTT      hisi_ptt PMU name, e.g. hisi_ptt2_2 (default: the one whose
#            requester_filters/ lists BDF)
#   PTT_FILTER req|port (default req)
#   REQ      perf filter value (default: read from PTT sysfs)
#   CPU      perf -C CPU (default: first CPU of PTT cpumask)
#   DEV      URMA device for stage 1/3 (default: first /sys/class/ubcore dev)
#
# Test hooks: SYSFS (/sys/devices), PCI_SYSFS (/sys/bus/pci/devices),
# UBCORE_SYSFS (/sys/class/ubcore).

SYSFS=${SYSFS:-/sys/devices}
PCI_SYSFS=${PCI_SYSFS:-/sys/bus/pci/devices}
UBCORE_SYSFS=${UBCORE_SYSFS:-/sys/class/ubcore}

die() { echo "ERROR: $*" >&2; exit 1; }
note() { echo "[env] $*"; }

gda_need_root() {
	[ "$(id -u)" = 0 ] || [ "${GDA_ALLOW_NONROOT:-0}" = 1 ] || die "need root (sudo)"
}

gda_rid() {
	[[ $1 =~ ^[[:xdigit:]]{4}:([[:xdigit:]]{2}):([01][[:xdigit:]])[.]([0-7])$ ]] ||
		die "invalid PCI BDF: $1"
	printf '%04x' "$(( (16#${BASH_REMATCH[1]} << 8) | (16#${BASH_REMATCH[2]} << 3) | 16#${BASH_REMATCH[3]} ))"
}

gda_pick_gpu() {
	local all n
	command -v lspci >/dev/null || die "lspci missing (pciutils)"
	all=$(lspci -D -d 10de: | awk '/VGA|3D controller|Display/{print $1}')
	n=$(printf '%s\n' "$all" | grep -c . || true)
	if [ -z "${BDF:-}" ]; then
		BDF=$(printf '%s\n' "$all" | head -1)
		[ -n "$BDF" ] || die "no NVIDIA GPU in lspci; set BDF=dddd:bb:dd.f"
		if [ "$n" -gt 1 ]; then
			note "found $n NVIDIA GPUs: $(echo $all); picked $BDF (override with BDF=)"
		fi
		BDF_SRC=auto
	else
		BDF_SRC=env
	fi
	BDF=${BDF,,}
	[[ $BDF =~ ^[[:xdigit:]]{4}:[[:xdigit:]]{2}:[01][[:xdigit:]][.][0-7]$ ]] ||
		die "BDF=$BDF, want dddd:bb:dd.f"
	[ -e "$PCI_SYSFS/$BDF" ] || die "BDF=$BDF not in $PCI_SYSFS"
	RID=$(gda_rid "$BDF")
}

gda_pick_rp() {
	local d
	if [ -z "${RP:-}" ]; then
		d=$(readlink -f "$PCI_SYSFS/$BDF")
		# /sys/devices/pciDDDD:BB/<root port>/.../<BDF>
		while [ "$(dirname "$d")" != / ]; do
			case ${d%/*} in
			*/pci[[:xdigit:]][[:xdigit:]][[:xdigit:]][[:xdigit:]]:[[:xdigit:]][[:xdigit:]])
				RP=${d##*/}
				break
				;;
			esac
			d=$(dirname "$d")
		done
	fi
	[ -n "${RP:-}" ] || RP=unknown
	[ "$RP" != "$BDF" ] || RP="$BDF (no root port above GPU?)"
}

gda_pick_ptt() {
	local p list=
	for p in "$SYSFS"/hisi_ptt*; do
		[ -d "$p" ] && list="$list ${p##*/}"
	done
	PTT_ALL=${list# }
	[ -n "$PTT_ALL" ] || die "no hisi_ptt PMU under $SYSFS (modprobe hisi_ptt; needs HiSilicon PTT)"
	if [ -z "${PTT:-}" ]; then
		for p in $PTT_ALL; do
			if [ -e "$SYSFS/$p/requester_filters/$BDF" ] ||
			   { [ -n "${RP:-}" ] && [ -e "$SYSFS/$p/root_port_filters/$RP" ]; }; then
				PTT=$p
				break
			fi
		done
		PTT_SRC=auto
	else
		PTT_SRC=env
	fi
	[ -n "${PTT:-}" ] || die "no hisi_ptt covers GPU $BDF (root port $RP). PTTs:$( for p in $PTT_ALL; do
		printf ' %s[rp:%s]' "$p" "$(ls "$SYSFS/$p/root_port_filters" 2>/dev/null | tr '\n' ' ' | sed 's/ $//')"; done).
  PTT only traces root ports on its own PCIe core; move the GPU to a covered slot or set PTT= explicitly."
	[ -d "$SYSFS/$PTT" ] || die "PTT=$PTT not under $SYSFS"

	case ${PTT_FILTER:=req} in
	req)
		if [ -z "${REQ:-}" ]; then
			if [ -r "$SYSFS/$PTT/requester_filters/$BDF" ]; then
				REQ=$(cat "$SYSFS/$PTT/requester_filters/$BDF")
			elif [ ! -d "$SYSFS/$PTT/requester_filters" ] && [ "$PTT_SRC" = env ]; then
				# Kernels before the filters sysfs: requester filter is the RID.
				REQ=0x$RID
				note "no requester_filters/ in $PTT (old kernel); using RID filter $REQ"
			else
				die "$PTT does not list $BDF in requester_filters/ — PTT cannot see this GPU"
			fi
		fi
		;;
	port)
		[ -n "${REQ:-}" ] || REQ=$(cat "$SYSFS/$PTT/root_port_filters/$RP" 2>/dev/null) ||
			die "$PTT has no root_port_filters/$RP"
		;;
	*) die "PTT_FILTER=$PTT_FILTER, want req|port" ;;
	esac
	PTT_CPUMASK=$(cat "$SYSFS/$PTT/cpumask" 2>/dev/null || true)
	[ -n "${CPU:-}" ] || CPU=${PTT_CPUMASK%%[,-]*}
	[ -n "$CPU" ] || die "no CPU in $PTT/cpumask; set CPU="
}

gda_devctl() {
	local v
	v=$(setpci -s "$BDF" CAP_EXP+8.w 2>/dev/null) && [[ $v =~ ^[[:xdigit:]]{4}$ ]] || return 1
	echo "$v"
}

gda_iommu() {
	local f=$PCI_SYSFS/$BDF/iommu_group/type
	if [ -r "$f" ]; then
		IOMMU_TYPE=$(cat "$f")
		IOMMU_GROUP=$(basename "$(readlink -f "$PCI_SYSFS/$BDF/iommu_group")")
	elif [ -e "$PCI_SYSFS/$BDF/iommu_group" ]; then
		IOMMU_TYPE=unknown
		IOMMU_GROUP=$(basename "$(readlink -f "$PCI_SYSFS/$BDF/iommu_group")")
	else
		IOMMU_TYPE=none
		IOMMU_GROUP=-
	fi
}

gda_pick_dev() {
	local d base
	if [ -z "${DEV:-}" ]; then
		base=$UBCORE_SYSFS
		[ -d "$base" ] || base=${UBCORE_SYSFS%/ubcore}/uburma
		for d in "$base"/*; do
			[ -e "$d" ] || continue
			if [ -r "$d/ubdev" ]; then
				DEV=$(cat "$d/ubdev")
			else
				DEV=${d##*/}
			fi
			[ -n "$DEV" ] && break
		done
		DEV_SRC=auto
	else
		DEV_SRC=env
	fi
	[ -n "${DEV:-}" ] || die "no URMA device under $UBCORE_SYSFS; set DEV= (e.g. DEV=udmac1d1e2)"
}

# Static checks for stage 2/3. Prints what was picked; refuses with a reason.
gda_preflight() {
	local devctl lnk
	command -v setpci >/dev/null || die "setpci missing (pciutils)"
	gda_pick_gpu
	gda_pick_rp
	gda_pick_ptt
	gda_iommu
	devctl=$(gda_devctl) || die "cannot read DevCtl of $BDF (root?)"
	lnk=$(setpci -s "$BDF" CAP_EXP+12.w 2>/dev/null || echo ????)
	echo "==== preflight ===="
	echo "gpu        $BDF ($BDF_SRC) rid=$RID $(lspci -s "$BDF" 2>/dev/null | cut -d' ' -f2- | cut -c1-60)"
	echo "root port  $RP $(lspci -s "${RP%% *}" 2>/dev/null | cut -d' ' -f2- | cut -c1-50)"
	echo "devctl     0x$devctl  EnableNoSnoop=$(( (16#$devctl >> 11) & 1 )) EnableRO=$(( (16#$devctl >> 4) & 1 ))  lnksta=0x$lnk"
	echo "ptt        $PTT ($PTT_SRC) of [$PTT_ALL] filter=$PTT_FILTER:$REQ cpumask=${PTT_CPUMASK:-?} -C $CPU"
	echo "iommu      group=$IOMMU_GROUP type=$IOMMU_TYPE dma_mask_bits=$(cat "$PCI_SYSFS/$BDF/dma_mask_bits" 2>/dev/null || echo ?)"
	if [ -r /proc/driver/nvidia/version ]; then
		echo "nvidia     $(head -1 /proc/driver/nvidia/version | sed 's/.*Module  *//' | cut -c1-60)"
		echo "regdwords  $(grep -h RegistryDwords /proc/driver/nvidia/params 2>/dev/null | head -1 || echo '?')"
	fi
	case $IOMMU_TYPE in
	DMA*|blocked|unmanaged)
		die "IOMMU domain '$IOMMU_TYPE' on $BDF: TLP addresses are IOVAs, so CPU PAs from pagemap
  cannot be matched. Boot with iommu.passthrough=1 (arm64) or switch group $IOMMU_GROUP to identity:
    echo identity | sudo tee /sys/kernel/iommu_groups/$IOMMU_GROUP/type   (driver unbound)"
		;;
	esac
	if [ "$PTT_FILTER" = req ] && [ "${REQ#0x}" != "$REQ" ] && (( 16#${REQ#0x} != 16#$RID )); then
		note "WARN: requester filter $REQ != GPU RID 0x$RID (multi-function or kernel format?)"
	fi
	if command -v perf >/dev/null; then
		perf list 2>/dev/null | grep -q "$PTT" ||
			note "WARN: 'perf list' does not show $PTT; perf may lack hisi_ptt support"
	else
		die "perf missing"
	fi
	if pgrep -x perf >/dev/null 2>&1; then
		note "WARN: another perf is running; hisi_ptt allows only one trace at a time"
	fi
	echo "==================="
}
