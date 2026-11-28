/*
 * Minimal text console on the ABL splash framebuffer. With the MMU off
 * every access is Device memory, so stay aligned (-mstrict-align).
 *
 * SDM670 panels (bonito sofef00, sargo s6e3fa7) are MIPI DSI command mode:
 * the panel only shows new pixels after SDE CTL0 START (0x0ae0201c) pushes
 * a frame. Probe 1 (uefi/probes/shim-probe.S) proved that write refreshes
 * the sargo panel from this environment.
 *
 * The buffer's stride and bytes per pixel are not guessed: con_init reads
 * them from the SDE source pipe (SSPP) ABL left fetching the splash.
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

uintptr_t fb_base = FB_BASE_DEFAULT;
uint32_t fb_w = FB_W_DEFAULT, fb_h = FB_H_DEFAULT;
uint32_t fb_stride = FB_W_DEFAULT * FB_BPP_DEFAULT, fb_bpp = FB_BPP_DEFAULT;
int fb_detected;
struct sspp_state sspp[SDE_NUM_SSPP];

static uint32_t con_bg;
static int row;

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }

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

void con_kick(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)SDE_CTL0_START = 1;
	__asm__ volatile("dsb sy" ::: "memory");
	delay_ticks(cntfrq() / 50);	/* 20 ms: one 60 Hz command-mode transfer */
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

void con_init(void)
{
	/* 1. Format-agnostic alive marker: every byte 0xff is white in any layout. */
	volatile uint64_t *f = (volatile uint64_t *)FB_BASE_DEFAULT;
	for (uint64_t i = 0; i < (uint64_t)FB_W_DEFAULT * 2220 * 4 / 8; i++)
		f[i] = ~0ULL;
	con_kick();

	/* 2. Read every source pipe; adopt the one that fetches from the splash region. */
	static const uint32_t off[SDE_NUM_SSPP] = { 0x5000, 0x7000, 0x25000, 0x27000, 0x29000 };
	for (int i = 0; i < SDE_NUM_SSPP; i++) {
		uintptr_t b = SDE_MDP_BASE + off[i];
		sspp[i].off = off[i];
		sspp[i].size = rd32(b + SSPP_SRC_SIZE);
		sspp[i].addr = rd32(b + SSPP_SRC0_ADDR);
		sspp[i].ystride = rd32(b + SSPP_SRC_YSTRIDE0);
		sspp[i].format = rd32(b + SSPP_SRC_FORMAT);
	}
	for (int i = 0; i < SDE_NUM_SSPP && !fb_detected; i++) {
		uint32_t w = sspp[i].size & 0xffff, h = sspp[i].size >> 16;
		uint32_t bpp = ((sspp[i].format >> 9) & 3) + 1;
		uint32_t stride = sspp[i].ystride & 0xffff;
		uintptr_t a = sspp[i].addr;
		if (a < FB_BASE_DEFAULT || a >= FB_BASE_DEFAULT + FB_REGION_SIZE)
			continue;	/* not the splash buffer (or an SMMU IOVA) */
		if (w < 720 || w > 1440 || h < 1280 || h > 3200 || (bpp != 3 && bpp != 4) || stride < w * bpp)
			continue;
		if ((uint64_t)stride * h > FB_BASE_DEFAULT + FB_REGION_SIZE - a)
			continue;
		fb_base = a;
		fb_w = w;
		fb_h = h;
		fb_bpp = bpp;
		fb_stride = stride;
		fb_detected = 1;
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
	char label[] = "SSPP0";
	for (int i = 0; i < SDE_NUM_SSPP; i++) {
		label[4] = '0' + i;
		con_hex2(label, "size=", sspp[i].size, "addr=", sspp[i].addr);
		con_hex2("", "strd=", sspp[i].ystride, "fmt=", sspp[i].format);
	}
	con_hex2("FB", "base=", (uint32_t)fb_base, "found=", fb_detected);
	con_hex2("FB", "w=", fb_w, "h=", fb_h);
	con_hex2("FB", "stride=", fb_stride, "bpp=", fb_bpp);
}
