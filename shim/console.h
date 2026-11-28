#pragma once
#include <stdint.h>

/*
 * Boot framebuffer = ABL's continuous-splash buffer (reserved-memory
 * cont_splash_region @ 0x9c000000, 36 MiB on bonito and sargo). Its real
 * geometry is read back from the display pipe ABL left running
 * (con_init); the defaults are only used if no pipe looks plausible.
 */
#define FB_BASE_DEFAULT	0x9c000000UL
#define FB_REGION_SIZE	0x2400000UL
#define FB_W_DEFAULT	1080
#ifndef FB_H_DEFAULT
#define FB_H_DEFAULT	2220		/* sargo; build with -DFB_H_DEFAULT=2160 for bonito */
#endif
/*
 * sargo, read back from the staged pipe (VIG0) in lab v5, 2026-11-27:
 * SRC_SIZE 0x08ac0438 (1080x2220), SRC0_ADDR 0x9c000000, YSTRIDE0 0x10e0
 * (4320, no padding), SRC_FORMAT 0x000237ff (4 bytes per pixel).
 */
#define FB_BPP_DEFAULT		4
#define FB_STRIDE_DEFAULT	4320

extern uintptr_t fb_base;
extern uint32_t fb_w, fb_h, fb_stride, fb_bpp;
extern int fb_detected;	/* 0 = defaults, 1 = pipe fetches the splash, 2 = pipe geometry, base assumed */

/* Kept for the loader and older code: now runtime values. */
#define FB_BASE		fb_base
#define FB_W		fb_w
#define FB_H		fb_h
#define FB_STRIDE	fb_stride
#define FB_BPP		fb_bpp

#define RED	0xffff0000U
#define BLUE	0xff0000a0U
#define WHITE	0xffffffffU
#define YELLOW	0xffffff00U
#define GREEN	0xff00ff00U
#define BLACK	0xff000000U

/* SDM670 SDE: MDP at 0x0ae00000, CTL0 START, the five source pipes. */
#define SDE_MDP_BASE	0x0ae00000UL
#define SDE_CTL0_BASE	0x0ae02000UL
#define SDE_CTL0_START	(SDE_CTL0_BASE + 0x1c)
#define SDE_NUM_SSPP	5

struct sspp_state {
	uint32_t off, stage, size, addr, ystride, format;
};
extern struct sspp_state sspp[SDE_NUM_SSPP];
/* CTL0 LAYER(LM0), LAYER(LM1), TOP, LAYER_EXT(LM0), LAYER_EXT2(LM0) */
extern uint32_t ctl0_regs[5];

/*
 * Read the layout from CTL0 and the pipe(s) it stages (never an unstaged
 * SSPP: that read hangs the bus). Draws nothing and never kicks.
 */
void con_init(void);
/* CTL_START. Gated (con_kick_enabled, default 0): see console.c for why. */
void con_kick(void);
void con_kick_now(void);
extern int con_kick_enabled;
/* Make sure PP0 autorefresh is on; returns the register value found. */
uint32_t con_autorefresh_on(void);
/* 1 if autorefresh frames complete and the DSI FIFOs are error free (takes 250 ms). */
int con_live_check(uint32_t *intr, uint32_t *fifo);
void con_delay_ms(unsigned ms);
void con_clear(uint32_t bg);
void con_skip(void);
void con_set_row(int r);
int con_get_row(void);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
/* Print the pipe table read by con_init. */
void con_report(void);
