#pragma once
#include <stdint.h>

/* Boot the SWEETXNU payload found in the ABL ramdisk; returns only on error. */
const char *loader_boot(uintptr_t dtb);

/*
 * Several payloads in one ramdisk (tools/mktripleboot.py): each one starts on a 4 KiB boundary
 * after the end of the one before. loader_count: how many there are; loader_boot_n: boot the
 * n-th (0 = the first, the one loader_boot boots).
 */
int loader_count(uintptr_t dtb);

/*
 * 2026-12-11: the OS a payload is for, from its RELISHZ1 header (tools/mkrelishboot.py); plain SWEETXNU payloads
 * carry none (LOADER_OS_UNKNOWN), and the menu then uses the old order: payload 0 = iOS, payload 1 = macOS.
 */
#define LOADER_OS_UNKNOWN	0
#define LOADER_OS_IOS		1
#define LOADER_OS_MACOS		2
int loader_os(uintptr_t dtb, int n);

/* 2026-12-11: the image's RELISHC1 settings text (bootopts.c), or 0; and the boot options' words for the next boot
 * (loader.c args_merge): same-key words replace the payload's, "!key" removes one. */
const char *loader_config(uintptr_t dtb, uint64_t *size);
extern const char *loader_args_extra;
const char *loader_boot_n(uintptr_t dtb, int n);
