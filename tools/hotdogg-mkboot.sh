#!/bin/bash
# Build the hotdogg (OnePlus 7T Pro 5G McLaren) menu boot image: the BOARD=hotdogg shim, an iOS 27 payload (kernel +
# mkadt.py --hotdogg ADT) and hotdogg's own stock boot_a for the header fields and DTB section. Writes nothing to the
# phone (2026-11-28).
#
#   tools/hotdogg-mkboot.sh OUT.img ["extra boot-args"]
#
# KERNEL= the iOS kernel (default work/xnu-12377/BUILD/obj-ios26-sweet/kernel.development.sweet; mkmenuboot.py wants
# it under this repo's work/xnu-12377, so that is linked to the shared ../xnu-12377 when missing).
# FROM= a guacamole boot image instead of KERNEL: its iOS 27 payload's kernel is kept as it is and only the ADT,
# RAM and boot-args are replaced (tools/payload-reboard.py), for when no kernel Mach-O is at hand.
# SHIM= (default shim/out/Image, from BOARD=hotdogg shim/build.sh), STOCK= (default the EDL backup's boot_a).
# PCIE1=1: PCIe1/SDX55 bring-up on (default sweetpcie1=0). WIFID=0: no /dev/wlan bridge (wland's own DHCP on a utun).
# MTL=0: no Metal device (CPU compositing, as before the NativeAdrenoMetal bundle); default MTL=3 (NativeAdrenoMetal).
# Boot-args: guacamole's current iOS 27 set (2026-11-27 gpuirq2 image), with sweettime from this machine's clock;
# CONSOLE=1: verbose boot (-v keepsyms=1) instead of sweetfb_noconsole=1, so the log stays on screen, and wland's
# output in the kernel log ring (sweetnull=backboardd,wland: the full default list does not fit in 607 bytes).
set -euo pipefail
[ $# -ge 1 ] || { sed -n '2,16p' "$0"; exit 1; }
abs() { case "$1" in /*) echo "$1" ;; *) echo "$PWD/$1" ;; esac; }
OUT=$(abs "$1") EXTRA=${2:-}
KERNEL=${KERNEL:+$(abs "$KERNEL")} FROM=${FROM:+$(abs "$FROM")}
cd "$(dirname "$0")/.."
[ -n "$FROM" ] || [ -e work/xnu-12377 ] || [ -L work/xnu-12377 ] || ln -s ../../xnu-12377 work/xnu-12377
K=${KERNEL:-work/xnu-12377/BUILD/obj-ios26-sweet/kernel.development.sweet}
STOCK=${STOCK:-backup/edl-a12/dumps/lun4/boot_a.bin}
SHIM=${SHIM:-shim/out/Image}
[ -n "$FROM" ] || [ -f "$K" ] || { echo "iOS kernel not found: $K (or give FROM=guacamole-boot.img)"; exit 1; }
[ -f "$STOCK" ] || { echo "stock boot image not found: $STOCK"; exit 1; }
grep -aq "this boot image was built for hotdogg" "$SHIM" || { echo "$SHIM is not a BOARD=hotdogg shim"; exit 1; }
mkdir -p shim/out
# CONSOLE=1: verbose boot with the kernel console on screen; sweetquiet=0 unmutes
# kprintf on iOS. Leave sweetnull out here: it tees userspace stderr and is not a
# kernel keepalive, while the boot-args buffer has a strict 607-byte limit.
NOCON=$([ "${CONSOLE:-0}" = 1 ] && echo "-v keepsyms=1 sweetquiet=0" || echo sweetfb_noconsole=1)
# PCIe1 / SDX55 off by default (2026-11-28: not needed for now; from a full power-off it resets the phone).
# PCIE1=1: the stage-2 bring-up (sweetpcie1dma=1) instead
PCIE=$([ "${PCIE1:-0}" = 1 ] && echo sweetpcie1dma=1 || echo sweetpcie1=0)
# --identity d73 --scale2: the iPhone 14 Pro identity and @2x 828x1792 screen guacamole's iOS 27 runs with
ROOT_ARGS='ufsroot=ios27'
if [ -n "${ROOTFILE_MAP:-}" ]; then
	ROOTFILE_MAP=$(abs "$ROOTFILE_MAP")
	[ -f "$ROOTFILE_MAP" ] || { echo "ROOTFILE_MAP not found: $ROOTFILE_MAP"; exit 1; }
	ROOT_ARGS='ufsroot=userdata'   # the kernel turns sweetrootfile on for userdata (2026-12-07)
fi
if [ -n "${ROOTFILE_MAP:-}" ]; then
	python3 tools/mkadt.py shim/out/hotdogg.adt --hotdogg --identity d73 --scale2 --rootfile-map "$ROOTFILE_MAP"
else
	python3 tools/mkadt.py shim/out/hotdogg.adt --hotdogg --identity d73 --scale2
fi
ARGS="cpus=8 bingrade=0x100000c:2 sweettouch=1 sweetkeys=1 sweetusb=1 wdt=-1 sweettime=$(date +%s) rd=ufsroot0 \
$ROOT_ARGS unentitled_ios_sim_launch=1 ignition_level=1 wdt_test=no_user_checkin ufsrw=1 rootrw=1 \
launchd_unsecure_cache=1 sweetgpu=11 sb=2 sweetpmem=1 sweetwifid=${WIFID:-1} guacwifi=wlfw sweetfb_hz=60 sweetmtl=${MTL:-3} \
sweetcpufreq=3 sweetfbgpu=1 sweetfbatswap=1 sweetfb_hwvsync=1 sweetaudio=0 sweetmailbox=1 sweetboxroot=1 \
sweetboxpart=rawdump $NOCON validation_disables=0x10 sc=1 sweetfb_scale=2 tu-cb=1 sweetcamhw=1 \
thid_should_crash=0 sweetpasscode=1 sweetabp=3 $PCIE $EXTRA"
if [ -n "${APFS_PRELINK_MANIFEST:-}" ]; then
	APFS_PRELINK_MANIFEST=$(abs "$APFS_PRELINK_MANIFEST")
	[ -f "$APFS_PRELINK_MANIFEST" ] || { echo "APFS prelink manifest not found: $APFS_PRELINK_MANIFEST"; exit 1; }
	# The opt-in probe needs log-gpu and sweetapfstest; trim the unrelated
	# camera toggle so the command line stays within XNU's 607-byte buffer.
	if [[ " $EXTRA " == *" sweetapfstest=1 "* ]]; then
		ARGS=${ARGS/ sweetcamhw=1/}
	fi
fi
if [ ${#ARGS} -ge 608 ]; then
	echo "boot-args are ${#ARGS} bytes; maximum is 607"
	exit 1
fi
if [ -n "$FROM" ]; then
	python3 tools/payload-reboard.py "$FROM" 0 shim/out/hotdogg.adt shim/out/payload-hotdogg-ios27.bin --cmdline "$ARGS"
	# one payload: the menu image is the stock wrapper around it (what mkmenuboot.py does, without its kernel check)
	python3 tools/mkguacboot.py "$STOCK" "$SHIM" "$OUT" --ramdisk shim/out/payload-hotdogg-ios27.bin
else
	if [ -n "${APFS_PRELINK_MANIFEST:-}" ]; then
		python3 tools/mkpayload.py "$K" shim/out/hotdogg.adt shim/out/payload-hotdogg-ios27.bin --cmdline "$ARGS" --extra-segments "$APFS_PRELINK_MANIFEST"
	else
		python3 tools/mkpayload.py "$K" shim/out/hotdogg.adt shim/out/payload-hotdogg-ios27.bin --cmdline "$ARGS"
	fi
	if [ -n "${APFS_PRELINK_MANIFEST:-}" ]; then
		# the prelinked kernel lives in outputs/, not BUILD/, so skip mkmenuboot.py's build-dir check (as FROM= does)
		python3 tools/mkguacboot.py "$STOCK" "$SHIM" "$OUT" --ramdisk shim/out/payload-hotdogg-ios27.bin
	else
		python3 tools/mkguacboot.py "$STOCK" "$SHIM" shim/out/hotdogg-ios27-part.img --ramdisk shim/out/payload-hotdogg-ios27.bin
		python3 tools/mkmenuboot.py --board hotdogg "$STOCK" "$SHIM" --ios-kernel "$K" shim/out/hotdogg-ios27-part.img "$OUT"
	fi
fi
echo "next: fastboot boot $OUT"
