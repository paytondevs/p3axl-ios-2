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
 * sargo, 2026-11-27: filling exactly 1080 x 2220 x 4 bytes of 0xff left a
 * black strip at the bottom, so a line is wider than 4320 bytes and the
 * splash is not 24 bpp (that would need only 7.2 MB). 4 bytes per pixel with
 * TWRP's 4352-byte pitch (1088 px, 64-byte aligned) is the best guess.
 */
#define FB_BPP_DEFAULT		4
#define FB_STRIDE_DEFAULT	4352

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
 * Paint 16 MiB of the splash region white and refresh (format-agnostic
 * "alive" marker, like probe 1), then read CTL0's layer-mixer staging and
 * only the source pipes it stages, and pick the geometry. Reading an SSPP
 * that ABL left clock-gated hangs the bus (2026-11-27: reading all five
 * froze the first shim on its white screen). Progress shows as black bands
 * counted from the top: 1 = about to read CTL0, 2 = about to read the staged
 * pipes, 3 = done; then the screen clears to black for the status text.
 * Must run before anything else draws.
 */
void con_init(void);
void con_kick(void);			/* no-op while con_kick_enabled == 0 */
void con_kick_now(void);
extern int con_kick_enabled;
void con_kick_flush(void);			/* CTL_FLUSH (known blocks) then CTL_START */
void con_fill_raw(uint64_t bytes, uint64_t v);	/* fill from 0x9c000000, format-agnostic */
void con_hold_s(unsigned s);
void con_clear(uint32_t bg);
void con_skip(void);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
/* Print the pipe table read by con_init. */
void con_report(void);
