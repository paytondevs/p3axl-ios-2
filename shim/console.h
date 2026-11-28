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
#define FB_BPP_DEFAULT	3		/* 24-bpp RGB888, upstream's bonito guess */

extern uintptr_t fb_base;
extern uint32_t fb_w, fb_h, fb_stride, fb_bpp;
extern int fb_detected;			/* 1 = geometry read from an SDE pipe */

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
#define SDE_CTL0_START	0x0ae0201cUL
#define SDE_NUM_SSPP	5

struct sspp_state {
	uint32_t off, size, addr, ystride, format;
};
extern struct sspp_state sspp[SDE_NUM_SSPP];

/*
 * Paint the whole splash region white and refresh (format-agnostic "alive"
 * marker, like probe 1), then read the SDE source pipes and pick the
 * geometry. Must run before anything else draws.
 */
void con_init(void);
void con_kick(void);
void con_clear(uint32_t bg);
void con_skip(void);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
/* Print the pipe table read by con_init. */
void con_report(void);
