/*
 * Milestone 4: act as iBoot for xnu.
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: find the payload in the ABL ramdisk, copy the
 * segments to phys_base + (vmaddr - virt_base), place the ADT and
 * boot_args behind the kernel, and jump to the entry point with the MMU
 * and caches off, x0 = boot_args (physical).
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"
#include "board.h"
#include "inflate.h"
#include "mmu.h"

#define BLK_32M		0x2000000UL

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

/* MMU off: everything is Device memory, so copy in aligned 8-byte words. */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++)
		d[i] = 0;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

/*
 * 2026-12-11 (Relish): a compressed payload is a RELISHZ1 header followed by the SWEETXNU payload as raw DEFLATE
 * (tools/mkrelishboot.py). The header names the OS (for the menu) and the payload's RAM window, so the loader
 * can pick where to inflate it before reading the payload itself: the top of that window, far above where the
 * kernel, ADT and boot_args go. Plain SWEETXNU payloads still boot as before.
 */
struct zpayload {
	char magic[8];			/* "RELISHZ1" */
	uint32_t version, os;		/* 1; LOADER_OS_IOS / LOADER_OS_MACOS */
	uint64_t comp_size, raw_size;	/* DEFLATE bytes after this header; the SWEETXNU payload's size */
	uint64_t phys_base, mem_size;	/* copied from the payload header */
	uint8_t reserved[16];
};
_Static_assert(sizeof(struct zpayload) == 64, "RELISHZ1 header layout");

static int zmagic_ok(const char *m)
{
	static const char want[] = "RELISHZ1";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

/* 2026-12-11: the image's settings (menu titles, Android on/off, boot options): RELISHC1, then text (bootopts.c). It
 * goes after the payloads, so older shims, which stop at the first entry they do not know, still find them. */
struct zconfig {
	char magic[8];			/* "RELISHC1" */
	uint32_t version, reserved;	/* 1 */
	uint64_t size;			/* text bytes after this header */
	uint8_t pad[40];
};
_Static_assert(sizeof(struct zconfig) == 64, "RELISHC1 header layout");

static int cmagic_ok(const char *m)
{
	static const char want[] = "RELISHC1";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

/* Bytes a payload takes in the ramdisk: up to the end of its last segment or its ADT. */
static uint64_t payload_span(const struct payload *p)
{
	uint64_t end = p->adt_off + p->adt_size;
	for (uint32_t i = 0; i < p->nsegs; i++) {
		uint64_t e = p->segs[i].file_off + p->segs[i].file_size;
		if (e > end)
			end = e;
	}
	return end;
}

/* Bytes an entry takes in the ramdisk, or 0 if `at` holds neither a payload nor a RELISHZ1 one. */
static uint64_t entry_span(uint64_t at, uint64_t rd_end)
{
	if (at + sizeof(struct payload) <= rd_end) {
		const struct payload *p = (const struct payload *)at;
		if (magic_ok(p->magic) && p->version == 1 && p->nsegs <= 64)
			return payload_span(p);
	}
	if (at + sizeof(struct zpayload) <= rd_end) {
		const struct zpayload *z = (const struct zpayload *)at;
		if (zmagic_ok(z->magic) && z->version == 1 && at + sizeof(*z) + z->comp_size <= rd_end)
			return sizeof(*z) + z->comp_size;
		const struct zconfig *c = (const struct zconfig *)at;
		if (cmagic_ok(c->magic) && c->version == 1 && c->size <= 65536 && at + sizeof(*c) + c->size <= rd_end)
			return sizeof(*c) + c->size;
	}
	return 0;
}

/* The n-th payload (plain or RELISHZ1) in [rd_start, rd_end), or 0; n = -1: the RELISHC1 settings entry. */
static uint64_t payload_at(uint64_t rd_start, uint64_t rd_end, int n)
{
	uint64_t at = rd_start;
	for (int k = 0;;) {
		uint64_t span = entry_span(at, rd_end);
		if (span == 0)
			return 0;
		int config = cmagic_ok((const char *)at);
		if (n < 0 ? config : !config && k == n)
			return at;
		if (!config)
			k++;
		/* mktripleboot.py aligns each payload offset relative to the ramdisk.
		 * ABL's initrd-start is not guaranteed to have the same alignment, so
		 * align the offset, then add the ramdisk base back. */
		uint64_t offset = at - rd_start;
		offset = (offset + span + 0xfff) & ~0xfffUL;
		at = rd_start + offset;
	}
}

int loader_count(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return 0;
	int n = 0;
	while (n < 8 && payload_at(rd_start, rd_end, n))
		n++;
	return n;
}

const char *loader_config(uintptr_t dtb, uint64_t *size)
{
	uint64_t rd_start, rd_end;
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return 0;
	uint64_t at = payload_at(rd_start, rd_end, -1);
	if (at == 0)
		return 0;
	*size = ((const struct zconfig *)at)->size;
	return (const char *)(at + sizeof(struct zconfig));
}

/*
 * 2026-12-11: boot options (bootopts.c). Words in loader_args_extra replace the payload's own words with the same key
 * (the part before '=', or the whole word: "-v"); "!key" only removes. The result is checked against the
 * 607-byte limit.
 */
const char *loader_args_extra;

static int key_len(const char *w, int n)
{
	int k = 0;
	while (k < n && w[k] != '=')
		k++;
	return k;
}

static int same_key(const char *a, int an, const char *b, int bn)
{
	int ka = key_len(a, an), kb = key_len(b, bn);
	if (ka != kb)
		return 0;
	for (int i = 0; i < ka; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

/* Does extra hold a word (or !word) with w's key? */
static int extra_has(const char *extra, const char *w, int wn)
{
	const char *e = extra;
	while (*e) {
		while (*e == ' ')
			e++;
		const char *s = e;
		while (*e && *e != ' ')
			e++;
		if (e > s) {
			const char *k = s[0] == '!' ? s + 1 : s;
			if (same_key(k, (int)(e - k), w, wn))
				return 1;
		}
	}
	return 0;
}

static int put_word(char *out, int o, const char *w, int n)
{
	if (o && o < BOOT_LINE_LENGTH)
		out[o++] = ' ';
	for (int i = 0; i < n && o < BOOT_LINE_LENGTH; i++)
		out[o++] = w[i];
	return o;
}

/* out (BOOT_LINE_LENGTH) = base with extra applied; -1 if it does not fit in 607 bytes. */
static int args_merge(char *out, const char *base, const char *extra)
{
	int o = 0;
	const char *b = base;
	for (int i = 0; i < BOOT_LINE_LENGTH && b[i]; ) {
		while (i < BOOT_LINE_LENGTH && b[i] == ' ')
			i++;
		int s = i;
		while (i < BOOT_LINE_LENGTH && b[i] && b[i] != ' ')
			i++;
		if (i > s && !extra_has(extra, b + s, i - s))
			o = put_word(out, o, b + s, i - s);
	}
	const char *e = extra;
	while (*e) {
		while (*e == ' ')
			e++;
		const char *s = e;
		while (*e && *e != ' ')
			e++;
		if (e > s && s[0] != '!')
			o = put_word(out, o, s, (int)(e - s));
	}
	if (o > BOOT_LINE_LENGTH - 1)
		return -1;
	for (int i = o; i < BOOT_LINE_LENGTH; i++)
		out[i] = 0;
	return o;
}

int loader_os(uintptr_t dtb, int n)
{
	uint64_t rd_start, rd_end;
	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return LOADER_OS_UNKNOWN;
	uint64_t at = payload_at(rd_start, rd_end, n);
	if (at == 0 || !zmagic_ok((const char *)at))
		return LOADER_OS_UNKNOWN;
	return (int)((const struct zpayload *)at)->os;
}

const char *loader_boot(uintptr_t dtb)
{
	return loader_boot_n(dtb, 0);
}

/*
 * relish142: the phone's own serial number. ABL names it in the kernel command line it writes into the FDT
 * (androidboot.serialno=); tools/mkadt.py --model leaves 32 zero bytes for it in the ADT root ("serial-number", which
 * xnu publishes as IOPlatformSerialNumber). It is only known here, so it is in no boot image. Without one the
 * property gets another name: the OS then sees no serial number, as before. 1: written, 0: none, -1: no such property.
 */
static int adt_serial(uintptr_t adt, uintptr_t dtb)
{
	static const char want[] = "serial-number", key[] = "androidboot.serialno=";
	const int kl = sizeof(key) - 1;
	uint32_t props = *(volatile uint32_t *)adt;
	uintptr_t at = adt + 8, prop = 0;
	for (uint32_t i = 0; i < props && i < 64; i++) {
		volatile const char *name = (volatile const char *)at;
		uint32_t size = *(volatile uint32_t *)(at + 32) & 0x7fffffff;
		unsigned k = 0;
		while (k < sizeof(want) && name[k] == want[k])
			k++;
		if (k == sizeof(want) && size == 32) {
			prop = at;
			break;
		}
		at += 36 + ((size + 3) & ~3u);
	}
	if (!prop)
		return -1;
	volatile char *out = (volatile char *)(prop + 36);
	uintptr_t val;
	uint32_t len;
	int n = 0;
	if (fdt_chosen_prop(dtb, "bootargs", &val, &len)) {
		volatile const char *s = (volatile const char *)val;
		for (uint32_t i = 0; i + kl < len && s[i]; i++) {
			int k = 0;
			if (i && s[i - 1] != ' ')
				continue;
			while (k < kl && s[i + k] == key[k])
				k++;
			if (k < kl)
				continue;
			for (uint32_t j = i + kl; j < len && n < 31; j++) {
				char c = s[j];
				if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')))
					break;
				out[n++] = (c >= 'a' && c <= 'z') ? c - 32 : c;	/* capitals, as Apple writes them */
			}
			break;
		}
	}
	if (!n)
		*(volatile char *)prop = 'x';
	return n > 0;
}

const char *loader_boot_n(uintptr_t dtb, int n)
{
	uint64_t rd_start, rd_end;

	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return "no initrd in /chosen";
	con_hex2("INITRD", "lo=", rd_start, "hi=", rd_end);

	uint64_t pay = payload_at(rd_start, rd_end, n);
	if (pay == 0)
		return n == 0 ? "no SWEETXNU payload" : "no such SWEETXNU payload";
	uint64_t inflated_end = 0;	/* a RELISHZ1 payload: the end of the buffer it was inflated into */
	if (zmagic_ok((const char *)pay)) {
		const struct zpayload *z = (const struct zpayload *)pay;
		/* the top of the payload's own RAM window, 16 KiB aligned */
		uint64_t buf = (z->phys_base + z->mem_size - z->raw_size) & ~(PAGE_16K - 1);
		if (z->raw_size == 0 || z->raw_size > z->mem_size / 2 || buf < z->phys_base)
			return "bad RELISHZ1 header";
#if BOARD_MENU
		uint64_t ram_top = 0;
		if (fdt_memory_covers(dtb, z->phys_base, z->phys_base + z->mem_size + 0x100000, &ram_top) == 0) {
			con_hex("RAMTOP", ram_top);
			return "this phone has less RAM than the payload was built for (mkadt.py --ram)";
		}
#endif
		if (buf < rd_end && buf + z->raw_size > rd_start)
			return "inflate buffer overlaps the ramdisk";
		con_hex2("INFLATE", "to=", buf, "size=", z->raw_size);
		/* caches on for the inflate (mmu.c mmu_enable_ranges): the compressed bytes page by page, the buffer as
		 * whole 32MB blocks of high DRAM; everything is cleaned to memory and the MMU is off again before the
		 * payload is used. If the tables cannot be built it inflates with the MMU off: slow (~1 min), same result. */
		struct mmu_range in_r = {pay, pay + sizeof(*z) + z->comp_size};
		struct mmu_range buf_r = {buf & ~(BLK_32M - 1), (buf + z->raw_size + BLK_32M - 1) & ~(BLK_32M - 1)};
		struct mmu_range both[2] = {in_r, buf_r};
		struct mmu_info mi;
		int cached = mmu_enable_ranges(&mi, &in_r, 1, &buf_r, 1) == 0;
		int64_t got = inflate_raw((uint8_t *)buf, z->raw_size, (const uint8_t *)(pay + sizeof(*z)), z->comp_size);
		if (cached)
			mmu_disable_ranges(both, 2);
		con_hex2("INFLATED", "bytes=", (uint64_t)got, "cached=", (uint64_t)cached);
		if (got != (int64_t)z->raw_size)
			return "compressed payload is damaged (inflate failed)";
		pay = buf;
		inflated_end = buf + z->raw_size;
		if (!magic_ok((const char *)pay))
			return "compressed payload is not a SWEETXNU payload";
	}
	const struct payload *p = (const struct payload *)pay;
	if (p->version != 1 || (p->adt_off & 7) || (pay & 7))
		return "bad payload header";
	/* the payload's own offsets are from its start; the overlap check below covers the whole ramdisk */
	uint64_t base = pay;

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	con_hex2("PHYS", "base=", p->phys_base, "size=", p->mem_size);
	con_hex("VIRT", p->virt_base);
	con_hex("ENTRY", p->entry_va);

#if BOARD_MENU
	/*
	 * 2026-11-25: the payload's RAM window (plus the 1 MiB panic log above it, mkadt.py /pram) must be RAM on this
	 * phone: a 7 Pro has 6, 8 or 12 GB (mkadt.py --ram). Checked before anything is copied.
	 */
	uint64_t ram_top = 0;
	if (fdt_memory_covers(dtb, p->phys_base, p->phys_base + p->mem_size + 0x100000, &ram_top) == 0) {
		con_hex("RAMTOP", ram_top);	/* hidden behind the menu's quiet mode; the reason below is shown */
		return "this phone has less RAM than the payload was built for (mkadt.py --ram)";
	}
#endif

	/* The payload must not overlap where the kernel goes. */
	if (rd_end > p->phys_base && rd_start < p->phys_base + p->mem_size)
		return "ramdisk overlaps kernel memory";
	/* An inflated payload sits at the top of the window: it must stay above the kernel, ADT and boot_args. */
	if (inflated_end && pay < p->kernel_end + (p->phys_base - p->virt_base) + p->adt_size + 2 * PAGE_16K)
		return "inflated payload overlaps the kernel";

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		copy64(dst, base + s->file_off, s->file_size);
		if (s->vmsize > s->file_size)
			zero64(dst + ((s->file_size + 7) & ~7UL), s->vmsize - ((s->file_size + 7) & ~7UL));
	}
	con_hex2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va_base);

	/* ADT, then boot_args, behind the kernel; everything below topOfKernelData is ours. */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, base + p->adt_off, p->adt_size);
	con_hex("SERIAL", (uint64_t)(int64_t)adt_serial(adt_pa, dtb));
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = FB_BASE;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = FB_STRIDE;
	ba->Video.v_width = FB_W;
	ba->Video.v_height = FB_H;
	ba->Video.v_depth = 32;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	static char args[BOOT_LINE_LENGTH];
	if (loader_args_extra && loader_args_extra[0]) {
		if (args_merge(args, p->cmdline, loader_args_extra) < 0)
			return "boot options make the boot-args longer than 607 bytes";
	} else {
		for (int i = 0; i < BOOT_LINE_LENGTH; i++)
			args[i] = p->cmdline[i];
		args[BOOT_LINE_LENGTH - 1] = 0;
	}
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = args[i];
	ba->memSizeActual = p->mem_size;
	con_hex2("BOOTARG", "pa=", ba_pa, "top=", top);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	con_hex("JUMP", entry_pa);
	con_str("XNU", "jumping (fbcon clears screen)");

	/* Everything was written with the MMU and caches off; drop any stale I-cache lines too. */
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
}
