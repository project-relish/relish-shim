/*
 * Milestone 3: EL1 stage-1 MMU with the 16K granule XNU uses.
 *
 * T0SZ=28 gives a 36-bit VA whose walk starts at level 2: one 16K table of
 * 2048 x 32MB blocks covers 64GB, identity mapped (VA == PA).
 *
 * Qualcomm XPUs fault on speculative reads of protected carve-outs (TZ,
 * hyp, modem...), so nothing is mapped cacheable except our own image:
 *   - default: Device-nGnRnE, execute-never (same as MMU off)
 *   - the 32MB block(s) holding the image get an L3 table: image pages are
 *     Normal write-back, the rest of the block stays Device
 *   - the splash framebuffer block is Normal non-cacheable (write-combining)
 */
#include <stdint.h>
#include "mmu.h"

#define PG_SHIFT	14
#define PG_SIZE		(1UL << PG_SHIFT)		/* 16K */
#define BLK_SHIFT	25
#define BLK_SIZE	(1UL << BLK_SHIFT)		/* 32MB level-2 block */
#define NENT		2048

#define ATTR_DEV	0	/* MAIR attr0 = 0x00 Device-nGnRnE */
#define ATTR_WB		1	/* MAIR attr1 = 0xff Normal WB RW-alloc */
#define ATTR_NC		2	/* MAIR attr2 = 0x44 Normal non-cacheable */
#define MAIR_VAL	0x44ff00UL

#define D_BLOCK		1UL
#define D_TABLE		3UL
#define D_PAGE		3UL
#define D_ATTR(i)	((uint64_t)(i) << 2)
#define D_SH_OUTER	(2UL << 8)
#define D_SH_INNER	(3UL << 8)
#define D_AF		(1UL << 10)
#define D_PXN		(1UL << 53)
#define D_UXN		(1UL << 54)

#define DEV_FLAGS	(D_ATTR(ATTR_DEV) | D_AF | D_PXN | D_UXN)
#define WB_FLAGS	(D_ATTR(ATTR_WB) | D_SH_INNER | D_AF | D_UXN)
#define NC_FLAGS	(D_ATTR(ATTR_NC) | D_SH_OUTER | D_AF | D_PXN | D_UXN)

/* TCR: T0SZ=28, IRGN0/ORGN0=WBWA, SH0=inner, TG0=16K, EPD1, TG1=16K, IPS=36 bit */
#define TCR_VAL		(28UL | (1UL << 8) | (1UL << 10) | (3UL << 12) | (2UL << 14) | \
			 (28UL << 16) | (1UL << 23) | (1UL << 30) | (1UL << 32))

#define SCTLR_M		(1UL << 0)
#define SCTLR_A		(1UL << 1)
#define SCTLR_C		(1UL << 2)
#define SCTLR_I		(1UL << 12)
#define SCTLR_WXN	(1UL << 19)

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " r ", %0" : : "r"((uint64_t)(v)))

extern char _head[], _end[];

/* 1 L2 + up to 6 L3 tables (image, and mmu_enable_ranges' page ranges), plus slack to align to 16K at runtime */
#define MAX_L3		6
static uint64_t pt_pool[(2 + MAX_L3) * NENT] __attribute__((aligned(4096)));

static void dcache_inval_range(uintptr_t start, uintptr_t end)
{
	uint64_t line = 4UL << ((rsr("ctr_el0") >> 16) & 0xf);

	for (uintptr_t a = start & ~(line - 1); a < end; a += line)
		__asm__ volatile("dc ivac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

static void zero_table(uint64_t *t)
{
	for (int i = 0; i < NENT; i++)
		t[i] = 0;
}

/*
 * 2026-12-11 (Relish, compressed payloads): extra Normal write-back memory for inflating with caches on, ~50x
 * faster than with the MMU off. `pages` are mapped page by page (16K), the rest of their 32MB block keeping its
 * usual mapping, so a range near the low carve-outs (the ramdisk) makes no other memory cacheable; `blocks` are
 * mapped as whole 32MB blocks and must lie in plain high DRAM (the inflate buffer at the top of the payload's RAM
 * window). Up to 64GB is mapped. mmu_disable_ranges cleans them before the MMU goes off.
 */
static uint64_t blk_flags(uint64_t blk, const struct mmu_range *blocks, int nblocks)
{
	uint64_t pa = blk << BLK_SHIFT;
	for (int i = 0; i < nblocks; i++)
		if (pa + BLK_SIZE > blocks[i].lo && pa < blocks[i].hi)
			return WB_FLAGS;
	if (blk == (FB_PHYS >> BLK_SHIFT))
		return NC_FLAGS;
	if (pa < (8UL << 30))
		return DEV_FLAGS;
	return 0;	/* unmapped */
}

int mmu_enable(struct mmu_info *info)
{
	return mmu_enable_ranges(info, 0, 0, 0, 0);
}

int mmu_enable_ranges(struct mmu_info *info, const struct mmu_range *pages, int npages,
		      const struct mmu_range *blocks, int nblocks)
{
	uintptr_t img_lo = (uintptr_t)_head & ~(PG_SIZE - 1);
	uintptr_t img_hi = ((uintptr_t)_end + PG_SIZE - 1) & ~(PG_SIZE - 1);
	uintptr_t pool = ((uintptr_t)pt_pool + PG_SIZE - 1) & ~(PG_SIZE - 1);
	uint64_t *l2 = (uint64_t *)pool;
	int n_l3 = 0;

	info->img_lo = img_lo;
	info->img_hi = img_hi;
	info->ttbr = pool;

	/* L2: Device everywhere RAM or MMIO can be (first 8GB), the framebuffer write-combining, `blocks` write-back,
	 * the rest unmapped */
	zero_table(l2);
	for (uint64_t i = 0; i < NENT; i++) {
		uint64_t f = blk_flags(i, blocks, nblocks);
		l2[i] = f ? (i << BLK_SHIFT) | f | D_BLOCK : 0;
	}

	/* L3 for each block that holds part of the image or of a page range: those pages write-back, the rest of
	 * the block as its L2 entry had it */
	for (int r = -1; r < npages; r++) {
		uint64_t lo = r < 0 ? img_lo : pages[r].lo & ~(PG_SIZE - 1);
		uint64_t hi = r < 0 ? img_hi : (pages[r].hi + PG_SIZE - 1) & ~(PG_SIZE - 1);
		if (hi <= lo)
			continue;
		for (uint64_t blk = lo >> BLK_SHIFT; blk <= (hi - 1) >> BLK_SHIFT; blk++) {
			if (blk >= NENT)
				return -1;
			uint64_t *l3;
			if ((l2[blk] & 3) == D_TABLE) {
				l3 = (uint64_t *)(l2[blk] & ~(PG_SIZE - 1));
			} else {
				if (n_l3 >= MAX_L3)
					return -1;
				l3 = (uint64_t *)(pool + (1 + n_l3++) * PG_SIZE);
				uint64_t f = blk_flags(blk, blocks, nblocks);
				for (int i = 0; i < NENT; i++) {
					uint64_t pa = (blk << BLK_SHIFT) + ((uint64_t)i << PG_SHIFT);
					l3[i] = f ? pa | f | D_PAGE : 0;
				}
				l2[blk] = (uintptr_t)l3 | D_TABLE;
			}
			for (int i = 0; i < NENT; i++) {
				uint64_t pa = (blk << BLK_SHIFT) + ((uint64_t)i << PG_SHIFT);
				if (pa >= lo && pa < hi)
					l3[i] = pa | WB_FLAGS | D_PAGE;
			}
		}
	}
	info->n_l3 = n_l3;
	/* lines left in the cache for the extra ranges would hide what was written with the MMU off */
	for (int r = 0; r < npages; r++)
		dcache_inval_range(pages[r].lo & ~(PG_SIZE - 1), (pages[r].hi + PG_SIZE - 1) & ~(PG_SIZE - 1));
	for (int r = 0; r < nblocks; r++)
		dcache_inval_range(blocks[r].lo, blocks[r].hi);

	/* Image lines may be stale in the cache from ABL; we wrote memory directly. */
	dcache_inval_range(img_lo, img_hi);
	__asm__ volatile("ic iallu; dsb sy; isb" ::: "memory");

	wsr("mair_el1", MAIR_VAL);
	wsr("tcr_el1", TCR_VAL);
	wsr("ttbr0_el1", pool);
	__asm__ volatile("isb; tlbi vmalle1; dsb nsh; isb" ::: "memory");

	uint64_t sctlr = rsr("sctlr_el1");
	info->sctlr_before = sctlr;
	sctlr &= ~(SCTLR_A | SCTLR_WXN);
	sctlr |= SCTLR_M | SCTLR_C | SCTLR_I;
	wsr("sctlr_el1", sctlr);
	__asm__ volatile("isb" ::: "memory");
	info->sctlr_after = rsr("sctlr_el1");
	return 0;
}

/* Translate a VA with AT S1E1R; returns PAR_EL1. */
uint64_t mmu_probe(uintptr_t va)
{
	__asm__ volatile("at s1e1r, %0; isb" : : "r"(va) : "memory");
	return rsr("par_el1");
}

/*
 * 2026-11-20 (boot menu): the menu runs with the MMU on (image cacheable, framebuffer write-combining:
 * the pictures draw ~30x faster) and this turns it off before the UFS write, Android and the iOS loader,
 * which all expect it off. One asm block, so nothing touches memory between the clean and SCTLR:
 * clean+invalidate the image, caches and MMU off, clean+invalidate again, drop the TLB and I-cache.
 */
void mmu_disable(void)
{
	uintptr_t lo = (uintptr_t)_head & ~(PG_SIZE - 1);
	uintptr_t hi = ((uintptr_t)_end + PG_SIZE - 1) & ~(PG_SIZE - 1);
	uint64_t line = 4UL << ((rsr("ctr_el0") >> 16) & 0xf);
	uint64_t mask = SCTLR_M | SCTLR_C | SCTLR_I;

	__asm__ volatile(
		"dsb sy\n"
		"mov x9, %0\n"
		"1: dc civac, x9\n"
		"add x9, x9, %2\n"
		"cmp x9, %1\n"
		"b.lo 1b\n"
		"dsb sy\n"
		"mrs x10, sctlr_el1\n"
		"bic x10, x10, %3\n"
		"msr sctlr_el1, x10\n"
		"isb\n"
		"mov x9, %0\n"
		"2: dc civac, x9\n"
		"add x9, x9, %2\n"
		"cmp x9, %1\n"
		"b.lo 2b\n"
		"dsb sy\n"
		"ic iallu\n"
		"tlbi vmalle1\n"
		"dsb sy\n"
		"isb\n"
		: : "r"(lo), "r"(hi), "r"(line), "r"(mask) : "x9", "x10", "memory", "cc");
}

/* 2026-12-11: clean+invalidate the ranges mapped by mmu_enable_ranges to memory, then mmu_disable(). */
void mmu_disable_ranges(const struct mmu_range *r, int n)
{
	uint64_t line = 4UL << ((rsr("ctr_el0") >> 16) & 0xf);
	__asm__ volatile("dsb sy" ::: "memory");
	for (int i = 0; i < n; i++)
		for (uintptr_t a = r[i].lo & ~(line - 1); a < r[i].hi; a += line)
			__asm__ volatile("dc civac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
	mmu_disable();
}
