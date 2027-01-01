#pragma once
#include <stdint.h>

/*
 * 2026-12-11 (Relish): the image's settings, from its RELISHC1 entry (tools/mkrelishboot.py --config): text lines
 *   android=0|1                 the menu's Android entry (default 1)
 *   title.ios=..., title.macos=..., detail.ios=..., detail.macos=...
 *   recovery=WORDS              2026-12-31: the iOS payload can start as Relish Recovery with these boot-arg words
 *                               (they replace its own words with the same key; the Options screen's do not apply)
 *   opt=ID|Label|ios,macos|0|words...    a boot option: shown in the Options screen, default off (1 = on); its
 *                                        words are applied to the chosen OS's boot-args (loader.c args_merge)
 */
#define BOOTOPT_MAX	16
#define BOOTOPT_IOS	1u
#define BOOTOPT_MACOS	2u

struct bootopt {
	const char *id, *label, *words;
	unsigned osmask;
	int def;
};

struct bootopts {
	int present, android;
	const char *title_ios, *title_macos, *detail_ios, *detail_macos, *recovery;	/* 0 = the shim's own */
	int nopt;
	struct bootopt opt[BOOTOPT_MAX];
	uint16_t hash;		/* of the option ids, so a saved choice only applies to the same list */
};

void bootopts_parse(struct bootopts *b, const char *src, uint64_t n);
uint32_t bootopts_defaults(const struct bootopts *b);
/* The words of the options on in `mask` that apply to `os` (BOOTOPT_IOS / BOOTOPT_MACOS), space separated. */
void bootopts_words(const struct bootopts *b, uint32_t mask, unsigned os, char *out, int outlen);
