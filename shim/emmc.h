#pragma once
#include <stdint.h>

struct emmc_info {
	uint32_t pre_hc, pre_clk, pre_vs, pre_rcg;	/* host state as ABL left it */
	uint32_t pwrctl;				/* PWRCTL_STATUS seen after power on */
	uint32_t ocr, cid[4], status;
	uint32_t last_cmd, err_status;
	int gpt_rc, ready;
	uint64_t userdata_lba, userdata_sectors;
	uint32_t gpt_entries;
};
extern struct emmc_info emmc;

/*
 * Power up the SDHCI host ABL left reset, identify and select the eMMC,
 * switch to 19.2 MHz / 8-bit and read the GPT. Returns 0, or a message.
 * Read-only as far as user data and persistent card settings go.
 */
const char *emmc_bringup(void);
/* Read nblk 512-byte sectors (PIO) into dst; 0 on success. */
int emmc_read(uint32_t lba, uint32_t nblk, uint32_t *dst);
/* Print what emmc_bringup found. */
void emmc_report(void);
