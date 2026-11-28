#!/bin/bash
# macOS port of tools/mkiosroot.sh: build the iOS root for the userdata
# partition (one case-sensitive journaled HFS+ volume holding the OS root
# filesystem plus its cryptexes), then apply tools/sweet-root-tweaks.py.
#
#   tools/mkiosroot-macos.sh RESTORE.ipsw OUT.img [SIZE]
#   tools/mkiosroot-macos.sh OS.dmg SYSTEMOS.dmg APPOS.dmg OUT.img [SIZE]
#
# RESTORE.ipsw: iPhone10,3,iPhone10,6_16.7.16_20H392_Restore.ipsw (the three
# images are looked up in its BuildManifest.plist and unpacked to a temporary
# directory). SIZE defaults to 16g. OUT.img is the raw image; next to it the
# script writes OUT.simg, the same image in Android sparse format, for
#   fastboot flash userdata OUT.simg      (replaces Android's data)
# (fastboot cannot flash a raw image this large: see tools/img2simg.py).
#
# Needs root: ownership (root, mobile 501, _logd 272, ...) must be written as
# it is in the Apple images. Run it as yourself; it re-runs itself with sudo.
# Only tools that ship with macOS are used (hdiutil, newfs_hfs, rsync, bsdtar,
# python3). NO_TWEAKS=1 skips tools/sweet-root-tweaks.py.
#
# Differences from the Linux script: the APFS images are mounted by macOS
# itself (mount -t apfs, read-only, owners honoured) instead of apfs-fuse, and the HFS+
# volume is made by newfs_hfs and written by the macOS HFS driver. As there,
# files are copied through read(), so the copy is uncompressed and carries no
# extended attributes (rsync -aH: owners, modes, times, symlinks, hard links).
set -euo pipefail

usage() { sed -n '2,14p' "$0" >&2; exit 2; }
[[ $(uname) == Darwin ]] || { echo "error: macOS only; use tools/mkiosroot.sh on Linux" >&2; exit 1; }
case $# in
2|3) ipsw=$1 out=$2 size=${3:-16g} ;;
4|5) ipsw= os=$1 sysos=$2 appos=$3 out=$4 size=${5:-16g} ;;
*) usage ;;
esac
[[ -z $ipsw || $ipsw == *.ipsw ]] || usage
[[ ! -e $out ]] || { echo "refusing to overwrite $out" >&2; exit 1; }
for t in hdiutil newfs_hfs fsck_hfs rsync bsdtar python3 mkfile; do
	command -v "$t" >/dev/null || PATH=$PATH:/sbin:/usr/sbin
	command -v "$t" >/dev/null || { echo "error: $t not found" >&2; exit 1; }
done

# MKIOSROOT_TEST=1: unprivileged dry run of the script logic (owners wrong).
test_mode=${MKIOSROOT_TEST:-0}
if [[ $EUID -ne 0 && $test_mode != 1 ]]; then
	echo "root is needed to write file owners: re-running with sudo"
	exec sudo NO_TWEAKS="${NO_TWEAKS:-0}" "$0" "$@"
fi
own() { [[ $EUID -ne 0 ]] || chown "$@"; }
# The dry run cannot read root-only files, so it has the owners ignored.
apfs_opts=; [[ $EUID -eq 0 ]] || apfs_opts=,noowners

tools=$(cd "$(dirname "$0")" && pwd)
abspath() { case $1 in /*) echo "$1" ;; *) echo "$PWD/$1" ;; esac; }
out=$(abspath "$out")
work=$(mktemp -d /private/tmp/mkiosroot.XXXXXX)
rootmnt=
made_out=0
devs=()
cleanup() {
	local rc=$? d
	trap - EXIT
	[[ -z $rootmnt ]] || umount "$rootmnt" 2>/dev/null || umount -f "$rootmnt" 2>/dev/null || true
	for d in ${devs[@]+"${devs[@]}"}; do
		hdiutil detach "$d" >/dev/null 2>&1 || hdiutil detach -force "$d" >/dev/null 2>&1 || true
	done
	if mount | grep -q " on $work/"; then
		echo "still mounted under $work: left in place" >&2
	else
		rm -rf "$work"
	fi
	if [[ $rc -ne 0 ]]; then
		[[ $made_out != 1 ]] || rm -f "$out"
		echo "FAILED (exit $rc)" >&2
	fi
	exit $rc
}
trap cleanup EXIT
trap 'exit 130' INT TERM

# --- the three images
if [[ -n $ipsw ]]; then
	ipsw=$(abspath "$ipsw")
	mkdir "$work/dmg"
	bsdtar -x -f "$ipsw" -C "$work/dmg" BuildManifest.plist
	names=$(python3 -I - "$work/dmg/BuildManifest.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], 'rb') as f:
    m = plistlib.load(f)
ids = [i for i in m['BuildIdentities'] if i['Info'].get('RestoreBehavior') == 'Erase']
ids.sort(key=lambda i: i['Info'].get('DeviceClass') != 'd22ap')
man = ids[0]['Manifest']
names = [man[k]['Info']['Path'] for k in ('OS', 'Cryptex1,SystemOS', 'Cryptex1,AppOS')]
assert all(n and '/' not in n and n.endswith('.dmg') for n in names), names
print(m['ProductVersion'], m['ProductBuildVersion'], *names)
PY
	)
	read -r version build osn sysn appn <<<"$names"
	echo "iOS $version ($build): OS $osn, SystemOS $sysn, AppOS $appn"
	echo "unpacking the three images (about 7.5 GB) ..."
	bsdtar -x -f "$ipsw" -C "$work/dmg" "$osn" "$sysn" "$appn"
	os=$work/dmg/$osn sysos=$work/dmg/$sysn appos=$work/dmg/$appn
else
	os=$(abspath "$os") sysos=$(abspath "$sysos") appos=$(abspath "$appos")
fi
for f in "$os" "$sysos" "$appos"; do
	[[ -f $f ]] || { echo "error: $f not found" >&2; exit 1; }
done

# hdiutil prints one line per device (image, partitions, APFS container and
# volumes, in no fixed order); detaching any of them ejects the whole image.
attach() {	# attach ARGS... -> the device lines on stdout
	local log
	log=$(hdiutil attach "$@" 2>&1) || { echo "$log" >&2; return 1; }
	echo "$log" | grep '^/dev/disk' || { echo "$log" >&2; return 1; }
}
# IMAGE NAME: mount the APFS volume of a UDIF or raw image read-only at
# $work/NAME. Mounted with mount(8) rather than by hdiutil/DiskArbitration,
# which mount disk images with ownership ignored.
apfs_mount() {
	local lines vol
	mkdir "$work/$2"
	lines=$(attach -noverify -readonly -nomount "$1")
	devs+=("$(echo "$lines" | awk '{print $1; exit}')")
	vol=$(echo "$lines" | awk '$2 ~ /^41504653-0000-11AA/ {print $1; exit}')
	[[ -n $vol ]] || { echo "error: no APFS volume in $1" >&2; exit 1; }
	mount -t apfs -o "rdonly,nobrowse$apfs_opts" "$vol" "$work/$2"
	[[ -n $(ls -A "$work/$2") ]] || { echo "error: $1 mounted empty" >&2; exit 1; }
	if [[ $EUID -eq 0 ]]; then
		# With owners ignored, root sees every file as uid 99.
		if mount | grep " on $work/$2 " | grep -q noowners ||
		    [[ -n $(find "$work/$2" -maxdepth 1 -uid 99 | head -1) ]]; then
			echo "error: $1 is mounted without ownership" >&2; exit 1
		fi
	fi
}
apfs_mount "$os" os
apfs_mount "$sysos" sysos
apfs_mount "$appos" appos
[[ -e $work/os/System/Library/CoreServices/SystemVersion.plist ]] ||
	{ echo "error: $os does not look like an iOS root filesystem" >&2; exit 1; }
[[ -d $work/sysos/System/Library/Caches/com.apple.dyld ]] ||
	{ echo "error: $sysos has no dyld shared cache (not the SystemOS cryptex?)" >&2; exit 1; }

# --- the HFS+ volume
made_out=1
mkfile -n "$(echo "$size" | tr 'A-Z' 'a-z')" "$out"
dev=$(attach -imagekey diskimage-class=CRawDiskImage -nomount "$out" | awk '{print $1; exit}')
devs=("$dev" "${devs[@]}")
newfs_hfs -s -J -U "$EUID" -G "$(id -g)" -M 755 -v iOSRoot "$dev"
root=$work/root
mkdir "$root"
mount -t hfs -o nobrowse,owners "$dev" "$root"
rootmnt=$root
if [[ $EUID -eq 0 ]]; then
	: > "$root/.owner-test"; chown 272:272 "$root/.owner-test"
	[[ $(stat -f %u:%g "$root/.owner-test") == 272:272 ]] ||
		{ echo "error: the HFS+ volume ignores ownership" >&2; exit 1; }
	rm "$root/.owner-test"
fi

count() { (cd "$1" && find . ! -path './.fseventsd*' ! -path './.Spotlight-V100*' ! -path './.Trashes*' | wc -l | tr -d ' '); }
copy() {
	echo "copying $1 -> ${2#"$root"}/"
	mkdir -p "$2"
	local a b rc=0
	rsync -aH --numeric-ids "$1/" "$2/" || rc=$?
	a=$(count "$1") b=$(count "$2")
	if [[ $test_mode == 1 && $EUID -ne 0 ]]; then
		# Unprivileged dry run: files only root can read are skipped.
		echo "  dry run: rsync exit $rc, $a entries in the source, $b copied"
		return 0
	fi
	[[ $rc -eq 0 ]] || { echo "error: rsync failed ($rc) copying $1" >&2; exit 1; }
	[[ $a == "$b" ]] || { echo "error: $1 has $a entries, the copy has $b" >&2; exit 1; }
	echo "  $a entries"
}
copy "$work/os" "$root"
copy "$work/sysos" "$root/private/preboot/Cryptexes/OS"
copy "$work/appos" "$root/private/preboot/Cryptexes/App"

# Shared cache where dyld looks at ignition level 1: hard links, no extra space.
dsc=private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld
mkdir -p "$root/System/Library/Caches/com.apple.dyld"
for f in "$root/$dsc"/*; do
	ln "$f" "$root/System/Library/Caches/com.apple.dyld/${f##*/}"
done

# dyld does not search the cryptexes at ignition level 1: hard-link every
# cryptex file that has no counterpart in the OS root (libobjc-trampolines,
# libffi-trampolines, libstdc++, ...) to its root path. Symlinks are copied.
linked=0
for c in OS App; do
	while IFS= read -r -d '' f; do
		f=${f#./}
		[[ ! -e $root/$f && ! -L $root/$f ]] || continue
		src=$root/private/preboot/Cryptexes/$c/$f
		mkdir -p "$root/$(dirname "$f")"
		if [[ -L $src ]]; then
			ln -s "$(readlink "$src")" "$root/$f"
			own -h "$(stat -f %u:%g "$src")" "$root/$f"
		else
			ln "$src" "$root/$f"
		fi
		echo "linked $c:/$f"
		linked=$((linked + 1))
	done < <(cd "$root/private/preboot/Cryptexes/$c" && find . ! -type d ! -path './System/Library/Caches/com.apple.dyld/*' -print0)
done
echo "$linked cryptex-only files linked into the root"

# logd's log stores, normally made at restore: it checks owner _logd (272)
# and mode, plus a .migrated marker, else asks a helper and crashes
# ("BUG IN LIBTRACE: Failed to migrate directory").
db=$root/private/var/db
mkdir -p "$db/diagnostics/timesync" "$db/uuidtext"
chmod 0751 "$db/diagnostics"; chmod 0755 "$db/uuidtext" "$db/diagnostics/timesync"
for d in diagnostics uuidtext diagnostics/timesync; do
	: > "$db/$d/.migrated"; chmod 0644 "$db/$d/.migrated"
	own 272:272 "$db/$d" "$db/$d/.migrated"
done

# System keybag for the built-in AppleKeyStore (no passcode).
mkdir -p "$root/private/var/keybags"
printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' \
	'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
	'<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>' \
	> "$root/private/var/keybags/systembag.kb"
chmod 0700 "$root/private/var/keybags"; chmod 0600 "$root/private/var/keybags/systembag.kb"
own 0:0 "$root/private/var/keybags" "$root/private/var/keybags/systembag.kb"

if [[ ${NO_TWEAKS:-0} != 1 ]]; then
	python3 "$tools/sweet-root-tweaks.py" "$root"
fi

# Sanity: the pieces the boot depends on, with the owners Apple's image has.
check() { echo "error: $*" >&2; exit 1; }
[[ -x $root/sbin/launchd ]] || check "/sbin/launchd missing"
[[ -f $root/System/Library/xpc/launchd.plist ]] || check "launchd.plist missing"
ls "$root/System/Library/Caches/com.apple.dyld"/dyld_shared_cache_arm64* >/dev/null 2>&1 ||
	check "no dyld shared cache in /System/Library/Caches/com.apple.dyld"
if [[ $EUID -eq 0 ]]; then
	[[ $(stat -f %u:%g "$root/sbin/launchd") == 0:0 ]] || check "/sbin/launchd is not root:wheel"
	[[ $(stat -f %u "$root/private/var/mobile") == 501 ]] || check "/private/var/mobile is not owned by mobile (501)"
	[[ $(stat -f %u "$root/private/var/db/diagnostics") == 272 ]] || check "logd store is not owned by _logd (272)"
fi
echo "root looks sane: launchd, launchd.plist, dyld cache, owners"

# What macOS itself may have dropped on the volume.
rm -rf "$root"/.fseventsd "$root"/.Spotlight-V100 "$root"/.Trashes "$root"/.TemporaryItems
# com.apple.provenance: macOS tags files written by some (non-Apple) terminal
# apps and cannot always remove it again. iOS ignores it; just say so.
if [[ -n $(xattr -s "$root/sbin/launchd" 2>/dev/null) ]]; then
	find "$root" -xattrname com.apple.provenance -print0 2>/dev/null |
		xargs -0 xattr -s -d com.apple.provenance 2>/dev/null || true
	[[ -z $(xattr -s "$root/sbin/launchd" 2>/dev/null) ]] ||
		echo "note: files carry extended attributes ($(xattr -s "$root/sbin/launchd" | tr '\n' ' ')): harmless"
fi

df -h "$root"
sync
umount "$root"
rootmnt=
fsck_hfs -fn "$dev"
hdiutil detach "$dev" >/dev/null 2>&1
devs=("${devs[@]:1}")
[[ -z ${SUDO_UID:-} ]] || chown "$SUDO_UID:${SUDO_GID:-0}" "$out"
echo "sha256 $(shasum -a 256 "$out" | cut -d' ' -f1)"
simg=${out%.img}.simg
rm -f "$simg"
python3 "$tools/img2simg.py" "$out" "$simg"
[[ -z ${SUDO_UID:-} ]] || chown "$SUDO_UID:${SUDO_GID:-0}" "$simg"
ls -l "$out" "$simg"
echo "done: $out"
echo "flash (replaces Android's data partition):  fastboot flash userdata $simg"
