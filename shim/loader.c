/*
 * Milestone 4: act as iBoot for xnu.
 *
 * mkpayload.py already resolved the kernel's chained fixups and built the
 * ADT, so this only has to: find the payload in the ABL ramdisk, copy the
 * segments to phys_base + (vmaddr - virt_base), place the ADT and
 * boot_args behind the kernel, and jump to the entry point with the MMU
 * and caches off, x0 = boot_args (physical).
 */
#include <stdint.h>
#include "console.h"
#include "fdt.h"
#include "loader.h"
#include "emmc.h"

#define BOOT_LINE_LENGTH	608
#define PAGE_16K		0x4000UL

struct payload_seg {
	uint64_t vmaddr, vmsize, file_off, file_size;
};

struct payload {
	char magic[8];
	uint32_t version, nsegs;
	uint64_t virt_base, entry_va, adt_off, adt_size, kernel_end;
	uint64_t phys_base, mem_size;
	char cmdline[BOOT_LINE_LENGTH];
	struct payload_seg segs[];
};

/* pexpert/pexpert/arm64/boot.h, Revision/Version 2 */
struct boot_video {
	uint64_t v_baseAddr, v_display, v_rowBytes, v_width, v_height, v_depth;
};

struct boot_args {
	uint16_t Revision, Version;
	uint64_t virtBase, physBase, memSize, topOfKernelData;
	struct boot_video Video;
	uint32_t machineType;
	uint64_t deviceTreeP;
	uint32_t deviceTreeLength;
	char CommandLine[BOOT_LINE_LENGTH];
	uint64_t bootFlags, memSizeActual;
};

_Static_assert(__builtin_offsetof(struct payload, segs) == 0x2a8, "payload header layout");
_Static_assert(__builtin_offsetof(struct boot_args, Video) == 40, "boot_args layout");
_Static_assert(__builtin_offsetof(struct boot_args, CommandLine) == 108, "boot_args layout");
_Static_assert(sizeof(struct boot_args) == 736, "boot_args layout");

/* MMU off: everything is Device memory, so copy in aligned 8-byte words. */
static void copy64(uintptr_t dst, uintptr_t src, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	volatile const uint64_t *s = (volatile const uint64_t *)src;
	for (uint64_t i = 0; i < (n + 7) / 8; i++)
		d[i] = s[i];
}

static void zero64(uintptr_t dst, uint64_t n)
{
	volatile uint64_t *d = (volatile uint64_t *)dst;
	for (uint64_t i = 0; i < n / 8; i++)
		d[i] = 0;
}

static int magic_ok(const char *m)
{
	static const char want[] = "SWEETXNU";
	for (int i = 0; i < 8; i++)
		if (m[i] != want[i])
			return 0;
	return 1;
}

typedef void (*xnu_entry_t)(uint64_t boot_args_pa);

/* Does the NUL-terminated boot-args string contain this exact substring? */
static int has_word(const char *s, const char *w)
{
	for (; *s; s++) {
		int i = 0;
		while (w[i] && s[i] == w[i])
			i++;
		if (!w[i])
			return 1;
	}
	return 0;
}

/*
 * ABL places the boot ramdisk (our payload) wherever it likes; on sargo a
 * 30 MB one lands at 0xb0000000, inside the XNU window. Move it to free RAM
 * right above the window first: 0xf0000000 for the default window (the
 * 64 MiB the UEFI path also used for its XNUP container), 0x1_70000000 for
 * tools/mkadt.py --bigmem. Both are below the top of RAM (0x1_7e2c0000) by
 * more than PAYLOAD_RELOC_MAX; the shim runs with the MMU off, so addresses
 * above 4G need nothing special.
 */
#define PAYLOAD_RELOC_MAX	0x4000000UL
#define RAM_TOP			0x17e2c0000UL

static inline uint32_t rd32(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr32(uintptr_t a, uint32_t v) { *(volatile uint32_t *)a = v; }

static int name_is(uintptr_t field, const char *want, uint32_t max)
{
	uint32_t i = 0;
	for (; i < max && want[i]; i++)
		if (*(volatile const char *)(field + i) != want[i])
			return 0;
	return i == max || *(volatile const char *)(field + i) == 0;
}

/* ADT node = {u32 nprops, u32 nchildren, props, children}; prop = {char name[32], u32 len, value padded to 4}. */
static uintptr_t adt_prop(uintptr_t node, const char *name, uint32_t *len)
{
	uint32_t np = rd32(node);
	uintptr_t p = node + 8;
	for (uint32_t i = 0; i < np; i++) {
		uint32_t l = rd32(p + 32) & 0x7fffffff;
		if (name_is(p, name, 32)) {
			*len = l;
			return p + 36;
		}
		p += 36 + ((l + 3) & ~3U);
	}
	return 0;
}

static uintptr_t adt_skip(uintptr_t node)
{
	uint32_t np = rd32(node), nc = rd32(node + 4);
	uintptr_t p = node + 8;
	for (uint32_t i = 0; i < np; i++)
		p += 36 + (((rd32(p + 32) & 0x7fffffff) + 3) & ~3U);
	for (uint32_t i = 0; i < nc; i++)
		p = adt_skip(p);
	return p;
}

/* Depth-first search for the node whose "name" property is want. */
static uintptr_t adt_find(uintptr_t node, const char *want)
{
	uint32_t len;
	uintptr_t v = adt_prop(node, "name", &len);
	if (v && name_is(v, want, len))
		return node;
	uint32_t np = rd32(node), nc = rd32(node + 4);
	uintptr_t p = node + 8;
	for (uint32_t i = 0; i < np; i++)
		p += 36 + (((rd32(p + 32) & 0x7fffffff) + 3) & ~3U);
	for (uint32_t i = 0; i < nc; i++) {
		uintptr_t hit = adt_find(p, want);
		if (hit)
			return hit;
		p = adt_skip(p);
	}
	return 0;
}

static void adt_set_u32(uintptr_t node, const char *name, uint32_t v)
{
	uint32_t len;
	uintptr_t p = adt_prop(node, name, &len);
	if (p && len == 4)
		wr32(p, v);
}

/* XNU's fbcon (patches 0003/0085) reads sweet-fbcon; keep it in step with the pipe. */
static void adt_patch_fbcon(uintptr_t adt)
{
	uintptr_t n = adt_find(adt, "sweet-fbcon");
	if (!n) {
		con_str("ADT", "no sweet-fbcon node");
		return;
	}
	uint32_t len;
	uintptr_t reg = adt_prop(n, "reg", &len);
	if (reg && len == 16) {		/* u64 base, u64 size; only 4-byte aligned */
		wr32(reg, (uint32_t)FB_BASE);
		wr32(reg + 4, (uint32_t)((uint64_t)FB_BASE >> 32));
	}
	adt_set_u32(n, "width", FB_W);
	adt_set_u32(n, "height", FB_H);
	adt_set_u32(n, "stride", FB_STRIDE);
	adt_set_u32(n, "bits-per-pixel", FB_BPP * 8);
	uintptr_t bpp = adt_prop(n, "bits-per-pixel", &len);
	con_hex2("ADT", "fbcon h=", FB_H, "bpp=", bpp ? rd32(bpp) : 0);
}

const char *loader_boot(uintptr_t dtb)
{
	uint64_t rd_start, rd_end;

	if (!fdt_chosen_u64(dtb, "linux,initrd-start", &rd_start) ||
	    !fdt_chosen_u64(dtb, "linux,initrd-end", &rd_end))
		return "no initrd in /chosen";
	con_hex2("INITRD", "lo=", rd_start, "hi=", rd_end);
	shim_stage(1);

	const struct payload *p = (const struct payload *)rd_start;
	if (!magic_ok(p->magic))
		return "no SWEETXNU payload";
	if (p->version != 1 || (p->adt_off & 7) || (rd_start & 7))
		return "bad payload header";

	uint64_t pa_of_va_base = p->phys_base - p->virt_base;	/* pa = va + this */
	shim_stage(2);
	/*
	 * rd=emmcroot0: ABL leaves the eMMC host reset, and XNU's driver only
	 * reads, so power the host up and identify the card here first.
	 */
	if (has_word(p->cmdline, "rd=emmcroot0")) {
		/* emmchs=0 on the XNU command line keeps the card at 19.2 MHz. */
		const char *bad = emmc_bringup(!has_word(p->cmdline, "emmchs=0"));
		emmc_report();
		shim_stage(bad ? 10 : 11);
		if (bad)
			return bad;
	}
	con_hex2("PHYS", "base=", p->phys_base, "size=", p->mem_size);
	con_hex("VIRT", p->virt_base);
	con_hex("ENTRY", p->entry_va);

	/* The payload must not overlap where the kernel goes (nor its 1 MiB panic log). */
	uint64_t win_lo = p->phys_base, win_hi = p->phys_base + p->mem_size + 0x100000;
	if (rd_end > win_lo && rd_start < win_hi) {
		uint64_t n = rd_end - rd_start;
		uint64_t reloc = (win_hi + 0x1fffffUL) & ~0x1fffffUL;
		if (n > PAYLOAD_RELOC_MAX || reloc + PAYLOAD_RELOC_MAX > RAM_TOP)
			return "ramdisk overlaps kernel memory";
		con_hex2("MOVE", "from=", rd_start, "to=", reloc);
		copy64(reloc, rd_start, n);
		rd_start = reloc;
		rd_end = reloc + n;
		p = (const struct payload *)rd_start;
	}

	for (uint32_t i = 0; i < p->nsegs; i++) {
		const struct payload_seg *s = &p->segs[i];
		uintptr_t dst = s->vmaddr + pa_of_va_base;
		copy64(dst, rd_start + s->file_off, s->file_size);
		if (s->vmsize > s->file_size)
			zero64(dst + ((s->file_size + 7) & ~7UL), s->vmsize - ((s->file_size + 7) & ~7UL));
	}
	con_hex2("SEGS", "n=", p->nsegs, "end=", p->kernel_end + pa_of_va_base);
	shim_stage(3);

	/* ADT, then boot_args, behind the kernel; everything below topOfKernelData is ours. */
	uintptr_t adt_pa = p->kernel_end + pa_of_va_base;
	copy64(adt_pa, rd_start + p->adt_off, p->adt_size);
	adt_patch_fbcon(adt_pa);
	uintptr_t ba_pa = (adt_pa + p->adt_size + PAGE_16K - 1) & ~(PAGE_16K - 1);
	uintptr_t top = ba_pa + PAGE_16K;

	zero64(ba_pa, PAGE_16K);
	volatile struct boot_args *ba = (volatile struct boot_args *)ba_pa;
	ba->Revision = 2;
	ba->Version = 2;
	ba->virtBase = p->virt_base;
	ba->physBase = p->phys_base;
	ba->memSize = p->mem_size;
	ba->topOfKernelData = top;
	ba->Video.v_baseAddr = FB_BASE;
	ba->Video.v_display = 1;
	ba->Video.v_rowBytes = FB_STRIDE;
	ba->Video.v_width = FB_W;
	ba->Video.v_height = FB_H;
	ba->Video.v_depth = FB_BPP * 8;
	ba->deviceTreeP = adt_pa - pa_of_va_base;	/* xnu reads it with the MMU on: a VA */
	ba->deviceTreeLength = (uint32_t)p->adt_size;
	for (int i = 0; i < BOOT_LINE_LENGTH; i++)
		ba->CommandLine[i] = p->cmdline[i];
	ba->memSizeActual = p->mem_size;
	con_hex2("BOOTARG", "pa=", ba_pa, "top=", top);
	shim_stage(4);

	uintptr_t entry_pa = p->entry_va + pa_of_va_base;
	con_hex("JUMP", entry_pa);
	/*
	 * A moment to see this screen before xnu's fbcon takes it over; the
	 * word "shimhold" on the XNU command line keeps it for 10 s (photo).
	 */
	unsigned hold = has_word(p->cmdline, "shimhold") ? 10 : 2;
	con_str("XNU", hold == 10 ? "jumping in 10 s" : "jumping in 2 s");
	{
		uint64_t f, t0, t;
		__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
		__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t0));
		do
			__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(t));
		while (t - t0 < (f ? f : 19200000) * hold);
	}
	con_str("XNU", "jumping now (fbcon clears screen)");
	shim_stage(5);

	/* Everything was written with the MMU and caches off; drop any stale I-cache lines too. */
	__asm__ volatile("dsb sy; ic iallu; dsb sy; isb" ::: "memory");
	((xnu_entry_t)entry_pa)(ba_pa);
	return "xnu returned";
}
