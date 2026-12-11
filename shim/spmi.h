#pragma once
#include <stdint.h>
/* PMIC arbiter v5 access, EE0, MMU off. Returns 0 on success. */
int pon_set_reboot_bootloader(void);
/* Any PON restart reason (enum pon_restart_reason: 1 recovery, 2 bootloader), stored in PON_SOFT_RB_SPARE[7:1]. */
int pon_set_reboot_reason(uint8_t reason);
#define PON_REASON_RECOVERY	0x01
