/*
 * Minimal text console on the ABL splash framebuffer. With the MMU off
 * every access is Device memory, so stay aligned (-mstrict-align).
 *
 * SDM670 panels (bonito sofef00, sargo s6e3fa7) are MIPI DSI command mode.
 * What the sargo labs established (NOTES.md, 2026-11-27):
 *  - Layout: VIG0 fetches 1080x2220, 4 bytes/pixel, stride 4320 from
 *    0x9c000000. con_init reads it back from CTL0 and the staged pipe; never
 *    read an unstaged SSPP (it hangs the bus).
 *  - ABL normally leaves PP0 autorefresh on (PP_AUTOREFRESH_CONFIG =
 *    0x80000001): the engine re-sends the buffer on every panel TE and the
 *    DSI FIFO status is clean.
 *  - A CTL_START in that state yields one frame and then DSI FIFO underflows
 *    (CMD_MDP + all HS lanes) on every later frame; FLUSH, PREPARE, clearing
 *    errors, a DSI soft reset and re-arming autorefresh did not recover it.
 *    Linux never issues CTL_START while autorefresh is on
 *    (sde_encoder_phys_cmd_trigger_start).
 * So this console never kicks: it relies on autorefresh, enabling it if ABL
 * left it off. con_kick_now() remains only as a one-shot last resort.
 */
#include "console.h"
#include "font.h"

#define SCALE           3
#define CH_W            (8 * SCALE)
#define CH_H            (16 * SCALE)
#define MARGIN          24
#define LABEL_COLS      8

/* SSPP register offsets (Linux sde_hw_sspp.c) */
#define SSPP_SRC_SIZE		0x00	/* h << 16 | w */
#define SSPP_SRC0_ADDR		0x14
#define SSPP_SRC_YSTRIDE0	0x24	/* plane 0 stride in bits 15:0 */
#define SSPP_SRC_FORMAT		0x30	/* bits 10:9 = bytes per pixel - 1 */

#define PP0_AUTOREFRESH		(SDE_MDP_BASE + 0x71030)
#define MDP_INTR_STATUS		(SDE_MDP_BASE + 0x1014)
#define MDP_INTR_CLEAR		(SDE_MDP_BASE + 0x1018)
#define INTR_PP0_DONE		(1U << 8)
#define INTR_PP0_AUTOREFRESH	(1U << 20)
#define DSI0_FIFO_STATUS	0x0ae9400cUL
/* CMD_MDP underflow (7), DLN0-3 HS FIFO overflow/underflow (18/19, 22/23, 26/27, 30/31) */
#define DSI_FIFO_ERRORS		0xcccc0080U

uintptr_t fb_base = FB_BASE_DEFAULT;
uint32_t fb_w = FB_W_DEFAULT, fb_h = FB_H_DEFAULT;
uint32_t fb_stride = FB_STRIDE_DEFAULT, fb_bpp = FB_BPP_DEFAULT;
int fb_detected;
struct sspp_state sspp[SDE_NUM_SSPP];
uint32_t ctl0_regs[5];

static uint32_t con_bg;
static int row;

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static void delay_ticks(uint64_t ticks)
{
	uint64_t start, now;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(start));
	do
		__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(now));
	while (now - start < ticks);
}

static uint64_t cntfrq(void)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	return f ? f : 19200000;
}

void con_delay_ms(unsigned ms)
{
	delay_ticks(cntfrq() / 1000 * ms);
}

/* Off by default: a CTL_START breaks the autorefresh stream (see the header). */
int con_kick_enabled;

void con_kick(void)
{
	if (!con_kick_enabled)
		return;
	con_kick_now();
}

void con_kick_now(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
	wr32(SDE_CTL0_START, 1);
	__asm__ volatile("dsb sy" ::: "memory");
	delay_ticks(cntfrq() / 50);	/* 20 ms: one 60 Hz command-mode transfer */
}

uint32_t con_autorefresh_on(void)
{
	uint32_t was = rd32(PP0_AUTOREFRESH);
	if (!(was & (1U << 31))) {
		/* every TE (frame_count 1), as Linux setup_autorefresh; no CTL_START */
		wr32(PP0_AUTOREFRESH, (1U << 31) | 1);
		__asm__ volatile("dsb sy" ::: "memory");
	}
	return was;
}

int con_live_check(uint32_t *intr, uint32_t *fifo)
{
	/* The sticky "PP0 autorefresh done" status must come back after a clear. */
	wr32(MDP_INTR_CLEAR, INTR_PP0_DONE | INTR_PP0_AUTOREFRESH);
	__asm__ volatile("dsb sy" ::: "memory");
	con_delay_ms(250);
	*intr = rd32(MDP_INTR_STATUS);
	*fifo = rd32(DSI0_FIFO_STATUS);
	return (*intr & INTR_PP0_AUTOREFRESH) && !(*fifo & DSI_FIFO_ERRORS);
}

static inline void put_px(uint32_t x, uint32_t y, uint32_t c)
{
	uintptr_t p = fb_base + (uintptr_t)y * fb_stride + (uintptr_t)x * fb_bpp;
	if (fb_bpp == 4) {
		*(volatile uint32_t *)p = c;
	} else {
		volatile uint8_t *b = (volatile uint8_t *)p;
		b[0] = (uint8_t)c;
		b[1] = (uint8_t)(c >> 8);
		b[2] = (uint8_t)(c >> 16);
	}
}

/*
 * CTL_LAYER blend-stage fields for the SDM670 pipes, in qcom,sde-sspp-off
 * order (Linux sde_hw_ctl_setup_blendstage): VIG0 [2:0], VIG1 [5:3],
 * DMA0 [20:18], DMA1 [23:21] of CTL_LAYER(lm); DMA2 [3:0] of CTL_LAYER_EXT2(lm).
 * Nonzero = staged on that mixer.
 */
static uint32_t pipe_stage(int i, uint32_t layer, uint32_t ext2)
{
	if (i == 0)
		return layer & 7;
	if (i == 1)
		return (layer >> 3) & 7;
	if (i == 2)
		return (layer >> 18) & 7;
	if (i == 3)
		return (layer >> 21) & 7;
	return ext2 & 0xf;
}

void con_init(void)
{
	/* Which pipes does CTL0 stage? Reads only; nothing is drawn or kicked here. */
	ctl0_regs[0] = rd32(SDE_CTL0_BASE + 0x00);	/* CTL_LAYER(LM0) */
	ctl0_regs[1] = rd32(SDE_CTL0_BASE + 0x04);	/* CTL_LAYER(LM1) */
	ctl0_regs[2] = rd32(SDE_CTL0_BASE + 0x14);	/* CTL_TOP */
	ctl0_regs[3] = rd32(SDE_CTL0_BASE + 0x40);	/* CTL_LAYER_EXT(LM0) */
	ctl0_regs[4] = rd32(SDE_CTL0_BASE + 0x70);	/* CTL_LAYER_EXT2(LM0) */

	/* Read only the staged pipes. */
	static const uint32_t off[SDE_NUM_SSPP] = { 0x5000, 0x7000, 0x25000, 0x27000, 0x29000 };
	uint32_t layers = ctl0_regs[0] | ctl0_regs[1];
	for (int i = 0; i < SDE_NUM_SSPP; i++) {
		sspp[i].off = off[i];
		sspp[i].stage = pipe_stage(i, layers, ctl0_regs[4]);
		if (!sspp[i].stage)
			continue;
		uintptr_t b = SDE_MDP_BASE + off[i];
		sspp[i].size = rd32(b + SSPP_SRC_SIZE);
		sspp[i].addr = rd32(b + SSPP_SRC0_ADDR);
		sspp[i].ystride = rd32(b + SSPP_SRC_YSTRIDE0);
		sspp[i].format = rd32(b + SSPP_SRC_FORMAT);
	}

	/* Adopt the first plausible staged pipe; its address may be an SMMU IOVA. */
	for (int i = 0; i < SDE_NUM_SSPP && !fb_detected; i++) {
		uint32_t w = sspp[i].size & 0xffff, h = sspp[i].size >> 16;
		uint32_t bpp = ((sspp[i].format >> 9) & 3) + 1;
		uint32_t stride = sspp[i].ystride & 0xffff;
		uintptr_t a = sspp[i].addr;
		if (!sspp[i].stage)
			continue;
		if (w < 720 || w > 1440 || h < 1280 || h > 3200 || (bpp != 3 && bpp != 4) || stride < w * bpp)
			continue;
		int in_splash = a >= FB_BASE_DEFAULT && a < FB_BASE_DEFAULT + FB_REGION_SIZE;
		uintptr_t base = in_splash ? a : FB_BASE_DEFAULT;
		if ((uint64_t)stride * h > FB_BASE_DEFAULT + FB_REGION_SIZE - base)
			continue;
		fb_base = base;
		fb_w = w;
		fb_h = h;
		fb_bpp = bpp;
		fb_stride = stride;
		fb_detected = in_splash ? 1 : 2;
	}
}

void con_clear(uint32_t bg)
{
	for (uint32_t y = 0; y < fb_h; y++)
		for (uint32_t x = 0; x < fb_w; x++)
			put_px(x, y, bg);
	con_bg = bg;
	row = 0;
	con_kick();
}

static void put_char(int col, char ch, uint32_t fg)
{
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	uint32_t x0 = MARGIN + col * CH_W, y0 = MARGIN + row * CH_H;
	if (x0 + CH_W > fb_w || y0 + CH_H > fb_h)
		return;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : con_bg;
			for (int sy = 0; sy < SCALE; sy++)
				for (int sx = 0; sx < SCALE; sx++)
					put_px(x0 + gx * SCALE + sx, y0 + gy * SCALE + sy, c);
		}
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

void con_skip(void)
{
	row++;
}

void con_set_row(int r)
{
	row = r;
}

int con_get_row(void)
{
	return row;
}

void con_str(const char *label, const char *s)
{
	put_str(0, label, YELLOW);
	put_str(LABEL_COLS, s, WHITE);
	row++;
	con_kick();
}

void con_hex(const char *label, uint64_t v)
{
	char buf[17];
	fmt_hex(buf, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9];
	int col = put_str(0, label, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, YELLOW);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	if (b) {
		col = put_str(col + 1, b, YELLOW);
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
	}
	row++;
	con_kick();
}

void con_report(void)
{
	con_hex2("CTL0", "lm0=", ctl0_regs[0], "lm1=", ctl0_regs[1]);
	con_hex2("CTL0", "top=", ctl0_regs[2], "ext2=", ctl0_regs[4]);
	char label[] = "SSPP0";
	for (int i = 0; i < SDE_NUM_SSPP; i++) {
		label[4] = '0' + i;
		if (!sspp[i].stage) {
			con_str(label, "not staged, not read");
			continue;
		}
		con_hex2(label, "size=", sspp[i].size, "addr=", sspp[i].addr);
		con_hex2("", "strd=", sspp[i].ystride, "fmt=", sspp[i].format);
	}
	con_hex2("FB", "base=", (uint32_t)fb_base, "found=", fb_detected);
	con_hex2("FB", "w=", fb_w, "h=", fb_h);
	con_hex2("FB", "stride=", fb_stride, "bpp=", fb_bpp);
}
