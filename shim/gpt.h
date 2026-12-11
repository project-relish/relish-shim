#pragma once
#include <stdint.h>
/*
 * A/B slot flags in a GPT entry's attributes (Qualcomm ABL, QcomModulePkg PartitionTableUpdate.h): priority bits 48-49,
 * active 50, retry count 51-53, successful 54, unbootable 55.
 */
#define GPT_ATT_SUCCESSFUL	(1ull << 54)
#define GPT_ATT_UNBOOTABLE	(1ull << 55)
#define GPT_ATT_RETRY		(7ull << 51)
uint32_t gpt_crc32(const uint8_t *p, uint32_t n);
/*
 * In a GPT header (hdr, one block) and its entry array (ents, the whole array), mark the entry named name successful
 * and not unbootable, and fix both CRCs. Returns 0 nothing to do, 1 changed (*index = the entry), negative: refused
 * (-1 bad header, -2 entry array CRC does not match the header, -3 no such entry).
 */
int gpt_mark_successful(uint8_t *hdr, uint8_t *ents, const char *name, uint32_t *index);
/*
 * The other way (2026-12-04, Android from the menu): mark the entry unbootable, not successful, no retries left, so that
 * ABL gives up on the slot after a restart and starts the other one (its own slot fallback). Same returns.
 */
int gpt_mark_fallback(uint8_t *hdr, uint8_t *ents, const char *name, uint32_t *index);
extern uint64_t gpt_last_attrs;	/* attributes found by the last mark call, before any change */
