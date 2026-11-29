#!/bin/bash
# Build the SWEET iOS root: one case-sensitive HFS+ image holding an iOS OS
# root filesystem plus its cryptexes, for the userdata partition (rd=ufsroot0).
#
#   mkiosroot.sh OS.dmg SYSTEMOS.dmg APPOS.dmg OUT.img [SIZE]     (SIZE default 16G)
#
# The IPSW images are raw APFS with LZBITMAP-compressed files: they are read
# through apfs-fuse (decompressing), so the HFS+ copy is uncompressed. On a
# device /private/preboot is its own volume holding the cryptexes, which
# /System/Cryptexes/{OS,App} link to; here they live inside the one volume.
# Owners, modes, symlinks and hard links are preserved (rsync -aH as root).
#
# The volume is journaled (XNU replays the journal after a panic; Linux only
# mounts it read-write with -o force and leaves the journal empty). SWEET
# additions: /System/Library/Caches/com.apple.dyld hard-links the SystemOS
# cryptex shared cache (ignition_level=1 looks there), and
# /private/var/keybags/systembag.kb is the plain-plist system keybag that
# keybagd reads with /defaults/no-effaceable-storage (tools/mkadt.py).
set -euo pipefail

[[ $# -ge 4 ]] || { sed -n '2,12p' "$0"; exit 2; }
os=$(realpath "$1") sysos=$(realpath "$2") appos=$(realpath "$3") out=$4 size=${5:-16G}
[[ ! -e $out ]] || { echo "refusing to overwrite $out" >&2; exit 1; }

# Pre-flight tool check
missing_tools=()
for tool in apfs-fuse mkfs.hfsplus rsync; do
	command -v "$tool" >/dev/null 2>&1 || missing_tools+=("$tool")
done

if [[ ${#missing_tools[@]} -gt 0 ]]; then
	echo "Error: missing required host utilities: ${missing_tools[*]}" >&2
	echo "  Install instructions:" >&2
	echo "    Arch Linux:    sudo pacman -S apfs-fuse hfsprogs rsync" >&2
	echo "    Ubuntu/Debian: sudo apt install apfs-fuse hfsprogs rsync" >&2
	echo "    Fedora:        sudo dnf install apfs-fuse hfsplus-tools rsync" >&2
	exit 1
fi

work=$(mktemp -d)
mounts=()
cleanup() {
	local busy=0
	for m in "${mounts[@]}"; do
		if mountpoint -q "$m"; then
			sudo umount "$m" 2>/dev/null || true
		fi
		mountpoint -q "$m" && busy=1
	done
	# Never recurse into a directory that is still mounted (the root is writable).
	if [[ $busy == 0 ]]; then
		rm -f "$work"/*.dmg
		rmdir "$work"/* "$work" 2>/dev/null || true
	else
		echo "still mounted under $work: left in place" >&2
	fi
}
trap cleanup EXIT

# apfs-fuse splits its options on ',' (e.g. in iPhone10,3 paths): use links.
# Keep the .dmg name: apfs-fuse only parses UDIF images (the OS one is UDIF,
# the cryptexes are raw APFS) when the file name ends in .dmg.
apfs_mount() {
	ln -s "$1" "$work/$2.dmg"
	mkdir "$work/$2"
	# As root: a user's FUSE mount is unreadable to the root rsync below.
	sudo "$(command -v apfs-fuse)" "$work/$2.dmg" "$work/$2"
	mounts+=("$work/$2")
}
apfs_mount "$os" os
apfs_mount "$sysos" sysos
apfs_mount "$appos" appos

truncate -s "$size" "$out"
mkfs.hfsplus -s -J -v iOSRoot "$out"
mkdir "$work/root"
sudo mount -t hfsplus -o loop,force "$out" "$work/root"
mounts=("$work/root" "${mounts[@]}")

copy() {
	echo "copying $1 -> ${2#"$work/root"}"
	sudo mkdir -p "$2"
	sudo rsync -aH --numeric-ids "$1/" "$2/"
}
copy "$work/os/root" "$work/root"
copy "$work/sysos/root" "$work/root/private/preboot/Cryptexes/OS"
copy "$work/appos/root" "$work/root/private/preboot/Cryptexes/App"

# ---------------------------------------------------------------------------
# Cryptex fallbacks: dyld does not search the cryptexes at ignition level 1
#
# /System/Cryptexes/{OS,App} are separate volumes on a real device, mounted
# after early boot. Here both cryptexes are plain directories inside the one
# volume, but dyld still only looks at the OS root while ignition level is 1.
# So every file that exists in a cryptex and NOT in the OS root has to be
# hard-linked to its root path, or dyld will not find it through the root path.
#
# What is known: ignition_level=1 is in the boot-args actually used on the
# phone (107-26-11-29-15-14.txt line 722), and sweet's own notes record a
# dlopen of /usr/lib/libobjc-trampolines.dylib failing with "no such file, not
# in dyld cache" plus the note that "the file only exists in the OS cryptex".
# What is NOT known: the exact set of files this particular IPSW needs linked.
# That set is whatever this loop prints as "linked OS:/..." in the build log --
# treat that output as the authority, not this comment. libobjc-trampolines,
# libffi-trampolines and libstdc++ are examples from sweet, not a checklist.
# ---------------------------------------------------------------------------
# The list of linked paths is an observation, and the set differs per IPSW.
# It is written to $out.presets.txt so it survives the build: this repository's
# CI job log has been returning ~100 bytes, so anything that only reaches the
# log cannot be read back later. The workflow appends the file to boot-files.txt.
links="$work/cryptex-links.txt"
: > "$links"
for c in OS App; do
	srcroot="$work/root/private/preboot/Cryptexes/$c"
	[ -d "$srcroot" ] || continue
	listing="$work/cryptex-$c.list"
	(cd "$srcroot" && sudo find . ! -type d ! -path "./System/Library/Caches/com.apple.dyld/*") > "$listing"
	while IFS= read -r f; do
		f=${f#./}
		[ -n "$f" ] || continue
		if ! sudo test -e "$work/root/$f" && ! sudo test -L "$work/root/$f"; then
			sudo mkdir -p "$work/root/$(dirname "$f")"
			src="$srcroot/$f"
			# Linux hfsplus cannot hard-link symlinks: copy those instead.
			if sudo test -L "$src"; then sudo cp -P "$src" "$work/root/$f"; else sudo ln "$src" "$work/root/$f"; fi
			echo "${c}: /${f}" >> "$links"
		fi
	done < "$listing"
	rm -f "$listing"
done
cryptex_links=$(wc -l < "$links" | tr -d " ")
echo "cryptex fallbacks: ${cryptex_links} path(s) linked into the OS root"
{
	echo "--- cryptex fallbacks (${cryptex_links} linked into the OS root)"
	cat "$links"
} > "$out.presets.txt"

# ---------------------------------------------------------------------------
# logd's log stores
#
# Normally created at restore. logd checks the owner (_logd = 272, not root),
# the mode, and a .migrated marker; when any of that is wrong it asks a
# helper to migrate, the helper is not there, and it dies with
#   BUG IN LIBTRACE: Failed to migrate directory
# and crash-loops. Three directories, each with its marker.
# ---------------------------------------------------------------------------
db="$work/root/private/var/db"
sudo install -d -o 272 -g 272 -m 0751 "$db/diagnostics"
sudo install -d -o 272 -g 272 -m 0755 "$db/uuidtext" "$db/diagnostics/timesync"
for d in diagnostics uuidtext diagnostics/timesync; do
	sudo install -o 272 -g 272 -m 0644 /dev/null "$db/$d/.migrated"
done
echo "logd stores: diagnostics uuidtext diagnostics/timesync (owner 272, .migrated each)"

# ---------------------------------------------------------------------------
# dyld shared cache
#
# On iOS, libSystem exists ONLY inside dyld_shared_cache_arm64. Without a real
# cache, launchd can be exec'd and still fail on every import, so no desktop.
#
# mido's working image has it as 3.10 GiB across 44 files (the main file plus
# numbered sub-caches, .dylddata and .symbols). Ours was 384 KiB, one file, with
# the 4-byte magic 'dyld' instead of 'dyld_v1' -- a stub.
#
# Two things were wrong and both are handled here:
#   1. the source directory was guessed; four candidates are now probed and the
#      one holding a dyld_v1 file is chosen,
#   2. the link loop copies every file in that directory, not just one.
#
# The probe output is printed in a shape the CI artifact can carry, because this
# build has never recorded which candidate actually held the cache.
# ---------------------------------------------------------------------------
cachedst="$work/root/System/Library/Caches/com.apple.dyld"
sudo mkdir -p "$cachedst"

echo "--- dyld shared cache candidates"
for cand in \
    System/Library/dyld \
    System/Library/Caches/com.apple.dyld \
    private/preboot/Cryptexes/OS/System/Library/dyld \
    private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld; do
	src="$work/root/$cand"
	if [ -d "$src" ] && [ -n "$(ls -A "$src" 2>/dev/null)" ]; then
		n=$(ls -1 "$src" 2>/dev/null | wc -l)
		m=$(du -sm "$src" 2>/dev/null | cut -f1)
		echo "  $cand: ${n} entry(ies), ${m} MiB"
		for f in "$src"/*; do
			[ -f "$f" ] || continue
			sz=$(wc -c < "$f" 2>/dev/null || echo 0)
			mg=$(dd if="$f" bs=1 count=16 2>/dev/null | od -An -tc | tr -d " \n")
			echo "    $(basename "$f") ${sz} bytes magic ${mg}"
		done
	else
		echo "  $cand: absent"
	fi
done

# Pick the first candidate that holds a file beginning with dyld_v1.
dsc=
for cand in \
    System/Library/dyld \
    System/Library/Caches/com.apple.dyld \
    private/preboot/Cryptexes/OS/System/Library/dyld \
    private/preboot/Cryptexes/OS/System/Library/Caches/com.apple.dyld; do
	src="$work/root/$cand"
	[ -d "$src" ] || continue
	for f in "$src"/*; do
		[ -f "$f" ] || continue
		mg=$(dd if="$f" bs=1 count=7 2>/dev/null | od -An -tc | tr -d " \n")
		case "$mg" in
			*d*y*l*d*_*v*1*) dsc=$cand; echo "chosen: $cand (found dyld_v1 in $(basename "$f"))"; break ;;
		esac
	done
	[ -n "$dsc" ] && break
done

if [ -z "$dsc" ]; then
	echo "ERROR: no dyld_v1 shared cache found in any candidate directory." >&2
	echo "       libSystem lives only inside that cache, so launchd could exec" >&2
	echo "       and then fail on every import -- no desktop. The candidate listing" >&2
	echo "       above shows what each location actually holds." >&2
	exit 1
fi

# Link EVERY file: the real cache is a set (main + sub-caches + data + symbols).
linked=0
for f in "$work/root/$dsc"/*; do
	[ -f "$f" ] || continue
	if sudo ln -f "$f" "$cachedst/${f##*/}" 2>/dev/null; then
		linked=$((linked + 1))
	else
		echo "ERROR: could not hard-link $f into the shared cache" >&2
		exit 1
	fi
done

# Verify by content, not by counting: a stub can be one file too.
# Verify by content AND total size.
#
# The size must be measured over the WHOLE directory, not the main file: this
# iOS splits the cache into 44 pieces, and dyld_shared_cache_arm64 is only a
# 384 KiB header. A first attempt checked that file alone, saw 0 MiB, and
# failed the build on an image whose cache was in fact complete at 3.10 GiB --
# the same 44 files and the same total mido recorded on its working phone.
main_cache="$cachedst/dyld_shared_cache_arm64"
if [ ! -f "$main_cache" ]; then
	echo "ERROR: dyld_shared_cache_arm64 did not land in the cache directory." >&2
	exit 1
fi
cache_magic=$(dd if="$main_cache" bs=1 count=7 2>/dev/null | od -An -tc | tr -d " \n")
cache_bytes=$(find "$cachedst" -type f -printf "%s\n" 2>/dev/null | awk '{s+=$1} END {print s+0}')
cache_mib=$((cache_bytes / 1048576))
echo "shared cache: ${linked} file(s), ${cache_bytes} bytes total (${cache_mib} MiB), main-file magic ${cache_magic}"

case "$cache_magic" in
	*d*y*l*d*_*v*1*) : ;;
	*)
		echo "ERROR: dyld_shared_cache_arm64 magic is '${cache_magic}', not dyld_v1." >&2
		echo "       That is a stub, not a cache. libSystem would not resolve." >&2
		exit 1
		;;
esac
# 1 GiB, not 100 MiB: the real total is ~3.1 GiB in 44 files, and the header
# file alone is under half a MiB. Anything under a gigabyte means the pieces
# did not come across.
if [ "$cache_mib" -lt 1024 ]; then
	echo "ERROR: the whole shared cache is only ${cache_mib} MiB; a real one is ~3100." >&2
	echo "       It should be 44 files totalling about 3.1 GiB. Check the listing above." >&2
	exit 1
fi
# ---------------------------------------------------------------------------
# System keybag
#
# keybagd --init asks the kernel AppleKeyStore stand-in for the system bag,
# gets NotFound, and then loads /private/var/keybags/systembag.kb from disk.
# Without the file it dies with FATAL KEYBAG ERROR: kb_load and the phone
# reboots (ugg build of 2026-11-29: keybagd -> "REBOOTING INTO RECOVERY MODE").
# sweet hit the same wall in its round 0038; the fix is the same file here.
#
# The ADT carries /defaults/no-effaceable-storage (mkadt.py), which makes
# keybagd read this as a PLAIN plist instead of an effaceable-encrypted one,
# so the file is an ordinary XML plist holding a KeyBagKeys data blob.
# Directory 0700, file 0600, root:wheel, exactly as mido/sweet record.
# ---------------------------------------------------------------------------
#
# The KeyBagKeys blob is "SWEET" in base64 (5 bytes). Use the value that has
# actually booted: sweet's v3+ images and every mido image since carry exactly
# this. An EMPTY <data/> is not proven to fail -- nothing has ever tried it --
# but it is also the one shape neither upstream tree has booted, and there is
# no benefit to being the first to find out.
kbdir="$work/root/private/var/keybags"
sudo install -d -m 0700 -o 0 -g 0 "$kbdir"
printf '%s\n' '<?xml version="1.0" encoding="UTF-8"?>' \
	'<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">' \
	'<plist version="1.0"><dict><key>KeyBagKeys</key><data>U1dFRVQ=</data></dict></plist>' |
	sudo install -m 0600 -o 0 -g 0 /dev/stdin "$kbdir/systembag.kb"
# stat, not "< file": the file is 0600 root and this script may run as a
# normal user, in which case the shell's own redirect is what fails and the
# report says "0 bytes" about a file that is perfectly fine.
kbsz=$(sudo stat -c %s "$kbdir/systembag.kb" 2>/dev/null || echo MISSING)
if [ "$kbsz" = MISSING ]; then
	echo "ERROR: the system keybag was not written" >&2
	exit 1
fi
echo "system keybag: ${kbsz} bytes at private/var/keybags/systembag.kb"

df -h "$work/root"
sudo umount "$work/root"
# Linux hfsplus decomposes some non-ASCII names (localized Shortcuts examples)
# differently from Apple's tables; let fsck_hfs rewrite them, then verify.
fsck.hfsplus -f -y "$out" | grep -v 'Illegal name' || true
fsck.hfsplus -f -n "$out"
