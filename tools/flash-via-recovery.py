#!/usr/bin/env python3
"""flash-via-recovery.py -- write the iOS root image to userdata through TWRP,
one window at a time, bypassing fastboot entirely.

Why this exists
---------------
The ugg boot fails with errno 5 because the fastboot flash path never writes
the blocks above 4 GiB of this 16 GiB image: the volume header and the
catalog's first two extents land on the card (verified byte for byte), the
last two do not (card keeps stale data, identical between flashes).

adb push + dd inside TWRP never goes through the bootloader sparse code, so
it cannot have that bug. This script expands the sparse image in memory,
pushes 32 MiB windows, dd's each into place, then md5-verifies every window.

Usage
-----
    python flash-via-recovery.py ios16-root.simg              # write + verify
    python flash-via-recovery.py ios16-root.simg --no-verify  # write only
    python flash-via-recovery.py ios16-root.simg --selftest   # offline test
    python flash-via-recovery.py ios16-root.simg --adb=E:/path/to/adb.exe

The phone must be in TWRP with adb working (same state read-card-header.py
needs). Nothing is written to the phone before the preflight checks pass.
"""
import hashlib
import os
import struct
import subprocess
import sys
import tempfile
import time

SPARSE_MAGIC = 0xED26FF3A
CHUNK_RAW = 0xCAC1
CHUNK_FILL = 0xCAC2
CHUNK_DONT_CARE = 0xCAC3
CHUNK_CRC32 = 0xCAC4
BLOCK = 4096

# Blocks of the CI run 46018055592 image (simg size 11,970,795,508 bytes),
# measured 2026-11-29 with check-hfs-root.py --node, the same parser the CI
# image-check gate uses. If our sparse parser ever misread the chunk table
# these would not match and we abort before touching the phone.
KNOWN_SIZE = 11970795508
KNOWN_BLOCKS = [
    (1729287, "0000422600003fc6ff"),   # catalog node 16384 (ext3 head)
    (1734885, "00004b0300000005ff"),   # node 19183
    (1734925, "000001f900004aefff"),   # node 19203
    (1735473, "0000000000004baa00"),   # node 19477 (index node)
    (1735567, "0000000200004c41ff"),   # node 19524
]

DEVICE_CANDIDATES = (
    "/dev/block/bootdevice/by-name/userdata",
    "/dev/block/by-name/userdata",
    "/dev/block/platform/soc/7824900.sdhci/by-name/userdata",
)


class Sparse(object):
    """Reader for an Android sparse image; read(off, n) gives expanded bytes."""

    def __init__(self, path):
        self.path = path
        self.f = open(path, "rb")
        hdr = self.f.read(28)
        if len(hdr) < 28:
            raise ValueError("file too small for a sparse header")
        (magic, _maj, _min, self.file_hdr_sz, self.chunk_hdr_sz, self.blk_sz,
         self.total_blks, self.total_chunks, _csum) = struct.unpack("<IHHHHIIII", hdr)
        if magic != SPARSE_MAGIC:
            raise ValueError("not a sparse image (bad magic)")
        if self.blk_sz != BLOCK:
            raise ValueError("unexpected sparse block size %d" % self.blk_sz)
        self.chunks = []   # (out_start_blk, nblk, type, data_pos, fill_u32)
        pos = self.file_hdr_sz
        out = 0
        n_dontcare = 0
        for _ in range(self.total_chunks):
            self.f.seek(pos)
            ctype, _r, csz, tsz = struct.unpack("<HHII", self.f.read(12))
            if ctype == CHUNK_RAW:
                self.chunks.append((out, csz, ctype, pos + self.chunk_hdr_sz, 0))
            elif ctype == CHUNK_FILL:
                self.f.seek(pos + self.chunk_hdr_sz)
                (fill,) = struct.unpack("<I", self.f.read(4))
                self.chunks.append((out, csz, ctype, 0, fill))
            elif ctype == CHUNK_DONT_CARE:
                n_dontcare += 1
                self.chunks.append((out, csz, ctype, 0, 0))
            elif ctype == CHUNK_CRC32:
                pass
            else:
                raise ValueError("unknown chunk type 0x%x" % ctype)
            out += csz
            pos += tsz
        if out != self.total_blks:
            raise ValueError("chunks cover %d blocks, header says %d" % (out, self.total_blks))
        self.total_bytes = self.total_blks * BLOCK
        self.n_dontcare = n_dontcare

    def close(self):
        if self.f is not None:
            self.f.close()
            self.f = None

    def read(self, off, length):
        """Absolute byte read in the expanded image."""
        if off < 0 or length < 0 or off + length > self.total_bytes:
            raise ValueError("read out of range")
        res = bytearray()
        while length > 0:
            blk = off // BLOCK
            # chunks are sorted by out_start; linear scan is fine
            for start, nblk, ctype, data_pos, fill in self.chunks:
                if start <= blk < start + nblk:
                    break
            else:
                raise ValueError("no chunk covers block %d" % blk)
            skip = off - start * BLOCK
            take = min(length, nblk * BLOCK - skip)
            if ctype == CHUNK_RAW:
                self.f.seek(data_pos + skip)
                data = self.f.read(take)
                if len(data) != take:
                    raise ValueError("short read inside a RAW chunk")
                res += data
            elif ctype == CHUNK_FILL:
                word = struct.pack("<I", fill)
                # take is not always a multiple of 4; build by words then trim
                buf = word * (take // 4 + 1)
                res += buf[:take]
            else:  # DONT_CARE expands to zero for a full-image restore
                res += b"\x00" * take
            off += take
            length -= take
        return bytes(res)


def find_device(adb_bin):
    cmd = ("for c in %s; do [ -e \"$c\" ] && { echo \"$c\"; break; }; done"
           % " ".join(DEVICE_CANDIDATES))
    r = subprocess.run([adb_bin, "shell", cmd], capture_output=True, timeout=30)
    for line in r.stdout.decode(errors="replace").splitlines():
        line = line.strip()
        if line.startswith("/dev/"):
            return line
    return None


def selftest():
    """Build a synthetic sparse image; the reader must reproduce it exactly."""
    import io
    raw1 = bytes((i * 7) % 256 for i in range(2 * BLOCK))
    fill_val = 0xDEADBEEF
    raw2 = b"\x5a" * BLOCK
    chunks = [
        (CHUNK_RAW, 2, raw1),
        (CHUNK_FILL, 3, struct.pack("<I", fill_val)),
        (CHUNK_DONT_CARE, 1, b""),
        (CHUNK_RAW, 1, raw2),
        (CHUNK_FILL, 1, struct.pack("<I", 0)),
    ]
    total_blks = sum(c[1] for c in chunks)
    buf = io.BytesIO()
    buf.write(struct.pack("<IHHHHIIII", SPARSE_MAGIC, 1, 0, 28, 12,
                          BLOCK, total_blks, len(chunks), 0))
    for ctype, csz, data in chunks:
        buf.write(struct.pack("<HHII", ctype, 0, csz, 12 + len(data)))
        buf.write(data)
    path = os.path.join(tempfile.gettempdir(), "ugg-selftest.simg")
    with open(path, "wb") as f:
        f.write(buf.getvalue())

    img = Sparse(path)
    expected = (raw1 + struct.pack("<I", fill_val) * 3 * (BLOCK // 4)
                + b"\x00" * BLOCK + raw2 + b"\x00" * BLOCK)
    def chk(label, got, want):
        good = got == want
        if not good:
            print("   MISMATCH %s: got %d bytes, first diff" % (label, len(got)),
                  next((i for i in range(min(len(got), len(want))) if got[i] != want[i]), None))
        return good
    # Layout: RAW blocks 0-1, FILL(DEADBEEF) 2-4, DONT_CARE 5, RAW 6, FILL(0) 7
    ok = chk("full", img.read(0, img.total_bytes), expected)
    ok = chk("boundary", img.read(BLOCK - 4, 8), expected[BLOCK - 4:BLOCK + 4]) and ok
    ok = chk("fill", img.read(4 * BLOCK, 4), struct.pack("<I", fill_val)) and ok
    ok = chk("dontcare", img.read(5 * BLOCK, BLOCK), b"\x00" * BLOCK) and ok
    ok = chk("raw2", img.read(6 * BLOCK, 4), b"\x5a\x5a\x5a\x5a") and ok
    ok = chk("zerofill", img.read(7 * BLOCK, 4), b"\x00" * 4) and ok
    ok = chk("mid", img.read(BLOCK + 8, BLOCK), expected[BLOCK + 8:2 * BLOCK + 8]) and ok
    img.close()
    print("selftest:", "PASS" if ok else "FAIL")
    os.remove(path)
    return 0 if ok else 1


def main():
    args = [a for a in sys.argv[1:] if not a.startswith("--")]
    opts = {a for a in sys.argv[1:] if a.startswith("--")}
    if "--selftest" in opts:
        return selftest()
    if not args:
        print(__doc__)
        return 2
    image = args[0]
    adb_bin = "adb"
    window_blocks = 8192  # 32 MiB
    for a in opts:
        if a.startswith("--adb="):
            adb_bin = a.split("=", 1)[1]
        if a.startswith("--window-blocks="):
            window_blocks = int(a.split("=", 1)[1])
    if not os.path.exists(image):
        print("no such file: %s" % image)
        return 2

    print("== parse %s" % image)
    img = Sparse(image)
    print("   %d blocks x %d = %.2f GiB, %d chunks (%d DONT_CARE)"
          % (img.total_blks, BLOCK, img.total_bytes / 2**30,
             len(img.chunks), img.n_dontcare))

    print("== preflight: image identity")
    if img.read(1024, 2) != b"HX":
        print("   no HX signature at offset 1024; this is not our root image. abort")
        return 1
    if os.path.getsize(image) == KNOWN_SIZE:
        bad = 0
        for blk, want in KNOWN_BLOCKS:
            got = img.read(blk * BLOCK, len(want) // 2).hex()
            if got != want:
                print("   block %d: got %s, want %s" % (blk, got, want))
                bad += 1
        if bad:
            print("   PREFLIGHT FAILED: parser and image disagree; abort")
            return 1
        print("   5 known blocks match CI run 46018055592 exactly")
    else:
        print("   not the 46018055592 build (size differs); skipping pinned check.")
        print("   Verify it yourself first:  check-hfs-root.py --node 19183 19203 19477 19524")

    print("== phone")
    dev = find_device(adb_bin)
    if not dev:
        print("   userdata node not found; is the phone in TWRP with adb up?")
        return 2
    print("   device node: %s" % dev)
    subprocess.run([adb_bin, "shell",
                    "umount /data 2>/dev/null; umount /sdcard 2>/dev/null; true"],
                   capture_output=True, timeout=30)

    total_windows = (img.total_blks + window_blocks - 1) // window_blocks
    tmp = os.path.join(tempfile.gettempdir(), "ugg-flash-window.bin")
    t0 = time.time()
    print("== write: %d windows of %d MiB"
          % (total_windows, window_blocks * BLOCK // 2**20))
    for w in range(total_windows):
        off = w * window_blocks * BLOCK
        n = min(window_blocks * BLOCK, img.total_bytes - off)
        data = img.read(off, n)
        with open(tmp, "wb") as f:
            f.write(data)
        p = subprocess.run([adb_bin, "push", tmp, "/tmp/.ugg-win.bin"],
                           capture_output=True, timeout=300)
        if p.returncode != 0:
            print("   push failed at window %d: %s"
                  % (w, p.stderr.decode(errors="replace")))
            return 1
        d = subprocess.run([adb_bin, "shell",
                            "dd if=/tmp/.ugg-win.bin of=%s bs=%d seek=%d conv=notrunc 2>&1"
                            % (dev, BLOCK, off // BLOCK)],
                           capture_output=True, timeout=300)
        if d.returncode != 0:
            print("   dd failed at window %d: %s"
                  % (w, d.stdout.decode(errors="replace")))
            return 1
        if w % 8 == 7 or w == total_windows - 1:
            done = off + n
            el = max(time.time() - t0, 0.001)
            rate = done / el / 2**20
            eta = (img.total_bytes - done) / max(done / el, 1)
            print("   %4d/%d  %.1f/%.1f GiB  %.1f MiB/s  ETA %d:%02d"
                  % (w + 1, total_windows, done / 2**30,
                     img.total_bytes / 2**30, rate, eta // 60, eta % 60))
    subprocess.run([adb_bin, "shell", "sync"], capture_output=True, timeout=60)
    try:
        os.remove(tmp)
    except OSError:
        pass
    print("== write done in %.0f s" % (time.time() - t0))

    if "--no-verify" in opts:
        print("== verify skipped. Before booting run:")
        print("     python read-card-header.py")
        print("     python check-nodes.py 19183 19203 19477 19524")
        return 0

    print("== verify: md5 of every window, phone vs image")
    r = subprocess.run([adb_bin, "shell", "md5sum /dev/null"],
                       capture_output=True, timeout=30)
    if r.returncode != 0:
        print("   phone has no md5sum; skipping the full verify.")
        print("   Minimal check instead:")
        print("     python read-card-header.py")
        print("     python check-nodes.py 19183 19203 19477 19524")
        return 0
    bad = 0
    for w in range(total_windows):
        off = w * window_blocks * BLOCK
        n = min(window_blocks * BLOCK, img.total_bytes - off)
        want = hashlib.md5(img.read(off, n)).hexdigest()
        d = subprocess.run([adb_bin, "shell",
                            "dd if=%s bs=%d skip=%d count=%d 2>/dev/null | md5sum"
                            % (dev, BLOCK, off // BLOCK, n // BLOCK)],
                           capture_output=True, timeout=300)
        got = d.stdout.decode(errors="replace").split()
        got = got[0] if got else ""
        if got != want:
            print("   window %d (blocks %d..%d) MISMATCH"
                  % (w, off // BLOCK, (off + n) // BLOCK - 1))
            bad += 1
            if bad > 8:
                print("   too many mismatches; stopping")
                return 1
        if w % 32 == 31 or w == total_windows - 1:
            print("   verified %d/%d windows" % (w + 1, total_windows))
    if bad:
        print("== VERIFY FAILED: %d windows differ" % bad)
        return 1
    print("== VERIFY OK: every byte of the image is on the card")
    print("   Sanity re-check, then boot:")
    print("     python check-nodes.py 19183 19203 19477 19524")
    print("     fastboot boot shim-boot-0107-notouch.img")
    return 0


if __name__ == "__main__":
    sys.exit(main())
