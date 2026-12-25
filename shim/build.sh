#!/bin/bash
# Build the shim and wrap it in a boot.img v2 that mirrors the stock PixelOS header.
set -euo pipefail
cd "$(dirname "$0")"
CC=aarch64-linux-gnu-gcc
OBJCOPY=aarch64-linux-gnu-objcopy
CFLAGS="-O2 -ffreestanding -nostdlib -fno-pic -fno-jump-tables -mgeneral-regs-only -mstrict-align -fno-stack-protector -Wall -Wextra"
# BOARD=guacamole ./build.sh  -> OnePlus 7 Pro; BOARD=hotdogg -> OnePlus 7T Pro 5G McLaren;
# BOARD=hotdog -> OnePlus 7T Pro (see board.h); default sweet.
BOARD=${BOARD:-sweet}
case "$BOARD" in
sweet) ;;
guacamole) CFLAGS="$CFLAGS -DBOARD_GUACAMOLE" ;;
hotdogg) CFLAGS="$CFLAGS -DBOARD_HOTDOGG" ;;
hotdog) CFLAGS="$CFLAGS -DBOARD_HOTDOG" ;;
*) echo "unknown BOARD=$BOARD" >&2; exit 1 ;;
esac
# ANDROID_DEBUG=1: the Android path keeps its text (layout, addresses) and waits 20 s before jumping to Linux.
[ -z "${ANDROID_DEBUG:-}" ] || CFLAGS="$CFLAGS -DANDROID_DEBUG"
# EXTRA_CFLAGS: e.g. "-DANDROID_CHAINLOAD -DANDROID_SRC_B" (the menu loads recovery_b itself instead of restarting into it)
[ -z "${EXTRA_CFLAGS:-}" ] || CFLAGS="$CFLAGS $EXTRA_CFLAGS"
mkdir -p out
# binutils before 2.39 has neither the warning nor the switch that silences it
NOWARN=; aarch64-linux-gnu-ld --help | grep -q no-warn-rwx-segments && NOWARN=-Wl,--no-warn-rwx-segments
# The boot picture (tools/mkbootpic.py IMAGE); without one, an empty header: the OS's menu picture is shown instead.
[ -f out/bootpic.bin ] || python3 ../tools/mkbootpic.py --none
# The Android entry's picture: out/android-icon.bin when the user made one (git-ignored), else the committed one.
[ -f out/android-icon.bin ] || cp art/android.bin out/android-icon.bin
# 2026-12-11 (Relish): the iOS and macOS pictures the same way: out/ios-icon.bin / out/macos-icon.bin when the user
# made them (tools/mkmenuart.py convert; Relish build.sh puts them there from local.conf), else the committed ones.
[ -f out/ios-icon.bin ] || cp art/ios27.bin out/ios-icon.bin
[ -f out/macos-icon.bin ] || cp art/macos27.bin out/macos-icon.bin
for f in start.S art.S shim.c console.c mmu.c fdt.c loader.c inflate.c bootopts.c ufs.c gpt.c spmi.c bootsel.c android.c menu.c touch.c; do
	$CC $CFLAGS -c $f -o out/${f%.*}.o
done
# The image runs wherever ABL puts it with no relocation pass: only the
# header's image_size (start.o, linked at 0) may be an absolute address.
abs=$(aarch64-linux-gnu-readelf -r out/shim.o out/console.o out/mmu.o out/fdt.o out/loader.o out/inflate.o out/bootopts.o out/ufs.o out/gpt.o out/spmi.o out/bootsel.o out/android.o out/menu.o out/touch.o | grep -c ABS64 || true)
[ "$abs" = 0 ] || { echo "error: $abs absolute relocations in C objects" >&2; exit 1; }
$CC $CFLAGS -static -T shim.ld -Wl,--build-id=none $NOWARN -Wl,-N \
	out/start.o out/art.o out/shim.o out/console.o out/mmu.o out/fdt.o out/loader.o out/inflate.o out/bootopts.o out/ufs.o out/gpt.o out/spmi.o out/bootsel.o out/android.o out/menu.o out/touch.o -o out/shim.elf
$OBJCOPY -O binary out/shim.elf out/Image
# ABL copies the file; pad to image_size so .bss/stacks exist as zeroed bytes.
size=$((0x$(aarch64-linux-gnu-nm out/shim.elf | awk '$3=="_end"{print $1}')))
truncate -s "$size" out/Image
# Ramdisk: an xnu payload (tools/mkpayload.py) if given as $1, else an empty
# newc cpio (ABL dislikes a zero-size ramdisk on some builds) -> diagnostics.
if [ -n "${1:-}" ]; then
	cp "$1" out/ramdisk.bin
else
	(cd out && rm -rf rd && mkdir rd && cd rd && find . | cpio -o -H newc --quiet | gzip -9 > ../ramdisk.bin)
fi
if [ "$BOARD" != sweet ]; then
	# The DTB section must come from the phone's own stock boot.img:
	#   python3 ../tools/mkguacboot.py STOCK_boot.img out/Image shim-boot.img [--ramdisk out/ramdisk.bin]
	# (menu images: tools/mkmenuboot.py --board $BOARD; the shim itself refuses to run on the other phone)
	echo "$BOARD: Image built; pack it with tools/mkmenuboot.py --board $BOARD and that phone's stock boot.img"
	ls -l out/Image out/ramdisk.bin
	exit 0
fi
mkbootimg --header_version 2 --kernel out/Image --ramdisk out/ramdisk.bin \
	--dtb ../dtb/boot_unpacked/dtb --base 0 --kernel_offset 0x8000 --ramdisk_offset 0x1000000 \
	--tags_offset 0x100 --dtb_offset 0x1f00000 --pagesize 4096 \
	--os_version 17.0.0 --os_patch_level 2035-06 \
	--cmdline "console=null" -o out/shim-boot.img
# Host render of the console layout.
gcc -O1 -Wall -o out/host_test console.c host_test.c && ./out/host_test
ls -l out/Image out/shim-boot.img
