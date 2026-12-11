#pragma once
#include <stdint.h>

struct menu_entry {
	const char *title;	/* large, e.g. "iOS 16" */
	const char *detail;	/* small line under it */
	int enabled;		/* disabled entries are drawn dim and skipped */
	const uint8_t *icon;	/* MENU_ICON x MENU_ICON RGB picture (shim/art.S), drawn instead of the text; 0 = text */
	int small;		/* a small button in the bottom right corner (Restart, Power off), title only */
};

#define MENU_ICON	600
extern const uint8_t menu_icon_ios27[], menu_icon_macos27[], menu_icon_android[];

/*
 * Draw the boot menu and return the chosen index. sel = preselected entry; the menu
 * boots it after timeout_ms (0 = wait for a key) unless a key is pressed first.
 */
int menu_choose(const struct menu_entry *e, int n, int sel, unsigned timeout_ms);

/* Black screen with the chosen OS's picture (MENU_ICON, shim/art.S) in the centre; 0 = black only. */
void menu_booting(const uint8_t *icon);
/* The boot picture (tools/mkbootpic.py) centred on black; 0 if the build has none (then use menu_booting). */
int menu_bootpic(void);

/*
 * 2026-12-11 (Relish): the boot Options screen: one row per option with a switch, then Done. Volume up / down to move,
 * power to switch (or Done), or tap. Changes `on` in place; returns when Done is chosen.
 */
struct menu_opt {
	const char *label;	/* e.g. "Verbose boot" */
	const char *note;	/* small line under it ("iOS only"), or "" */
	int on;
};
void menu_options(struct menu_opt *o, int n);
