#!/bin/bash
# Build the Pixel 3a bring-up probe images (temporary `fastboot boot` only).
#
#   uefi/sargo-probes.sh DONOR_BOOT.img     (e.g. recovery/twrp-3.7.1_12-1-sargo.img)
#
# Each probe paints the splash buffer white, refreshes the command-mode panel
# for 4 s and then powers the phone off (PSCI SYSTEM_OFF), at one stage:
#   shim/out/sargo-probe1-shim.img     first instruction after ABL's jump
#   shim/out/sargo-probe2-loader.img   loader.efi entry (UEFI + BDS worked)
#   shim/out/sargo-probe3-prejump.img  loader.efi right before jumping to XNU
# "Phone turns off" = that stage was reached. "White first" = the panel
# kickoff works. "Logo stays" = the stage was never reached.
#
# Needs clang and lld-link (macOS: `brew install lld`).
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
DONOR=${1:?usage: uefi/sargo-probes.sh DONOR_BOOT.img}
P="$ROOT/shim/out/probes"
mkdir -p "$P"
LLD_LINK=$(command -v lld-link || echo /opt/homebrew/opt/lld/bin/lld-link)
[ -x "$LLD_LINK" ] || { echo "error: lld-link not found (macOS: brew install lld)" >&2; exit 1; }

# Probe 1: raw shim code, copied out of a Mach-O object (no linker needed).
clang -target arm64-apple-macos11 -c "$ROOT/uefi/probes/shim-probe.S" -o "$P/shim-probe.o"
python3 - "$ROOT/tools" "$P/shim-probe.o" "$P/shim-probe.bin" <<'EOF'
import sys
sys.path.insert(0, sys.argv[1])
from mkinit import text_of
code, start = text_of(open(sys.argv[2], 'rb').read())
assert start == 0, f'_start at {start:#x}, expected 0'
open(sys.argv[3], 'wb').write(code)
print(f'shim probe: {len(code)} bytes')
EOF

# Probes 2 and 3: loader.efi with PROBE_STAGE (same flags as xnuloader/build.sh).
for stage in 1 2; do
  clang --target=aarch64-unknown-windows -ffreestanding -fno-builtin -fno-stack-protector \
    -fshort-wchar -mgeneral-regs-only -O2 -Wall -Wextra -DPROBE_STAGE=$stage \
    -c "$ROOT/xnuloader/loader.c" -o "$P/loader-probe$stage.obj"
  "$LLD_LINK" /subsystem:efi_application /entry:efi_main /nodefaultlib /base:0xA3000000 \
    "/out:$P/loader-probe$stage.efi" "$P/loader-probe$stage.obj"
done

SARGO_OUT=sargo-probe1-shim.img SARGO_SHIM_CODE="$P/shim-probe.bin" \
  "$ROOT/uefi/pack-sargo.sh" "$DONOR" > "$P/probe1.log"
SARGO_OUT=sargo-probe2-loader.img SARGO_LOADER="$P/loader-probe1.efi" \
  "$ROOT/uefi/pack-sargo.sh" "$DONOR" > "$P/probe2.log"
SARGO_OUT=sargo-probe3-prejump.img SARGO_LOADER="$P/loader-probe2.efi" \
  "$ROOT/uefi/pack-sargo.sh" "$DONOR" > "$P/probe3.log"

cd "$ROOT/shim/out"
shasum -a 256 sargo-probe1-shim.img sargo-probe2-loader.img sargo-probe3-prejump.img
