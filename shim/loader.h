#pragma once
#include <stdint.h>

/* Boot the SWEETXNU payload found in the ABL ramdisk; returns only on error. */
const char *loader_boot(uintptr_t dtb);

/* Progress marker kept in the RAM record (shim.c): 1 initrd, 2 payload ok, 3 segments, 4 boot_args, 5 jumping. */
void shim_stage(uint32_t n);
