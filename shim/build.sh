#!/bin/bash
# Build the direct-boot shim (no UEFI) and pack it for a temporary
# `fastboot boot` on the Pixel 3a (sargo).
#
#   shim/build.sh DONOR_BOOT.img [RAMDISK] [CMDLINE]
#
# DONOR_BOOT.img: a boot image this phone's ABL accepts (official TWRP for
# sargo); its DTB, header fields and AVB properties are reused by
# uefi/pack-sargo.sh. The shim is the kernel; the SWEETXNU payload (XNU +
# sargo ADT + md0 RAM disk) is the boot ramdisk. ABL enters the shim at EL1
# with the MMU off; it shows a white screen, then a black status screen,
# then loads XNU (see shim.c / loader.c).
#
# Output: shim/out/sargo-shim-boot.img. Needs clang and ld.lld
# (macOS: Xcode clang + `brew install lld`; Linux: clang + lld).
# Set FB_H_DEFAULT=2160 for bonito.
set -euo pipefail
cd "$(dirname "$0")"
DONOR=${1:?usage: shim/build.sh DONOR_BOOT.img [RAMDISK] [CMDLINE]}
case "$DONOR" in /*) ;; *) DONOR="$OLDPWD/$DONOR" ;; esac
LD=$(command -v ld.lld || echo /opt/homebrew/opt/lld/bin/ld.lld)
[ -x "$LD" ] || { echo "error: ld.lld not found (macOS: brew install lld)" >&2; exit 1; }
CC="clang --target=aarch64-none-elf"
CFLAGS="-O2 -ffreestanding -nostdlib -fno-builtin -fno-pic -mgeneral-regs-only -mstrict-align -fno-stack-protector -fno-jump-tables -Wall -Wextra -DFB_H_DEFAULT=${FB_H_DEFAULT:-2220} ${SHIM_CFLAGS:-}"
mkdir -p out/shim
objs=()
for f in start.S shim.c console.c mmu.c fdt.c loader.c emmc.c; do
	$CC $CFLAGS -c "$f" -o "out/shim/${f%.*}.o"
	objs+=("out/shim/${f%.*}.o")
done

# The Image runs wherever ABL puts it with no relocation pass: refuse
# absolute (R_AARCH64_ABS64) relocations in the C objects.
python3 - out/shim/{shim,console,mmu,fdt,loader,emmc}.o <<'EOF'
import struct, sys
bad = 0
for path in sys.argv[1:]:
    b = open(path, 'rb').read()
    shoff, = struct.unpack_from('<Q', b, 0x28)
    shentsize, shnum = struct.unpack_from('<HH', b, 0x3a)
    for i in range(shnum):
        sh = shoff + i * shentsize
        typ, = struct.unpack_from('<I', b, sh + 4)
        if typ != 4:  # SHT_RELA
            continue
        off, size = struct.unpack_from('<QQ', b, sh + 0x18)
        for r in range(off, off + size, 24):
            info, = struct.unpack_from('<Q', b, r + 8)
            if info & 0xffffffff == 257:  # R_AARCH64_ABS64
                bad += 1
                print(f'{path}: absolute relocation at rela entry {(r - off) // 24}', file=sys.stderr)
sys.exit(1 if bad else 0)
EOF

"$LD" -T shim.ld --build-id=none -N -static -o out/shim/shim.elf "${objs[@]}"
"$LD" -T shim.ld --build-id=none -N -static --oformat binary -o out/shim/Image "${objs[@]}"
python3 - out/shim/shim.elf out/shim/Image <<'EOF'
import struct, sys
elf, img = open(sys.argv[1], 'rb').read(), open(sys.argv[2], 'rb').read()
assert img[0x38:0x3c] == b'ARMd', 'no ARM64 Image header at the start'
shoff, = struct.unpack_from('<Q', elf, 0x28)
shentsize, shnum, shstrndx = struct.unpack_from('<HHH', elf, 0x3a)
secs = [struct.unpack_from('<IIQQQQIIQQ', elf, shoff + i * shentsize) for i in range(shnum)]
symtab = next(s for s in secs if s[1] == 2)
strtab = secs[symtab[6]]
end = None
for o in range(symtab[4], symtab[4] + symtab[5], 24):
    name, _, _, _, value, _ = struct.unpack_from('<IBBHQQ', elf, o)
    n = elf[strtab[4] + name:elf.index(b'\0', strtab[4] + name)].decode()
    if n == '_end':
        end = value
print(f'shim: {len(img)} bytes of code/data, _end {end:#x}')
assert end is not None and end < 0x3a84000, 'shim footprint exceeds image_size'
EOF

SARGO_SHIM_IMAGE="$PWD/out/shim/Image" SARGO_OUT=${SHIM_OUT:-sargo-shim-boot.img} \
	../uefi/pack-sargo.sh "$DONOR" "${2:-}" "${3:-debug=0xc serial=3 cpus=1 rd=md0 -v keepsyms=1}"
