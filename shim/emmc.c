/*
 * eMMC host and card bring-up for SDM670 (Pixel 3a sargo / 3a XL bonito).
 *
 * ABL resets the sdhci-msm v5 host (hc_mem 0x7c4000) before it jumps to the
 * kernel: POWER_CONTROL 0, HOST_CONTROL 0, SD clock gated, no interrupt
 * status enables (sargo, 2026-11-28: XNU's first read timed out with no
 * status bit set). The GCC SDCC1 clocks are left running at the HS400 rate.
 * A reset host means the card has to be identified again, so this redoes
 * the power-up the Linux driver does (msm-4.9 sdhci-msm.c, offsets
 * sdhci_msm_offset_mci_removed) and the standard eMMC identification:
 *
 *   vendor spec POR value, power-control handshake, card clock 400 kHz from
 *   XO, CMD0, CMD1 (sector mode), CMD2, CMD3 (RCA 1), CMD7, then 19.2 MHz
 *   (XO, legacy timing, no DLL/tuning needed) and an 8-bit bus (CMD6
 *   BUS_WIDTH, a volatile EXT_CSD field).
 *
 * It then reads the GPT to prove the data path and leaves the host in that
 * state for XNU's read-only driver (bsd/dev/bonito_sdhci.c), which only
 * issues CMD17/CMD18. Nothing here writes user data or any persistent card
 * setting.
 */
#include <stdint.h>
#include "console.h"
#include "emmc.h"

#define HC              0x007c4000UL
#define GCC_SDCC1       0x00126000UL    /* GCC 0x100000 + 0x26000 */

/* GCC SDCC1 apps clock RCG (clk_rcg2: CMD, CFG, M, N, D) */
#define RCG_CMD         0x28
#define RCG_CFG         0x2c
#define RCG_M           0x30
#define RCG_N           0x34
#define RCG_D           0x38
#define RCG_SRC_XO      0u
#define RCG_SRC_GPLL0   1u              /* GPLL0_OUT_MAIN, 600 MHz (gcc_parent_map_7) */

/* SD Host Controller registers */
#define BLOCK_SIZE      0x04
#define BLOCK_COUNT     0x06
#define ARGUMENT        0x08
#define TRANSFER_MODE   0x0c
#define COMMAND         0x0e
#define RESPONSE        0x10
#define BUFFER          0x20
#define PRESENT_STATE   0x24
#define HOST_CONTROL    0x28
#define POWER_CONTROL   0x29
#define CLOCK_CONTROL   0x2c
#define TIMEOUT_CONTROL 0x2e
#define INT_STATUS      0x30
#define INT_ENABLE      0x34
#define SIGNAL_ENABLE   0x38

/* sdhci-msm v5 vendor registers (in hc_mem) */
#define PWRCTL_STATUS   0x240
#define PWRCTL_MASK     0x244
#define PWRCTL_CLEAR    0x248
#define PWRCTL_CTL      0x24c
#define DLL_CONFIG      0x200
#define DLL_RST         (1u << 30)
#define DLL_PDN         (1u << 29)
#define VENDOR_SPEC     0x20c
#define VENDOR_SPEC3    0x250
#define VENDOR_SPEC_POR 0xa1cu
#define IO_PAD_PWR_SWITCH_EN    (1u << 15)
#define IO_PAD_PWR_SWITCH       (1u << 16)
#define FIFO_ALT_EN             (1u << 10)
#define PWRSAVE_DLL             (1u << 3)

#define RSP_NONE        0x00
#define RSP_R1          0x1a    /* 48 bits, CRC and index checked */
#define RSP_R1B         0x1b
#define RSP_R2          0x09    /* 136 bits, CRC checked */
#define RSP_R3          0x02    /* 48 bits, no checks (OCR) */
#define CMD_DATA        0x20

#define INT_CMD         (1u << 0)
#define INT_XFER        (1u << 1)
#define INT_BUF_RD      (1u << 5)
#define INT_ERRORS      0xffff8000u

#define RCA             1u

struct emmc_info emmc;
static uint32_t secbuf[32 * 512 / 4];

static inline uint32_t r32(uint32_t o) { return *(volatile uint32_t *)(HC + o); }
static inline uint16_t r16(uint32_t o) { return *(volatile uint16_t *)(HC + o); }
static inline uint8_t r8(uint32_t o) { return *(volatile uint8_t *)(HC + o); }
static inline void w32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(HC + o) = v; }
static inline void w16(uint32_t o, uint16_t v) { *(volatile uint16_t *)(HC + o) = v; }
static inline void w8(uint32_t o, uint8_t v) { *(volatile uint8_t *)(HC + o) = v; }
static inline uint32_t g32(uint32_t o) { return *(volatile uint32_t *)(GCC_SDCC1 + o); }
static inline void gw32(uint32_t o, uint32_t v) { *(volatile uint32_t *)(GCC_SDCC1 + o) = v; }

static uint64_t ticks(void)
{
	uint64_t t;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t));
	return t;
}

static uint64_t us_to_ticks(uint32_t us)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return (f ? f : 19200000) / 1000 * us / 1000;
}

static void udelay(uint32_t us)
{
	uint64_t end = ticks() + us_to_ticks(us) + 1;
	while (ticks() < end)
		;
}

/* Card clock = GCC SDCC1 apps RCG output (the SDHCI divider stays at 1). */
static int set_card_clock(uint32_t src, uint32_t div, uint32_t m, uint32_t n)
{
	uint16_t clk = r16(CLOCK_CONTROL);
	w16(CLOCK_CONTROL, clk & ~4u);                  /* gate SDCLK while switching */
	udelay(100);
	uint32_t cfg = (g32(RCG_CFG) & ~0x371fu) | (src << 8) | (2 * div - 1);
	if (n && m != n)
		cfg |= 2u << 12;                        /* dual-edge M/N mode */
	gw32(RCG_M, n ? m : 0);
	gw32(RCG_N, n ? (~(n - m) & 0xff) : 0);
	gw32(RCG_D, n ? (~n & 0xff) : 0);
	gw32(RCG_CFG, cfg);
	gw32(RCG_CMD, g32(RCG_CMD) | 1);                /* UPDATE */
	uint64_t end = ticks() + us_to_ticks(20000);
	while ((g32(RCG_CMD) & 1) && ticks() < end)
		;
	if (g32(RCG_CMD) & 1)
		return -1;
	w16(CLOCK_CONTROL, 1);                          /* internal clock on, divider 1 */
	end = ticks() + us_to_ticks(20000);
	while (!(r16(CLOCK_CONTROL) & 2) && ticks() < end)
		;
	w16(CLOCK_CONTROL, r16(CLOCK_CONTROL) | 4);     /* SDCLK on */
	udelay(1000);
	return (r16(CLOCK_CONTROL) & 2) ? 0 : -2;
}

/* Acknowledge the vendor power-control request POWER_CONTROL raises. */
static uint32_t pwrctl_ack(void)
{
	uint32_t st = 0;
	uint64_t end = ticks() + us_to_ticks(20000);
	while (!(st = r32(PWRCTL_STATUS) & 0xf) && ticks() < end)
		;
	if (st) {
		uint32_t ack = 0;
		w32(PWRCTL_CLEAR, st);
		if (st & 0x3)
			ack |= 1u << 0;                 /* BUS_SUCCESS */
		if (st & 0xc)
			ack |= 1u << 2;                 /* IO_SUCCESS */
		w32(PWRCTL_CTL, ack);
		__asm__ volatile("dsb sy" ::: "memory");
	}
	return st;
}

static int wait_int(uint32_t want, uint32_t timeout_us)
{
	uint64_t end = ticks() + us_to_ticks(timeout_us);
	for (;;) {
		uint32_t st = r32(INT_STATUS);
		if (st & INT_ERRORS) {
			emmc.err_status = st;
			return -1;
		}
		if (st & want)
			return 0;
		if (ticks() > end) {
			emmc.err_status = st;
			return -2;
		}
	}
}

static void reset_lines(void)
{
	w8(0x2f, 0x06);                                 /* SOFTWARE_RESET: CMD | DAT */
	uint64_t end = ticks() + us_to_ticks(100000);
	while ((r8(0x2f) & 0x06) && ticks() < end)
		;
	w32(INT_STATUS, 0xffffffffu);
}

static int cmd(uint32_t idx, uint32_t arg, uint32_t flags, uint32_t *resp)
{
	uint32_t inhibit = (flags & CMD_DATA) || flags == RSP_R1B ? 3 : 1;
	uint64_t end = ticks() + us_to_ticks(500000);
	while ((r32(PRESENT_STATE) & inhibit) && ticks() < end)
		;
	emmc.last_cmd = idx;
	if (r32(PRESENT_STATE) & inhibit) {
		emmc.err_status = r32(PRESENT_STATE);
		return -3;
	}
	w32(INT_STATUS, 0xffffffffu);
	w32(ARGUMENT, arg);
	if (!(flags & CMD_DATA))
		w16(TRANSFER_MODE, 0);
	w16(COMMAND, (uint16_t)((idx << 8) | flags));
	int rc = wait_int(INT_CMD, 1000000);
	if (rc) {
		reset_lines();
		return rc;
	}
	if (resp) {
		resp[0] = r32(RESPONSE);
		if (flags == RSP_R2) {
			resp[1] = r32(RESPONSE + 4);
			resp[2] = r32(RESPONSE + 8);
			resp[3] = r32(RESPONSE + 12);
		}
	}
	w32(INT_STATUS, INT_CMD);
	if (flags == RSP_R1B) {                         /* busy on DAT0 ends with transfer complete */
		rc = wait_int(INT_XFER, 2000000);
		if (rc) {
			reset_lines();
			return rc;
		}
		w32(INT_STATUS, INT_XFER);
	}
	return 0;
}

int emmc_read(uint32_t lba, uint32_t nblk, uint32_t *dst)
{
	w16(BLOCK_SIZE, 512);
	w16(BLOCK_COUNT, (uint16_t)nblk);
	w16(TRANSFER_MODE, nblk > 1 ? 0x36 : 0x10);    /* read; multi + count + auto CMD12 */
	int rc = cmd(nblk > 1 ? 18 : 17, lba, RSP_R1 | CMD_DATA, 0);
	if (rc)
		return rc;
	for (uint32_t b = 0; b < nblk; b++) {
		rc = wait_int(INT_BUF_RD, 1000000);
		if (rc) {
			reset_lines();
			return rc;
		}
		w32(INT_STATUS, INT_BUF_RD);
		for (int i = 0; i < 128; i++)
			dst[b * 128 + i] = r32(BUFFER);
	}
	rc = wait_int(INT_XFER, 1000000);
	if (rc) {
		reset_lines();
		return rc;
	}
	w32(INT_STATUS, 0xffffffffu);
	return 0;
}

static uint64_t le64(const volatile uint8_t *p)
{
	uint64_t v = 0;
	for (int i = 7; i >= 0; i--)
		v = v << 8 | p[i];
	return v;
}

static uint32_t le32(const volatile uint8_t *p)
{
	return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
}

static int find_userdata(void)
{
	const volatile uint8_t *s = (const volatile uint8_t *)secbuf;
	static const char sig[] = "EFI PART", want[] = "userdata";
	if (emmc_read(1, 1, secbuf))
		return -1;
	for (int i = 0; i < 8; i++)
		if (s[i] != (uint8_t)sig[i])
			return -2;
	uint64_t ent_lba = le64(s + 72);
	uint32_t n = le32(s + 80), size = le32(s + 84);
	if (size != 128 || n == 0 || n > 256 || ent_lba > 0xffffffffu)
		return -3;
	for (uint32_t base = 0; base < n; base += 128) {
		uint32_t left = n - base, nsec = left >= 128 ? 32 : (left * 128 + 511) / 512;
		if (emmc_read((uint32_t)ent_lba + base / 4, nsec, secbuf))
			return -4;
		for (uint32_t i = 0; i < 128 && base + i < n; i++) {
			const volatile uint8_t *e = s + i * 128;
			int match = 1;
			for (int c = 0; c < 9 && match; c++)       /* includes the terminating NUL */
				match = e[56 + 2 * c] == (uint8_t)want[c] && e[57 + 2 * c] == 0;
			if (match) {
				emmc.userdata_lba = le64(e + 32);
				emmc.userdata_sectors = le64(e + 40) - emmc.userdata_lba + 1;
				emmc.gpt_entries = n;
				return 0;
			}
		}
	}
	return -5;
}

/*
 * High-speed timing: 19.2 MHz legacy is the slowest mode the card has
 * (19 MB/s at best). SWITCH EXT_CSD[185] HS_TIMING = 1 allows 52 MHz with
 * no tuning; the host then gets its high-speed bit, the DLL held in reset
 * and powered down (not used below 100 MHz, as Linux sdhci-msm does) and
 * 50 MHz = GPLL0 600 MHz / 12. Proven by reading the GPT and 4 MiB of
 * userdata again at speed (the host checks every block's CRC); on any
 * error the host goes back to 19.2 MHz, where a card in high-speed timing
 * works too. HS_TIMING is volatile (gone at the next CMD0 / power cycle).
 * Returns nonzero only if the card can no longer be read at all.
 */
static int emmc_try_hs(void)
{
	uint32_t resp[4];

	emmc.dll = r32(DLL_CONFIG);
	if (cmd(6, 0x03b90100u, RSP_R1B, resp)) {       /* SWITCH: EXT_CSD[185] HS_TIMING = 1 */
		emmc.hs = -1;
		return find_userdata();
	}
	w32(DLL_CONFIG, r32(DLL_CONFIG) | DLL_RST);
	w32(DLL_CONFIG, r32(DLL_CONFIG) | DLL_PDN);
	w8(HOST_CONTROL, r8(HOST_CONTROL) | 0x04);      /* high speed enable */
	int ok = set_card_clock(RCG_SRC_GPLL0, 12, 0, 0) == 0;
	udelay(2000);
	ok = ok && cmd(13, RCA << 16, RSP_R1, resp) == 0 && !(resp[0] & (1u << 7));
	if (ok)
		emmc.status = resp[0];
	ok = ok && find_userdata() == 0;
	for (uint32_t i = 0; ok && i < 256; i++)        /* 4 MiB, 32 sectors at a time */
		ok = emmc_read((uint32_t)emmc.userdata_lba + i * 32, 32, secbuf) == 0;
	if (ok) {
		emmc.hs = 1;
		return 0;
	}
	reset_lines();
	w8(HOST_CONTROL, r8(HOST_CONTROL) & ~0x04);
	w32(DLL_CONFIG, emmc.dll);
	set_card_clock(RCG_SRC_XO, 1, 0, 0);
	udelay(2000);
	emmc.hs = -2;
	return find_userdata();
}

const char *emmc_bringup(int hs)
{
	uint32_t resp[4];
	int rc;

	emmc.pre_hc = r32(HOST_CONTROL);
	emmc.pre_clk = r32(CLOCK_CONTROL);
	emmc.pre_vs = r32(VENDOR_SPEC);
	emmc.pre_rcg = g32(RCG_CFG);

	/* Host: vendor spec power-on value, plain SDHCI FIFO, pad switch usable. */
	w32(VENDOR_SPEC, VENDOR_SPEC_POR);
	w32(VENDOR_SPEC3, r32(VENDOR_SPEC3) & ~(FIFO_ALT_EN | PWRSAVE_DLL));
	w32(VENDOR_SPEC, r32(VENDOR_SPEC) | IO_PAD_PWR_SWITCH_EN);
	uint32_t st = r32(PWRCTL_STATUS) & 0xf;         /* stale request from the reset */
	if (st) {
		w32(PWRCTL_CLEAR, st);
		w32(PWRCTL_CTL, ((st & 0x3) ? 1u : 0) | ((st & 0xc) ? 4u : 0));
	}
	w32(PWRCTL_MASK, 0xf);
	w32(SIGNAL_ENABLE, 0);
	w32(INT_ENABLE, 0xffff0033u);                   /* cmd, xfer, buffer ready + all errors */
	w32(INT_STATUS, 0xffffffffu);
	w8(TIMEOUT_CONTROL, 0x0e);
	w8(HOST_CONTROL, 0);                            /* 1-bit, default speed */

	/* Power: the caps offer 1.8 V only; regulators are left on by ABL. */
	w8(POWER_CONTROL, 0x0a | 0x01);
	emmc.pwrctl = pwrctl_ack();
	w32(VENDOR_SPEC, r32(VENDOR_SPEC) | IO_PAD_PWR_SWITCH);
	udelay(10000);

	/* 400 kHz for identification: XO / 12, M/N = 1/4 (Linux freq table). */
	if (set_card_clock(RCG_SRC_XO, 12, 1, 4))
		return "emmc: 400 kHz clock did not switch";
	udelay(2000);

	cmd(0, 0, RSP_NONE, 0);                         /* GO_IDLE_STATE */
	udelay(2000);
	uint32_t ocr = 0;
	for (int i = 0; i < 1000; i++) {                /* SEND_OP_COND: 1.8 V / 2.7-3.6 V, sector mode */
		rc = cmd(1, 0x40ff8080u, RSP_R3, &ocr);
		if (rc)
			return "emmc: CMD1 no response";
		if (ocr & 0x80000000u)
			break;
		udelay(1000);
	}
	emmc.ocr = ocr;
	if (!(ocr & 0x80000000u))
		return "emmc: card stayed busy in CMD1";
	if (cmd(2, 0, RSP_R2, resp))                    /* ALL_SEND_CID */
		return "emmc: CMD2 failed";
	emmc.cid[0] = resp[0];
	emmc.cid[1] = resp[1];
	emmc.cid[2] = resp[2];
	emmc.cid[3] = resp[3];
	if (cmd(3, RCA << 16, RSP_R1, resp))            /* SET_RELATIVE_ADDR */
		return "emmc: CMD3 failed";
	if (cmd(7, RCA << 16, RSP_R1B, resp))           /* SELECT_CARD */
		return "emmc: CMD7 failed";

	/* Legacy timing allows 26 MHz: run the card clock straight from XO. */
	if (set_card_clock(RCG_SRC_XO, 1, 0, 0))
		return "emmc: 19.2 MHz clock did not switch";
	if (cmd(6, 0x03b70200u, RSP_R1B, resp))         /* SWITCH: EXT_CSD[183] BUS_WIDTH = 8-bit */
		return "emmc: CMD6 bus width failed";
	w8(HOST_CONTROL, r8(HOST_CONTROL) | 0x20);      /* 8-bit data */
	if (cmd(13, RCA << 16, RSP_R1, resp))           /* SEND_STATUS */
		return "emmc: CMD13 failed";
	emmc.status = resp[0];
	if (resp[0] & (1u << 7))
		return "emmc: card rejected the bus width switch";

	rc = find_userdata();
	emmc.gpt_rc = rc;
	if (rc)
		return "emmc: GPT read failed";
	if (hs && emmc_try_hs())
		return "emmc: card lost after the high-speed attempt";
	emmc.ready = 1;
	return 0;
}

void emmc_report(void)
{
	con_hex2("EMMC was", "hc=", emmc.pre_hc, "clk=", emmc.pre_clk);
	con_hex2("EMMC was", "vs=", emmc.pre_vs, "rcg=", emmc.pre_rcg);
	con_hex2("EMMC", "pwrctl=", emmc.pwrctl, "ocr=", emmc.ocr);
	con_hex2("EMMC cid", "", emmc.cid[3], "", emmc.cid[2]);
	con_hex2("EMMC", "status=", emmc.status, "gpt=", (uint32_t)emmc.gpt_rc);
	if (emmc.ready) {
		con_hex2("USERDATA", "lba=", (uint32_t)emmc.userdata_lba, "sect=", (uint32_t)emmc.userdata_sectors);
		con_hex2("EMMC hs", "mode=", (uint32_t)emmc.hs, "dll was=", emmc.dll);
		con_hex2("EMMC now", "hc=", r32(HOST_CONTROL), "clk=", r32(CLOCK_CONTROL));
	} else {
		con_hex2("EMMC err", "cmd=", emmc.last_cmd, "int=", emmc.err_status);
		con_hex2("EMMC now", "ps=", r32(PRESENT_STATE), "clk=", r32(CLOCK_CONTROL));
	}
}
