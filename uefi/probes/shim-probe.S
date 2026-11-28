/*
 * Earliest bring-up probe: replaces the Mu-Silicium BootShim code (the ARM64
 * Image header at 0x00-0x3f is kept, so ABL sees the same Image). ABL jumps
 * here at EL1 with the MMU and data cache off.
 *
 *   1. fill the continuous-splash buffer (0x9c000000) with 0xff: white in any
 *      24/32 bpp layout, covering 1080x2220x4 bytes
 *   2. write SDE_CTL0_START (0x0ae0201c) every ~16 ms for 4 s
 *   3. PSCI SYSTEM_OFF (SMC, then HVC as a fallback)
 *
 * Phone powers off  => ABL handed control to our Image.
 * Screen white first => CTL0 START refreshes this command-mode panel.
 * Logo stays forever => ABL never ran this code (or it faulted at once).
 *
 * Position independent, no data, no relocations: assembled as a Mach-O
 * object on macOS and its __text copied out by uefi/sargo-probes.sh.
 */
	.text
	.globl	_start
	.p2align 2
_start:
	msr	daifset, #0xf

	movz	x0, #0x9c00, lsl #16		/* splash base 0x9c000000 */
	movz	x1, #0x5680
	movk	x1, #0x92, lsl #16		/* 0x925680 = 1080 * 2220 * 4 */
	mov	x2, #-1
1:	stp	x2, x2, [x0], #16
	subs	x1, x1, #16
	b.hi	1b
	dsb	sy

	movz	x3, #0x201c
	movk	x3, #0xae0, lsl #16		/* SDE_CTL0_START */
	mrs	x5, cntfrq_el0
	cbnz	x5, 2f
	movz	x5, #0xf800
	movk	x5, #0x124, lsl #16		/* 19.2 MHz if ABL left CNTFRQ 0 */
2:	lsl	x7, x5, #2			/* 4 s */
	lsr	x8, x5, #6			/* ~15.6 ms */
	mrs	x9, cntpct_el0
3:	mov	w4, #1
	str	w4, [x3]
	dsb	sy
	mrs	x10, cntpct_el0
4:	mrs	x11, cntpct_el0
	sub	x12, x11, x10
	cmp	x12, x8
	b.lo	4b
	sub	x12, x11, x9
	cmp	x12, x7
	b.lo	3b

	movz	x0, #0x0008
	movk	x0, #0x8400, lsl #16		/* PSCI_SYSTEM_OFF */
	smc	#0
	movz	x0, #0x0008
	movk	x0, #0x8400, lsl #16
	hvc	#0
5:	wfi
	b	5b
