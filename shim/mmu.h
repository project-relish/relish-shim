#pragma once
#include <stdint.h>

#define FB_PHYS	0x9c000000UL

struct mmu_info {
	uint64_t img_lo, img_hi, ttbr;
	uint64_t sctlr_before, sctlr_after;
	int n_l3;
};

int mmu_enable(struct mmu_info *info);
/* 2026-12-11: mmu_enable plus extra write-back memory (see mmu.c); mmu_disable_ranges cleans it, then turns off. */
struct mmu_range {
	uint64_t lo, hi;
};
int mmu_enable_ranges(struct mmu_info *info, const struct mmu_range *pages, int npages,
		      const struct mmu_range *blocks, int nblocks);
void mmu_disable_ranges(const struct mmu_range *r, int n);
uint64_t mmu_probe(uintptr_t va);
/* Clean + invalidate our image from the D-cache and turn the MMU and caches off again
 * (identity map, so execution continues). Everything after it runs as with the MMU never on. */
void mmu_disable(void);
