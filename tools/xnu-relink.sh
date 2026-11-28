#!/bin/bash
# Rebuild the XNU kernel locally in seconds: recompile only the changed source
# files and relink against the objects of a CI build. No GitHub round trip.
#
#   tools/xnu-relink.sh [FILE ...]
#
# FILE: sources relative to the xnu tree (bsd/dev/bonito_sdhci.c ...). With no
# FILE, every .c/.cpp/.s/.S that `git status` reports as changed or new in the
# build tree's xnu/ is rebuilt (run `git init && git add -A && git commit` there
# once). Edit the sources under $XNU_BT/xnu.
#
# Inputs, all produced by one run of .github/workflows/xnu.yml:
#   XNU_KIT   xnu-kernel artifact dir (kernel.*.link/ + link-libs/)   [xnu/out]
#   XNU_BT    extracted xnu-buildtree artifact                        [research/bt]
#   XNU_LOG   `gh run view --log` of that run                         [research/run.log]
# Output:    $XNU_OUT/kernel.development.bonito                       [xnu/out-local]
#
# How it works: the artifact's kernel.development.bonito.a holds every object
# CI linked (plain arm64 Mach-O, no LTO). They are unpacked once, the changed
# ones are replaced by objects compiled here with CI's own flags
# (tools/xnu-cc.py, XNU_CC_NATIVE=1), and the kernel is linked with the saved
# link arguments in the saved object order, then `strip -S` like CI.
#
# Verified 2026-11-28 against CI run 46113168717 (Xcode 16.4 there, ld-27037
# here): same segments and sections, 0 undefined symbols, identical 77061
# local relocations; a few sections differ by <= 212 bytes of padding. The
# __CTF segment (dtrace type data) is not regenerated.
#
# Limits: a changed header needs every user of it listed by hand; changes to
# config/*.exports (symbol sets) or to the file lists of other components
# still need a CI build. New files are appended to the link order.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
KIT=${XNU_KIT:-$ROOT/xnu/out}
BT=${XNU_BT:-$ROOT/research/bt}
LOG=${XNU_LOG:-$ROOT/research/run.log}
OUT=${XNU_OUT:-$ROOT/xnu/out-local}
WORK=${XNU_WORK:-$ROOT/research/relink}
NAME=kernel.development.bonito
LINK=$KIT/$NAME.link
BUILD=$BT/build/xnu.obj/DEVELOPMENT_ARM64_BONITO

for f in "$LINK/$NAME.a" "$LINK/$NAME.linkarguments" "$LINK/$NAME.alias.exp" \
         "$KIT/link-libs/libfirehose_kernel.a" "$BUILD/link.filelist" "$BUILD/symbolsets.plist" "$LOG"; do
  [ -e "$f" ] || { echo "error: missing $f" >&2; exit 1; }
done
mkdir -p "$WORK" "$OUT"

# 1. Unpack CI's objects once per archive.
stamp=$(shasum -a 256 "$LINK/$NAME.a" | cut -c1-16)
if [ "$(cat "$WORK/objs.stamp" 2>/dev/null)" != "$stamp" ]; then
  rm -rf "$WORK/objs" "$WORK/new.objs"
  mkdir -p "$WORK/objs"
  (cd "$WORK/objs" && ar x "$LINK/$NAME.a")
  [ -z "$(ar t "$LINK/$NAME.a" | sort | uniq -d)" ] || { echo "error: duplicate member names in the archive" >&2; exit 1; }
  echo "$stamp" > "$WORK/objs.stamp"
  echo "unpacked $(ls "$WORK/objs" | wc -l | tr -d ' ') objects from CI"
fi

# 2. Which sources to rebuild.
files=("$@")
if [ ${#files[@]} -eq 0 ] && [ -d "$BT/xnu/.git" ]; then
  while IFS= read -r f; do files+=("$f"); done < <(
    git -C "$BT/xnu" status --porcelain --untracked-files=all | sed 's/^...//' | grep -E '\.(c|cpp|s|S)$' || true)
  hdrs=$(git -C "$BT/xnu" status --porcelain | grep -cE '\.h$' || true)
  [ "$hdrs" = 0 ] || echo "warning: $hdrs changed header(s): list every source that includes them" >&2
fi

# 3. Compile them with CI's flags and drop them over CI's objects.
touch "$WORK/new.objs"
if [ ${#files[@]} -gt 0 ]; then
  rm -rf "$WORK/cc"
  mkdir -p "$WORK/cc"
  dxb=$(grep -m1 -o '/Users/runner/work/[^ ]*/dxb' "$LOG")
  XNU_CC_DXB=$dxb XNU_CC_CLANG=${XNU_CC_CLANG:-$(xcrun -f clang)} XNU_CC_NATIVE=1 XNU_CC_OBJDIR=$WORK/cc \
    python3 "$ROOT/tools/xnu-cc.py" "$LOG" "$BT" "${files[@]}" --per-file > "$WORK/cc.log" 2>&1 || true
  grep -E "error|warning: " "$WORK/cc.log" | grep -v IOPolledFile | head -40 || true
  for f in "${files[@]}"; do
    obj="$WORK/cc/$(echo "$f" | sed 's|/|__|g').o"
    [ -s "$obj" ] || { echo "error: $f did not compile (see $WORK/cc.log)" >&2; exit 1; }
    base=$(basename "$f")
    case "$base" in *.cpp) member="${base%.cpp}.cpo" ;; *) member="${base%.*}.o" ;; esac
    if [ ! -e "$WORK/objs/$member" ] && ! grep -qx "$member" "$WORK/new.objs"; then
      echo "$member" >> "$WORK/new.objs"       # not in CI's kernel: link it too
    fi
    cp "$obj" "$WORK/objs/$member"
    echo "rebuilt $f -> $member"
  done
fi

# 4. Link in CI's object order (+ new objects), CI's arguments.
sed "s|.*/|$WORK/objs/|" "$BUILD/link.filelist" > "$WORK/link.filelist"
sed "s|^|$WORK/objs/|" "$WORK/new.objs" >> "$WORK/link.filelist"
printf 'int __attribute__((__unused__)) __not_used_at_all__;\n' > "$WORK/nonlto.c"
clang -c -arch arm64 -mkernel -O2 -mmacosx-version-min=15.5 "$WORK/nonlto.c" -o "$WORK/nonlto.o"
# The kit's arguments carry one flag CI's own link does not use (it turns
# __LASTDATA_CONST into __LAST for kernel collections).
read -r -a args < <(sed "s|-L/Users/runner/work/[^ ]*/dxb/fakeroot/usr/local/lib/kernel|-L$KIT/link-libs|g; s|-Wl,-rename_segment,__LASTDATA_CONST,__LAST||" "$LINK/$NAME.linkarguments")
clang++ "${args[@]}" \
  -Wl,-alias_list,"$LINK/$NAME.alias.exp" \
  -Wl,-sectcreate,__LINKINFO,__symbolsets,"$BUILD/symbolsets.plist" -Wl,-segprot,__LINKINFO,r--,r-- \
  -filelist "$WORK/link.filelist" \
  "$WORK/objs/version.o" "$WORK/objs/lastkerneldataconst.o" "$WORK/objs/lastkernelconstructor.o" "$WORK/nonlto.o" \
  -o "$WORK/$NAME.unstripped" -lcc_kext -L"$KIT/link-libs" -lfirehose_kernel -lfirehose_kernel 2> "$WORK/ld.log" || {
    grep -v "segment_order\|-new_linker is obsolete\|ignoring duplicate" "$WORK/ld.log" >&2; exit 1; }
[ -z "$(nm -u "$WORK/$NAME.unstripped")" ] || { echo "error: undefined symbols:" >&2; nm -u "$WORK/$NAME.unstripped" >&2; exit 1; }
strip -S "$WORK/$NAME.unstripped" -o "$OUT/$NAME"
(cd "$OUT" && shasum -a 256 "$NAME" | tee SHA256SUMS)
ls -l "$OUT/$NAME"
