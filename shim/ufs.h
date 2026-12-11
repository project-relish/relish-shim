#pragma once
#include <stdint.h>
void test_ufs(void);
/* Boot selector: 0 = success. Blocks are 4 KiB. Reads, except ufs_bootmem_write (one block, see ufs.c). */
int ufs_open(void);
int ufs_find(const char *name, uint8_t *lun, uint32_t *first, uint32_t *last);
uint32_t ufs_read(uint8_t lun, uint32_t lba, uint32_t count, void *buf);
extern uint32_t ufs_find_diag[6];	/* why ufs_find_guid passed each LUN by (ufs.c) */
extern uint32_t ufs_last_sense;
extern uint32_t ufs_wake_rc;	/* START STOP UNIT result, 0xff = not needed (ufs.c ufs_wake) */	/* status << 24 | key << 16 | ASC << 8 | ASCQ */
/* Same, plus the unique partition GUID (16 bytes as stored in the GPT entry). */
int ufs_find_guid(const char *name, uint8_t *lun, uint32_t *first, uint32_t *last, uint8_t *guid);
/* The boot menu memory block (4 KiB, unallocated space at the end of LUN 0). 0 = ok. */
int ufs_bootmem_read(void *block);
int ufs_bootmem_write(const void *block);
/* Mark a slot's boot partition successful in its GPT (both copies), as Android's boot control does after a boot:
 * 0 already, 1 marked now, negative not done. The last result in ufs_slot_rc. */
int ufs_slot_successful(const char *name);
extern int ufs_slot_rc;
/* Mark a slot's boot partition unbootable (not successful, no retries) in both GPT copies: after a restart ABL falls
 * back to the other slot. 0 already, 1 marked now, negative not done. The last result in ufs_slot_rc. */
int ufs_slot_fallback(const char *name);
int ufs_bootmem_dump(uint32_t slot, uintptr_t src, uint32_t len);
