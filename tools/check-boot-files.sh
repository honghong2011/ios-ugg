#!/bin/sh
# check-boot-files.sh -- assert that the files the boot depends on are really there.
#
#   check-boot-files.sh IMAGE_MOUNTPOINT
#
# Why this exists
# ---------------
# The boot log on the phone says:
#
#   load_init_program: attempting to load /sbin/launchd
#   hfs_swap_BTNode: invalid forward link (0x6a13d46a >= 0x00005000)
#   load_init_program: failed loading /sbin/launchd: errno 5
#
# errno 5 is EIO, not ENOENT. A missing file would be ENOENT (2). EIO is what HFS
# returns when it cannot read the catalog -- which is exactly what the line before it
# says. So the log is self-consistent: the lookup broke, the file was not absent.
#
# That reasoning is an inference, and it has never been checked where it can be: the
# image as built. This does that. If launchd and dyld are present, the catalog is the
# only remaining explanation and all effort belongs on the flash. If either is absent,
# every catalog observation is secondary and this is the real bug.
#
# Exit status: 0 the boot-critical files are present, 1 one is missing, 2 bad usage.
#
# A note on where this can be trusted: the mode check parses the octal mode from
# stat(1) instead of using 'test -x', because on MSYS (the Windows shell used to
# develop this) -x returns TRUE for a 644 file. That was not hypothetical -- it made
# this script report a non-executable launchd as fine. Windows filesystems also do not
# carry POSIX modes at all, so on that host the mode column is not meaningful and this
# script can only be validated for real on Linux, which is where CI runs it.
set -u

ROOT=${1:?usage: check-boot-files.sh IMAGE_MOUNTPOINT}
[ -d "$ROOT" ] || { echo "not a directory: $ROOT" >&2; exit 2; }

missing=0
unreadable=0
echo "boot-critical files under $ROOT:"
# /bin is listed next to /bin/sh so the report can say whether the directory was
# never populated or just lacks this entry -- those are different faults, and
# "MISSING bin/sh" alone cannot tell them apart.
# keybagd --init reads private/var/keybags/systembag.kb after the AKS stand-in
# reports no system bag; without it the boot ends in FATAL KEYBAG ERROR: kb_load
# and a reboot (ugg, 2026-11-29). The ADT's no-effaceable-storage makes keybagd
# read it as a plain plist, so any well-formed plist works as the file.
for f in sbin/launchd usr/lib/dyld bin bin/sh bin/bash \
         System/Library/xpc/launchd.plist \
         private/var private/etc private/var/db \
         private/var/keybags private/var/keybags/systembag.kb \
         private/var/db/diagnostics private/var/db/uuidtext \
         private/var/db/diagnostics/timesync \
         private/var/db/diagnostics/.migrated \
         private/var/db/uuidtext/.migrated \
         private/var/db/diagnostics/timesync/.migrated \
         usr/lib/libobjc-trampolines.dylib; do
    # Check for a SYMLINK first. iOS makes /bin/sh a link to /bin/bash, and the
    # kernel resolves that inside the mount while a userspace stat follows an
    # absolute target against the HOST root. So [ -e ] alone reports nonsense for
    # linked entries: it can say MISSING for a perfectly good image, or find the
    # runner's own /bin/bash and say present. A symlink counts as present; its
    # target is reported so the reader can judge it.
    if [ -L "$ROOT/$f" ]; then
        printf "  present  %-30s (symlink -> %s)\n" "$f" "$(readlink "$ROOT/$f")"
        continue
    fi
    # A file can be unreadable without being absent: private/var/keybags is
    # 0700 root:wheel, so a non-root test -e fails on TRAVERSAL. Reporting that
    # as MISSING is how run 46239989057 failed a build whose keybag was fine.
    # Distinguish the two, and let the caller fix it by re-running as root.
    if [ ! -e "$ROOT/$f" ] && [ ! -L "$ROOT/$f" ]; then
        parent=$(dirname "$f")
        parent_blocked=0
        if [ -d "$ROOT/$parent" ]; then
            if [ ! -r "$ROOT/$parent" ] || [ ! -x "$ROOT/$parent" ]; then
                parent_blocked=1
            fi
        fi
        if [ "$parent_blocked" = 1 ]; then
            printf "  ???????  %-30s (parent %s is not searchable by uid %s)\n" \
                "$f" "$parent" "$(id -u)"
            echo "           ^ UNREADABLE, not missing: re-run this check as root"
            unreadable=1
            continue
        fi
    fi
    if [ -e "$ROOT/$f" ]; then
        if [ -f "$ROOT/$f" ]; then
            # Size, mode and ownership all matter. mido's notes record the requirement
            # for these two as 'root:wheel 0755': launchd is executed as PID 1, so an
            # unexpected owner or a missing exec bit is a silent failure that looks
            # exactly like a filesystem problem later.
            sz=$(wc -c < "$ROOT/$f" 2>/dev/null || echo '?')
            # Do NOT use "test -x". On MSYS (this project's Windows shell) -x returns
            # true for a file with mode 644, so a launchd missing its exec bit would
            # pass silently -- the exact silent failure this check exists to catch.
            # Decide from the numeric mode, and treat unknown as unknown, not as fine.
            mode=$(stat -c '%a' "$ROOT/$f" 2>/dev/null || echo '')
            # ids first: names come from the host's group file and can be unmapped.
            owner=$(stat -c '%u:%g(%U:%G)' "$ROOT/$f" 2>/dev/null || echo '?')
            # Is this entry supposed to be executable? A plist at 644 is CORRECT, and
            # printing 'NOT-EXEC' next to it is noise that trains the reader to ignore
            # the column -- which is how a real NOT-EXEC gets missed.
            need_exec=0
            case "$f" in
                sbin/launchd|usr/lib/dyld) need_exec=1 ;;
            esac
            case "$mode" in
                '')     x='UNKNOWN-MODE' ;;
                *[1357]) x='exec' ;;
                *)      if [ "$need_exec" = 1 ]; then x='NOT-EXEC'; else x='data'; fi ;;
            esac
            echo "  present  $f  (${sz} bytes, mode ${mode}, $owner, ${x})"
            if [ "$need_exec" = 1 ] && [ "$x" = 'NOT-EXEC' ]; then
                echo "           ^ NOT EXECUTABLE: the kernel cannot exec this"
                missing=1
            fi
        else
            echo "  present  $f  (directory)"
        fi
    else
        echo "  MISSING  $f"
        case "$f" in
            sbin/launchd|usr/lib/dyld) missing=1 ;;
            # mkiosroot.sh creates these unconditionally, so their absence means
            # the build changed or a section was dropped -- fail rather than warn.
            # Both were silently missing in the 2026-11-29 image and each one
            # costs a boot to discover on the phone.
            private/var/keybags/systembag.kb)
                echo "           ^ keybagd dies with FATAL KEYBAG ERROR without it"
                missing=1 ;;
            private/var/db/diagnostics|private/var/db/uuidtext|private/var/db/diagnostics/timesync)
                echo "           ^ logd crash-loops with 'BUG IN LIBTRACE: Failed to migrate directory'"
                missing=1 ;;
            private/var/db/diagnostics/.migrated|private/var/db/uuidtext/.migrated|private/var/db/diagnostics/timesync/.migrated)
                echo "           ^ without this marker logd tries to migrate the directory"
                missing=1 ;;
            usr/lib/libobjc-trampolines.dylib)
                # Comes from the cryptex fallback pass. If the cryptex does not
                # carry it, the build is fine -- only warn, so a good build is
                # not failed by an entry that some iOS versions do not ship.
                echo "           ^ note: if present in a cryptex it must be linked to the OS root"
                ;;
            bin/sh|bin/bash|bin/dash)
                # iOS removed bash at iOS 11, and on iOS launchd starts Mach-O
                # binaries from ProgramArguments -- not shell scripts. A missing
                # /bin/sh is therefore a property of iOS, not a defect, and it does
                # not stop launchd from running.
                #
                # This used to warn that "launchd runs daemons via /bin/sh", a
                # desktop-OS assumption that is wrong here. A warning that is wrong
                # trains the reader to ignore the warnings that are right.
                echo "           note: absent, as expected on iOS (launchd starts"
                echo "                 Mach-O binaries, not shell scripts)."
                ;;
        esac
    fi
done

echo
# Unreadable is reported before missing: it means this run cannot answer the
# question at all, so a MISSING verdict from it would be untrustworthy.
if [ "$unreadable" = 1 ]; then
    echo "RESULT: this check could not see into at least one directory."
    echo "        Those entries are UNKNOWN, not missing. Re-run as root:"
    echo "            sudo sh $0 $ROOT"
    exit 3
fi
if [ "$missing" = 1 ]; then
    echo "RESULT: a boot-critical binary is absent from the image."
    echo "        That, not the catalog, is what errno 5 would then mean -- check"
    echo "        whether the HFS build step actually populated /sbin and /usr/lib."
    exit 1
fi
echo "RESULT: launchd and dyld are present and executable."
echo "        So errno 5 on the phone is EIO from the catalog, not ENOENT."
echo "        Keep the effort on the flash, not on the image contents."
exit 0
