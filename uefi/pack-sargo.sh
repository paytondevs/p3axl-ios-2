#!/bin/bash
# Build a temporary-boot image for the Google Pixel 3a (sargo, non-XL).
#
#   uefi/pack-sargo.sh DONOR_BOOT.img [RAMDISK] [CMDLINE]
#
# sargo and bonito are the same SDM670 "b4s4" board (shared ABL, kernel and
# base DTB; only the DTBO overlay and the panel differ), so this reuses the
# prebuilt bonito pieces that have no source in the repo:
#   - Mu-Silicium BootShim (first 0xb0 bytes of uefi/out/Image): copies the FD
#     to 0x9FD00000 and the XNUP container to 0xF0000000, then jumps to the FD
#   - uefi/out/SILICIUM_UEFI.fd (contains the modified BDS that runs loader.efi)
#   - uefi/out/loader.efi (geometry comes from UEFI GOP)
# and rebuilds what is sargo-specific: the ADT (1080x2220 panel) and the
# SWEETXNU payload.
#
# DONOR_BOOT.img must be a boot image the phone's ABL accepts with
# `fastboot boot`, e.g. the official TWRP for sargo. Its DTB, ramdisk, load
# addresses, cmdline, OS version and AVB properties are copied, which is the
# "match a known-good image" approach that got bonito's ABL to accept the shim.
#
# Output: shim/out/sargo-boot.img (boot with `fastboot boot`, never flash it).
#
# Overrides (used by uefi/sargo-probes.sh):
#   SARGO_OUT=NAME.img      output file name in shim/out/
#   SARGO_LOADER=FILE       loader.efi to put in the XNUP container
#   SARGO_SHIM_CODE=FILE    raw code placed right after the 64-byte ARM64
#                           header instead of BootShim + FD + XNUP
#   SARGO_KERNEL=FILE       XNU kernel to pack (default xnu/out/, the CI build;
#                           xnu/out-local/ is tools/xnu-relink.sh's output)
#   SARGO_ADT_FLAGS=--lowmem   extra tools/mkadt.py flags (XNU memory window)
#   SARGO_SHIM_IMAGE=FILE   a complete ARM64 Image (shim/build.sh: the
#                           restored direct-boot shim) used as the kernel;
#                           the SWEETXNU payload becomes the boot ramdisk
# Works on macOS and Linux. Needs python3, lz4, git (first run only) and,
# when RAMDISK is not given, clang that can target arm64-apple-ios.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT="$ROOT/shim/out"
WORK="$OUT/sargo-work"
DONOR=${1:?usage: uefi/pack-sargo.sh DONOR_BOOT.img [RAMDISK] [CMDLINE]}
RAMDISK=${2:-}
CMDLINE=${3:-debug=0xc serial=3 cpus=1 rd=md0 -v keepsyms=1}
KERNEL=${SARGO_KERNEL:-$ROOT/xnu/out/kernel.development.bonito}
PREBUILT="$ROOT/uefi/out/Image"
FD="$ROOT/uefi/out/SILICIUM_UEFI.fd"
LOADER=${SARGO_LOADER:-$ROOT/uefi/out/loader.efi}
SHIM_CODE=${SARGO_SHIM_CODE:-}
SHIM_IMAGE=${SARGO_SHIM_IMAGE:-}
OUT_NAME=${SARGO_OUT:-sargo-boot.img}
# Expanded kernel length and pre-footer payload length of the accepted bonito
# profile (TWRP-matched; docs/bonito/NOTES.md).
IMAGE_LEN=51591192
PREFOOTER_LEN=51810304
PARTITION_SIZE=67108864

for f in "$DONOR" "$KERNEL" "$PREBUILT" "$FD" "$LOADER"; do
  [ -f "$f" ] || { echo "error: missing $f" >&2; exit 1; }
done
rm -rf "$WORK"
mkdir -p "$WORK"

# Pinned AOSP tools, same revisions as .github/workflows/shim.yml (gitignored).
TOOLS="$ROOT/.tools"
if [ ! -f "$TOOLS/mkbootimg/mkbootimg.py" ]; then
  git clone -q https://android.googlesource.com/platform/system/tools/mkbootimg "$TOOLS/mkbootimg"
  git -C "$TOOLS/mkbootimg" checkout -q 0efe12324857ad410d64677e66347434b2346526
fi
if [ ! -f "$TOOLS/avb/avbtool.py" ]; then
  git clone -q https://android.googlesource.com/platform/external/avb "$TOOLS/avb"
  git -C "$TOOLS/avb" checkout -q 3328b7b60ae384e1a92f44d7e6f3ac021c2b05be
fi
AVBTOOL="$TOOLS/avb/avbtool.py"

# 1. Donor boot image: DTB, ramdisk and header fields.
python3 "$ROOT/tools/unpack_bootv2.py" "$DONOR" "$WORK/donor" > /dev/null
hdr() { sed -n "s/^$1: //p" "$WORK/donor/header.txt"; }
[ "$(hdr header_version)" = 2 ] || { echo "error: donor is not a boot header v2 image" >&2; exit 1; }
[ -f "$WORK/donor/dtb" ] || { echo "error: donor has no DTB" >&2; exit 1; }
[ -f "$WORK/donor/ramdisk" ] || : > "$WORK/donor/ramdisk"
# os_version field = version << 11 | (year - 2000) << 4 | month. The pinned
# mkbootimg only accepts YYYY-MM-DD for the patch level (a bare YYYY-MM is
# silently encoded as 0), and a zero patch level is passed through as "none".
read -r OS_VERSION OS_PATCH < <(python3 - "$(hdr os_version)" <<'EOF'
import sys
v = int(sys.argv[1], 16)
ver, lvl = v >> 11, v & 0x7ff
patch = f"{(lvl >> 4) + 2000}-{lvl & 0xf:02d}-01" if lvl & 0xf else "none"
print(f"{ver >> 14}.{(ver >> 7) & 0x7f}.{ver & 0x7f}", patch)
EOF
)
PATCH_ARGS=()
[ "$OS_PATCH" != none ] && PATCH_ARGS=(--os_patch_level "$OS_PATCH")

# 2. sargo ADT and the SWEETXNU payload (pre-rebased kernel + ADT + md0 RAM disk).
# XNU gets 3.16 GiB by default; SARGO_ADT_FLAGS=--lowmem selects bonito's
# 1.16 GiB window (tools/mkadt.py).
# shellcheck disable=SC2086
python3 "$ROOT/tools/mkadt.py" "$OUT/sargo.adt" --sargo ${SARGO_ADT_FLAGS:-}
if [ -z "$RAMDISK" ]; then
  RAMDISK="$OUT/ramdisk-init.img"
  if [ ! -f "$RAMDISK" ]; then
    clang -target arm64-apple-ios16.0 -c "$ROOT/tools/sweet-init.S" -o "$WORK/sweet-init.o"
    python3 "$ROOT/tools/mkinit.py" "$WORK/sweet-init.o" "$RAMDISK"
  fi
fi
python3 "$ROOT/tools/mkpayload.py" "$KERNEL" "$OUT/sargo.adt" "$WORK/sweetxnu.bin" \
  --ramdisk "$RAMDISK" --cmdline "$CMDLINE"
python3 "$ROOT/xnuloader/mkxnup.py" "$WORK/xnup.bin" "loader.efi=$LOADER" "sweetxnu=$WORK/sweetxnu.bin"

# 3. ARM64 Image = BootShim + UEFI FD + XNUP, padded to the accepted length.
python3 - "$PREBUILT" "$FD" "$WORK/xnup.bin" "$WORK/Image" "$IMAGE_LEN" "$SHIM_CODE" "$SHIM_IMAGE" <<'EOF'
import sys
prebuilt, fd, xnup, out, length, shim_code, shim_image = sys.argv[1:8]
img, fd, xnup, length = open(prebuilt, 'rb').read(), open(fd, 'rb').read(), open(xnup, 'rb').read(), int(length)
shim = img[:0xb0]
assert shim[0x38:0x3c] == b'ARMd', 'prebuilt Image has no ARM64 header'
# BootShim's code1 (offset 4) is `b 0x40`, so code at 0x40 runs first.
assert shim[4:8] == bytes.fromhex('0f000014'), 'unexpected BootShim code1'
assert img[0xb0:0xb0 + len(fd)] == fd, 'uefi/out/Image does not embed uefi/out/SILICIUM_UEFI.fd at 0xb0'
if shim_image:
    blob = open(shim_image, 'rb').read()
    assert blob[0x38:0x3c] == b'ARMd' and blob[8:0x20] == shim[8:0x20], 'shim Image header differs from the accepted profile'
    print(f'Image: {len(blob)}-byte direct-boot shim (no UEFI), payload in the ramdisk')
elif shim_code:
    blob = shim[:0x40] + open(shim_code, 'rb').read()
    print(f'Image: ARM64 header + {len(blob) - 0x40}-byte probe shim (no UEFI)')
else:
    blob = shim + fd + xnup
# The XNUP container is copied to 0xF0000000; the memory map reserves 64 MiB.
assert len(xnup) <= 0x4000000, f'XNUP container too big: {len(xnup):#x}'
assert len(blob) <= length, f'Image {len(blob)} > {length} bytes'
open(out, 'wb').write(blob + b'\0' * (length - len(blob)))
if not shim_code and not shim_image:
    print(f'Image: shim {len(shim)} + FD {len(fd)} + XNUP {len(xnup)} -> {length} bytes')
EOF
lz4 -f -q -B7 -BI --frame-crc "$WORK/Image" "$WORK/Image.lz4"
lz4 -d -c -q "$WORK/Image.lz4" | cmp - "$WORK/Image"

# 4. Boot header v2 with the donor's DTB, ramdisk, addresses and cmdline.
IMG="$OUT/$OUT_NAME"
BOOT_RAMDISK="$WORK/donor/ramdisk"
[ -n "$SHIM_IMAGE" ] && BOOT_RAMDISK="$WORK/sweetxnu.bin"
python3 "$TOOLS/mkbootimg/mkbootimg.py" \
  --kernel "$WORK/Image.lz4" \
  --ramdisk "$BOOT_RAMDISK" \
  --dtb "$WORK/donor/dtb" \
  --cmdline "$(hdr cmdline)" \
  --base 0 \
  --kernel_offset "$(hdr kernel_addr)" \
  --ramdisk_offset "$(hdr ramdisk_addr)" \
  --second_offset 0 \
  --tags_offset "$(hdr tags_addr)" \
  --dtb_offset "$(hdr dtb_addr)" \
  --os_version "$OS_VERSION" \
  ${PATCH_ARGS[@]+"${PATCH_ARGS[@]}"} \
  --pagesize "$(hdr page_size)" \
  --header_version 2 \
  -o "$IMG"

# 5. Unsigned AVB hash footer with the donor's properties (ABL wants one even
# when unlocked; 64 MiB partition size like the boot partition).
size=$(python3 -c 'import os,sys; print(os.path.getsize(sys.argv[1]))' "$IMG")
if [ "$size" -le "$PREFOOTER_LEN" ]; then
  python3 -c 'import os,sys; os.truncate(sys.argv[1], int(sys.argv[2]))' "$IMG" "$PREFOOTER_LEN"
fi
python3 "$AVBTOOL" info_image --image "$DONOR" > "$WORK/donor-avb.txt" 2>/dev/null || true
AVB_ARGS=()
while IFS= read -r line; do AVB_ARGS+=(--prop "$line"); done < <(
  sed -n "s/^ *Prop: \(.*\) -> '\(.*\)'$/\1:\2/p" "$WORK/donor-avb.txt")
salt=$(sed -n 's/^ *Salt: *//p' "$WORK/donor-avb.txt" | head -1)
[ -n "$salt" ] && AVB_ARGS+=(--salt "$salt")
python3 "$AVBTOOL" add_hash_footer --image "$IMG" --partition_name boot \
  --partition_size "$PARTITION_SIZE" --algorithm NONE --hash_algorithm sha256 \
  ${AVB_ARGS[@]+"${AVB_ARGS[@]}"}
python3 "$AVBTOOL" info_image --image "$IMG" > "${IMG%.img}-avb.txt"

echo "donor: $(basename "$DONOR") os $OS_VERSION / $OS_PATCH, ${#AVB_ARGS[@]} AVB args"
echo "cmdline (XNU): $CMDLINE"
shasum -a 256 "$IMG" 2>/dev/null || sha256sum "$IMG"
ls -l "$IMG"
