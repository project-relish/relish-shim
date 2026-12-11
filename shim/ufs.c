/*
 * Milestone 5 probe: can we talk to the internal UFS that ABL booted from?
 *
 * Runs with the MMU off (all memory Device, so DMA is coherent with no cache
 * maintenance). Dumps the UFSHCI registers ABL left behind and, if the host
 * is enabled and the link is up, points the transfer request list at our own
 * buffers and issues SCSI commands. The only write is ufs_bootmem_write (2026-11-20): one 4 KiB
 * block, the first of the unallocated 4 MiB at the end of LUN 0, after checking the GPT that no
 * partition covers it (the boot menu's memory of the last choice). Nothing else is written.
 *
 * Register layout and descriptor formats: JEDEC UFSHCI (JESD223).
 */
#include <stdint.h>
#include "console.h"
#include "ufs.h"
#include "gpt.h"

#define UFS_BASE	0x01d84000UL	/* ufshc@1d84000, sweet live FDT */

#define REG_CAP		0x00
#define REG_VER		0x08
#define REG_IS		0x20
#define REG_HCS		0x30
#define REG_HCE		0x34
#define REG_UTRLBA	0x50
#define REG_UTRLBAU	0x54
#define REG_UTRLDBR	0x58
#define REG_UTRLCLR	0x5c
#define REG_UTRLRSR	0x60

#define HCS_DP		(1u << 0)
#define HCS_UTRLRDY	(1u << 1)
#define HCS_UCRDY	(1u << 3)

#define BLOCK		4096u

static inline uint32_t ufs_rd(uint32_t off) { return *(volatile uint32_t *)(UFS_BASE + off); }
static inline void ufs_wr(uint32_t off, uint32_t v) { *(volatile uint32_t *)(UFS_BASE + off) = v; }

/* UTP transfer request descriptor (32 bytes). */
struct utrd {
	uint32_t dw0;		/* [31:28] CT, [26:25] DD, [24] I */
	uint32_t dw1;
	uint32_t dw2;		/* [7:0] OCS */
	uint32_t dw3;
	uint32_t ucdba;		/* command descriptor base, 128-byte aligned */
	uint32_t ucdbau;
	uint32_t resp;		/* [31:16] response UPIU offset, [15:0] length (DWORDs) */
	uint32_t prdt;		/* [31:16] PRDT offset, [15:0] entries (DWORDs/entries) */
};

/* UTP command descriptor: command UPIU, response UPIU, PRDT. */
struct ucd {
	uint8_t cmd[512];
	uint8_t resp[512];
	struct {
		uint32_t addr_lo, addr_hi, rsvd, dbc;	/* dbc = byte count - 1 */
	} prdt[1];
};

static struct utrd utrl[32] __attribute__((aligned(1024)));
static struct ucd ucd __attribute__((aligned(128)));
static uint8_t data[2 * BLOCK] __attribute__((aligned(4096)));

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntvct_el0" : "=r"(t));
	return t;
}

static void zero(void *p, unsigned n)
{
	volatile uint8_t *b = p;
	for (unsigned i = 0; i < n; i++)
		b[i] = 0;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

/*
 * Issue one SCSI command in slot 0: data in (len, the default), data out (scsi_out, only
 * ufs_bootmem_write) or no data. Returns 0 on success, otherwise a code describing the failure stage.
 */
/* The last SCSI error status and its sense data: status << 24 | sense key << 16 | ASC << 8 | ASCQ (2026-11-28,
 * hotdogg: every read came back with a status). */
uint32_t ufs_last_sense;
static int scsi_out;
static uint32_t scsi(uint8_t lun, const uint8_t *cdb, unsigned cdb_len, void *buf, uint32_t len,
    uint32_t *ocs_out, uint32_t *status_out)
{
	const int out = scsi_out;
	scsi_out = 0;
	static uint8_t tag;
	zero(&utrl[0], sizeof(utrl[0]));
	zero(&ucd, sizeof(ucd));

	/* Command UPIU: header (12 bytes), expected length, CDB. */
	ucd.cmd[0] = 0x01;			/* transaction type: COMMAND */
	ucd.cmd[1] = !len ? 0x00 : out ? 0x20 : 0x40;	/* flags: W (data out) or R (data in) */
	ucd.cmd[2] = lun;
	ucd.cmd[3] = ++tag;
	ucd.cmd[12] = len >> 24;
	ucd.cmd[13] = len >> 16;
	ucd.cmd[14] = len >> 8;
	ucd.cmd[15] = len;
	for (unsigned i = 0; i < cdb_len; i++)
		ucd.cmd[16 + i] = cdb[i];

	uintptr_t ucd_pa = (uintptr_t)&ucd;
	utrl[0].dw0 = (1u << 28) | ((!len ? 0u : out ? 1u : 2u) << 25) | (1u << 24);	/* UFS storage; 1 host->dev, 2 dev->host */
	utrl[0].dw2 = 0x0f;			/* OCS: invalid until the host updates it */
	utrl[0].ucdba = (uint32_t)ucd_pa;
	utrl[0].ucdbau = (uint32_t)(ucd_pa >> 32);
	utrl[0].resp = (512u / 4) << 16 | (512u / 4);
	if (len) {
		uintptr_t buf_pa = (uintptr_t)buf;
		ucd.prdt[0].addr_lo = (uint32_t)buf_pa;
		ucd.prdt[0].addr_hi = (uint32_t)(buf_pa >> 32);
		ucd.prdt[0].dbc = len - 1;
		utrl[0].prdt = (1024u / 4) << 16 | 1;
	}
	__asm__ volatile("dsb sy" ::: "memory");

	ufs_wr(REG_UTRLDBR, 1);
	uint64_t start = ticks();
	while (ufs_rd(REG_UTRLDBR) & 1) {
		if (ticks() - start > 19200000) {	/* 1 s */
			ufs_wr(REG_UTRLCLR, ~1u);	/* clear slot 0 (write 0 to the bit) */
			return 1;			/* timeout */
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	*ocs_out = utrl[0].dw2 & 0xff;
	*status_out = ucd.resp[7];		/* SCSI status in the response UPIU */
	if (*ocs_out)
		return 2;
	if (ucd.resp[0] != 0x21)		/* RESPONSE UPIU */
		return 3;
	if (*status_out) {	/* keep the sense data (fixed format after the 2-byte length at 32): key, ASC, ASCQ */
		const uint8_t *sd = ucd.resp + 34;
		ufs_last_sense = (uint32_t)(*status_out & 0xff) << 24 | (uint32_t)(sd[2] & 0x0f) << 16 |
				 (uint32_t)sd[12] << 8 | sd[13];
		return 4;
	}
	return 0;
}

static uint32_t read_lun(uint8_t lun, uint32_t lba, uint32_t count, void *buf)
{
	uint8_t cdb[10] = { 0x28, 0, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };
	uint32_t ocs, st;
	return scsi(lun, cdb, sizeof(cdb), buf, count * BLOCK, &ocs, &st);
}

static uint32_t read_blocks(uint32_t lba, uint32_t count, void *buf)
{
	return read_lun(0, lba, count, buf);
}

static uint64_t le64(const uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

/* Name the filesystem whose superblock starts at block lba (f2fs/ext4). */
static const char *fs_type(uint32_t lba)
{
	if (read_blocks(lba, 1, data))
		return "read error";
	const uint8_t *sb = data + 1024;
	if (sb[0] == 0x10 && sb[1] == 0x20 && sb[2] == 0xf5 && sb[3] == 0xf2)
		return "f2fs";
	if (sb[56] == 0x53 && sb[57] == 0xef)
		return "ext4";
	return "other";
}

/* One line per GPT entry of at least 64 MiB: name, first LBA, size in MiB (4K blocks). */
static void list_partitions(uint32_t entry_lba, uint32_t nent)
{
	static uint8_t ents[128 * 128] __attribute__((aligned(4096)));
	uint32_t blocks = (nent * 128 + BLOCK - 1) / BLOCK;
	if (read_blocks(entry_lba, blocks, ents)) {
		con_str("UFS PART", "read error");
		return;
	}
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = ents + i * 128;
		uint64_t first = le64(e + 32), last = le64(e + 40);
		if (!first)
			continue;
		char name[17];
		for (int c = 0; c < 16; c++) {
			uint8_t ch = e[56 + 2 * c];
			name[c] = (ch >= 32 && ch < 127) ? ch : (ch ? '?' : 0);
		}
		name[16] = 0;
		if (((last - first + 1) >> 8) < 64)	/* keep the screen to the big ones */
			continue;
		con_hex2(name, "lba=", (uint32_t)first, "MiB=", (uint32_t)((last - first + 1) >> 8));
		if (!__builtin_strcmp(name, "userdata") || !__builtin_strcmp(name, "cust") ||
		    !__builtin_strcmp(name, "cache"))
			con_str(" fs", fs_type((uint32_t)first));
	}
}

void test_ufs(void)
{
	con_str("UFS", "milestone 5 probe (read-only)");
	uint32_t cap = ufs_rd(REG_CAP), hcs = ufs_rd(REG_HCS), hce = ufs_rd(REG_HCE);
	con_hex2("UFS", "ver=", ufs_rd(REG_VER), "cap=", cap);
	con_hex2("UFS", "hce=", hce, "hcs=", hcs);
	con_hex2("UFS", "is=", ufs_rd(REG_IS), "rsr=", ufs_rd(REG_UTRLRSR));
	con_hex2("UFS", "utrlba=", ufs_rd(REG_UTRLBA), "hi=", ufs_rd(REG_UTRLBAU));
	con_hex2("UFS", "dbr=", ufs_rd(REG_UTRLDBR), "nutrs=", (cap & 0x1f) + 1);

	if (!(hce & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY)) {
		con_str("UFS", "host not enabled/ready: stop");
		return;
	}
	if (ufs_rd(REG_UTRLDBR)) {
		con_str("UFS", "requests outstanding: stop");
		return;
	}

	/* Take over the transfer request list: stop, point at ours, run. */
	ufs_wr(REG_UTRLRSR, 0);
	uintptr_t list = (uintptr_t)utrl;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	con_hex2("UFS", "ours=", (uint32_t)list, "rsr=", ufs_rd(REG_UTRLRSR));
	/*
	 * Never ring a doorbell unless the host really uses our list: otherwise
	 * it would execute whatever ABL left in its own slot 0 (maybe a write).
	 */
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1)) {
		con_str("UFS", "list base not taken: stop");
		return;
	}

	uint32_t ocs = 0, st = 0, rc;
	static const uint8_t tur[6] = { 0x00 };
	/* A first command may report a unit attention; retry a few times. */
	for (int i = 0; i < 3; i++) {
		rc = scsi(0, tur, sizeof(tur), 0, 0, &ocs, &st);
		con_hex2("UFS TUR", "rc=", rc, "ocs/st=", ocs << 8 | st);
		if (!rc)
			break;
	}

	static const uint8_t cap10[10] = { 0x25 };	/* READ CAPACITY(10) */
	rc = scsi(0, cap10, sizeof(cap10), data, 8, &ocs, &st);
	con_hex2("UFS CAP", "rc=", rc, "ocs/st=", ocs << 8 | st);
	if (!rc)
		con_hex2("UFS LUN0", "lastlba=", be32(data), "blk=", be32(data + 4));

	/* READ(10) LBA 0, 2 blocks: protective MBR and the GPT header. */
	static const uint8_t rd10[10] = { 0x28, 0, 0, 0, 0, 0, 0, 0, 2, 0 };
	rc = scsi(0, rd10, sizeof(rd10), data, 2 * BLOCK, &ocs, &st);
	con_hex2("UFS READ", "rc=", rc, "ocs/st=", ocs << 8 | st);
	if (rc)
		return;
	con_hex2("UFS MBR", "sig=", data[510] | data[511] << 8, "type=", data[450]);
	const uint8_t *gpt = data + BLOCK;
	char sig[9];
	for (int i = 0; i < 8; i++)
		sig[i] = (gpt[i] >= 32 && gpt[i] < 127) ? gpt[i] : '.';
	sig[8] = 0;
	con_str("UFS GPT", sig);
	uint32_t nent = gpt[80] | gpt[81] << 8 | gpt[82] << 16, esz = gpt[84] | gpt[85] << 8;
	uint32_t elba = gpt[72] | gpt[73] << 8;
	con_hex2("UFS GPT", "entries=", nent, "lba=", elba);
	if (esz != 128 || nent > 128)
		return;
	list_partitions(elba, nent);
}

/* ---- boot selector: read-only access to any LUN (no SCSI WRITE here either) ---- */

static int ufs_taken;

/*
 * 2026-11-28, hotdogg: after its Android 12 ABL every LUN answers NOT READY, "initializing command required"
 * (sense 2/04/02): the device is left in a power mode where the logical units are stopped. UFS takes START STOP
 * UNIT only on the UFS Device well-known LU (UPIU LUN 0xd0), with POWER CONDITION = Active (1) in CDB byte 4,
 * as Linux's ufshcd_set_dev_pwr_mode does. Sent only when LUN 0 really reports that, so guacamole (whose ABL
 * leaves the device active) sees no change. ufs_wake_rc: 0xff = not needed, else the SSU's scsi() result.
 */
uint32_t ufs_wake_rc = 0xff;
static void ufs_tur(uint8_t lun);
static void ufs_wake(void)
{
	static const uint8_t tur[6] = { 0x00 };
	static const uint8_t ssu[6] = { 0x1b, 0, 0, 0, 0x10, 0 };	/* START STOP UNIT, POWER CONDITION = Active */
	uint32_t ocs, st, rc = 0;
	for (int i = 0; i < 3; i++) {
		rc = scsi(0, tur, sizeof(tur), 0, 0, &ocs, &st);
		if (!rc)
			return;
		if (rc == 4 && (ufs_last_sense >> 16 & 0x0f) == 2 && (ufs_last_sense >> 8 & 0xff) == 0x04)
			break;		/* not ready: start the device */
	}
	if (!(rc == 4 && (ufs_last_sense >> 16 & 0x0f) == 2))
		return;
	ufs_wake_rc = scsi(0xd0, ssu, sizeof(ssu), 0, 0, &ocs, &st);
	for (uint8_t lun = 0; lun < 6; lun++)
		ufs_tur(lun);	/* clears the unit attention the power change leaves */
}

/* Take over the transfer request list as test_ufs does, quietly. 0 = ready. */
int ufs_open(void)
{
	if (ufs_taken)
		return 0;
	uint32_t hcs = ufs_rd(REG_HCS);
	if (!(ufs_rd(REG_HCE) & 1) || !(hcs & HCS_DP) || !(hcs & HCS_UTRLRDY) || ufs_rd(REG_UTRLDBR))
		return 1;
	ufs_wr(REG_UTRLRSR, 0);
	uintptr_t list = (uintptr_t)utrl;
	ufs_wr(REG_UTRLBA, (uint32_t)list);
	ufs_wr(REG_UTRLBAU, (uint32_t)(list >> 32));
	ufs_wr(REG_UTRLRSR, 1);
	if (ufs_rd(REG_UTRLBA) != (uint32_t)list || ufs_rd(REG_UTRLBAU) != (uint32_t)(list >> 32) ||
	    !(ufs_rd(REG_UTRLRSR) & 1))
		return 2;
	ufs_taken = 1;
	ufs_wake();
	return 0;
}

/* Clear a pending unit attention on lun (TEST UNIT READY, a few tries). */
static void ufs_tur(uint8_t lun)
{
	static const uint8_t tur[6] = { 0x00 };
	uint32_t ocs, st;
	for (int i = 0; i < 3; i++)
		if (!scsi(lun, tur, sizeof(tur), 0, 0, &ocs, &st))
			return;
}

/* count blocks from lba of lun into buf (dword aligned), 64 blocks (256 KiB, one PRDT entry) per command. */
uint32_t ufs_read(uint8_t lun, uint32_t lba, uint32_t count, void *buf)
{
	uint8_t *p = buf;
	while (count) {
		uint32_t n = count > 64 ? 64 : count, rc = read_lun(lun, lba, n, p);
		if (rc)
			return rc;
		lba += n;
		count -= n;
		p += (uintptr_t)n * BLOCK;
	}
	return 0;
}

static int name_is(const uint8_t *e, const char *want)
{
	for (int c = 0; c < 36; c++) {
		uint8_t lo = e[56 + 2 * c], hi = e[57 + 2 * c];
		if (hi || lo != (uint8_t)want[c])
			return 0;
		if (!lo)
			return 1;
	}
	return 0;
}

/* Find a GPT partition by name on LUNs 0-5. Returns 0 and its LUN and LBA range. */
int ufs_find(const char *name, uint8_t *lun_out, uint32_t *first_out, uint32_t *last_out)
{
	return ufs_find_guid(name, lun_out, first_out, last_out, 0);
}

/* Per LUN, why the last ufs_find_guid() passed it by (2026-11-28, hotdogg's first run said "no boot_a partition"
 * though its LUN 4 has one): 0x1000000 | rc header read failed, 0x2000000 no "EFI " signature, 0x3000000 |
 * entries/size bad header, 0x4000000 | rc entries read failed, 0x5000000 | count not in it. */
uint32_t ufs_find_diag[6];

int ufs_find_guid(const char *name, uint8_t *lun_out, uint32_t *first_out, uint32_t *last_out, uint8_t *guid)
{
	static uint8_t ents[128 * 128] __attribute__((aligned(4096)));
	for (uint8_t lun = 0; lun < 6; lun++) {
		uint32_t rc;
		ufs_tur(lun);
		if ((rc = read_lun(lun, 1, 1, data))) {
			ufs_find_diag[lun] = rc == 4 ? 0x10000000 | (ufs_last_sense & 0xffffff) : 0x1000000 | (rc & 0xffffff);
			continue;
		}
		const uint8_t *g = data;
		if (g[0] != 'E' || g[1] != 'F' || g[2] != 'I' || g[3] != ' ') {
			ufs_find_diag[lun] = 0x2000000 | g[0] | g[1] << 8;
			continue;
		}
		uint32_t nent = g[80] | g[81] << 8 | g[82] << 16, esz = g[84] | g[85] << 8;
		uint32_t elba = g[72] | g[73] << 8 | g[74] << 16 | (uint32_t)g[75] << 24;
		if (esz != 128 || nent > 128 || !nent) {
			ufs_find_diag[lun] = 0x3000000 | (nent & 0xfff) << 12 | (esz & 0xfff);
			continue;
		}
		if ((rc = read_lun(lun, elba, (nent * 128 + BLOCK - 1) / BLOCK, ents))) {
			ufs_find_diag[lun] = 0x4000000 | (rc & 0xffffff);
			continue;
		}
		ufs_find_diag[lun] = 0x5000000 | nent;
		for (uint32_t i = 0; i < nent; i++) {
			const uint8_t *e = ents + i * 128;
			if (le64(e + 32) && name_is(e, name)) {
				*lun_out = lun;
				*first_out = (uint32_t)le64(e + 32);
				*last_out = (uint32_t)le64(e + 40);
				if (guid)
					for (int k = 0; k < 16; k++)
						guid[k] = e[16 + k];	/* unique partition GUID, on-disk (mixed-endian) order */
				return 0;
			}
		}
	}
	return 1;
}

/*
 * The boot menu's memory (2026-11-20): one 4 KiB block on LUN 0, the first of the last 1024 usable
 * blocks (the 4 MiB the 2026-11-20 split left unallocated: the bootloader's fastboot hangs with a
 * 119th partition, so it has no GPT entry). Found from the GPT header's last usable LBA, and used
 * only while no partition entry overlaps those 1024 blocks. 0 = ok; *lba_out = the block.
 */
static int bootmem_lba(uint32_t *lba_out)
{
	static uint8_t ents[128 * 128] __attribute__((aligned(4096)));
	ufs_tur(0);
	if (read_lun(0, 1, 1, data))
		return 1;
	const uint8_t *g = data;
	if (g[0] != 'E' || g[1] != 'F' || g[2] != 'I' || g[3] != ' ')
		return 2;
	uint64_t last = le64(g + 48);
	uint32_t nent = g[80] | g[81] << 8 | g[82] << 16, esz = g[84] | g[85] << 8;
	uint32_t elba = g[72] | g[73] << 8 | g[74] << 16 | (uint32_t)g[75] << 24;
	if (esz != 128 || nent > 128 || !nent || last < 2048 || last > 0xffffffffu)
		return 3;
	uint64_t first = last - 1023;
	if (read_lun(0, elba, (nent * 128 + BLOCK - 1) / BLOCK, ents))
		return 4;
	for (uint32_t i = 0; i < nent; i++) {
		const uint8_t *e = ents + i * 128;
		uint64_t s = le64(e + 32), t = le64(e + 40);
		if (s && !(t < first || s > last))
			return 5;	/* a partition covers it: never write there */
	}
	*lba_out = (uint32_t)first;
	return 0;
}

int ufs_bootmem_read(void *block)
{
	uint32_t lba;
	if (bootmem_lba(&lba))
		return 1;
	return read_lun(0, lba, 1, block) ? 2 : 0;
}

int ufs_bootmem_write(const void *block)
{
	uint32_t lba;
	if (bootmem_lba(&lba))
		return 1;
	const uint8_t *src = block;
	for (unsigned i = 0; i < BLOCK; i++)
		data[i] = src[i];
	uint8_t cdb[10] = { 0x2a, 0x08, lba >> 24, lba >> 16, lba >> 8, lba, 0, 0, 1, 0 };	/* WRITE(10) FUA, 1 block */
	uint32_t ocs, st;
	scsi_out = 1;
	return scsi(0, cdb, sizeof(cdb), data, BLOCK, &ocs, &st) ? 2 : 0;
}

/*
 * 2026-11-30: A/B slot "successful" for the slot ABL booted (boot_b: the selector's slot). ABL takes one retry from a
 * slot that is not marked successful at every boot and, at zero, marks it unbootable and starts the other slot:
 * Android marks its slot successful after each boot (boot control HAL), iOS never did, so after a few boots ABL
 * fell back to slot A. The shim marks boot_b successful (and clears unbootable) in both GPT copies of its LUN, only
 * when the flags need it, and only in a GPT whose header and entry CRCs check out (gpt.c). Writes: one entry block
 * and the header, primary then backup. Returns 0 already marked, 1 marked now, negative: not done (no write, or
 * -10 - stage when a write failed).
 */
int ufs_slot_rc = 0x7fffffff;	/* the last ufs_slot_successful() result, for the menu's diagnostics */
static uint32_t write_lun(uint8_t lun, uint32_t lba, uint32_t count, void *buf)
{
	/* FUA (2026-12-04): the Android path restarts right after its GPT write, and a write still in the device's
	 * cache was lost (ABL started slot b again) */
	uint8_t cdb[10] = { 0x2a, 0x08, lba >> 24, lba >> 16, lba >> 8, lba, 0, count >> 8, count, 0 };	/* WRITE(10) FUA */
	uint32_t ocs, st;
	scsi_out = 1;
	return scsi(lun, cdb, sizeof(cdb), buf, count * BLOCK, &ocs, &st);
}

static int slot_one_copy(uint8_t lun, uint32_t hlba, const char *name, uint8_t *hdr, uint8_t *ents, uint64_t *alt,
    int fallback)
{
	if (read_lun(lun, hlba, 1, hdr))
		return -4;
	uint32_t nent = hdr[80] | hdr[81] << 8 | hdr[82] << 16, elba = (uint32_t)le64(hdr + 72);
	if (alt)
		*alt = le64(hdr + 32);
	if (nent == 0 || nent > 128 || !elba)
		return -1;
	uint32_t nblk = (nent * 128 + BLOCK - 1) / BLOCK;
	if (read_lun(lun, elba, nblk, ents))
		return -5;
	uint32_t idx = 0;
	int r = fallback ? gpt_mark_fallback(hdr, ents, name, &idx) : gpt_mark_successful(hdr, ents, name, &idx);
	if (r != 1)
		return r;
	uint32_t blk = idx * 128 / BLOCK;
	if (write_lun(lun, elba + blk, 1, ents + blk * BLOCK))
		return -11;
	if (write_lun(lun, hlba, 1, hdr))
		return -12;
	return 1;
}

/* SYNCHRONIZE CACHE(10), whole LUN: everything written is on the medium before a restart */
static uint32_t sync_lun(uint8_t lun)
{
	uint8_t cdb[10] = { 0x35, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
	uint32_t ocs, st;
	scsi_out = 0;
	return scsi(lun, cdb, sizeof(cdb), 0, 0, &ocs, &st);
}

static int slot_flags(const char *name, int fallback)
{
	static uint8_t hdr[BLOCK] __attribute__((aligned(4096)));
	static uint8_t ents[128 * 128] __attribute__((aligned(4096)));
	uint8_t lun;
	uint32_t first, last;
	if (ufs_find(name, &lun, &first, &last))
		return ufs_slot_rc = -3;
	uint64_t alt = 0;
	int p = slot_one_copy(lun, 1, name, hdr, ents, &alt, fallback);
	if (p < 0)
		return ufs_slot_rc = p;
	int b = alt > 1 && alt < 0xffffffffu ? slot_one_copy(lun, (uint32_t)alt, name, hdr, ents, 0, fallback) : -6;
	/* the backup is best effort: ABL reads the primary (and repairs the backup from it) */
	if ((p == 1 || b == 1) && sync_lun(lun))
		return ufs_slot_rc = -13;
	return ufs_slot_rc = p == 1 || b == 1 ? 1 : 0;
}

int ufs_slot_successful(const char *name)
{
	return slot_flags(name, 0);
}

/*
 * 2026-12-04: Android from the boot menu. Chain-loading boot_a from here ends in CrashDump before the kernel's first
 * log (also from slot a), and slot b's firmware (tz, hyp, aop, devcfg, qupfw, keymaster, xbl) is an older build than
 * the slot a set Android runs on. So the menu hands Android to ABL instead: boot_b unbootable, not successful, no
 * retries, then a restart; ABL falls back to slot a (as it did on its own before the shim marked boot_b successful)
 * and boots boot_a with slot a's firmware. Android sets slot b active again after it boots (hotdogg-bootmenu module),
 * and the shim's next start marks boot_b successful again.
 */
int ufs_slot_fallback(const char *name)
{
	return slot_flags(name, 1);
}

/*
 * 2026-12-04 diagnostics: copy a memory range into the boot menu's 4 MiB block (unallocated end of LUN 0), at block
 * slot (1..1023; block 0 is the menu memory), one 4 KiB block at a time with FUA. Returns 0 ok.
 */
int ufs_bootmem_dump(uint32_t slot, uintptr_t src, uint32_t len)
{
	uint32_t lba;
	if (!slot || bootmem_lba(&lba))
		return 1;
	uint32_t nblk = (len + BLOCK - 1) / BLOCK;
	if (slot + nblk > 1024)
		return 2;
	for (uint32_t b = 0; b < nblk; b++) {
		volatile const uint8_t *s = (volatile const uint8_t *)(src + (uintptr_t)b * BLOCK);
		uint32_t n = len - b * BLOCK < BLOCK ? len - b * BLOCK : BLOCK;
		for (uint32_t i = 0; i < BLOCK; i++)
			data[i] = i < n ? s[i] : 0;
		uint32_t l = lba + slot + b;
		uint8_t cdb[10] = { 0x2a, 0x08, l >> 24, l >> 16, l >> 8, l, 0, 0, 1, 0 };
		uint32_t ocs, st;
		scsi_out = 1;
		if (scsi(0, cdb, sizeof(cdb), data, BLOCK, &ocs, &st))
			return 3;
	}
	return 0;
}
