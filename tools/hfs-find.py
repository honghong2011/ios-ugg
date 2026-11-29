#!/usr/bin/env python3
"""
hfs-find.py -- resolve a path in an HFS+ image and prove the file is really there.

Why this exists
---------------
The port's direction depends on one question: is /sbin/launchd actually in the image?
The phone says

    load_init_program: failed loading /sbin/launchd: errno 5

and errno 5 is EIO, not ENOENT, so the log argues the catalog failed rather than the
file being absent. That is an argument about what a number means, not a measurement.

check-hfs-root.py validates the b-trees but never resolves a path. This walks the
catalog, matches a path, and prints that file's own fork plus the first bytes read
through it -- so a Mach-O header is either there or it is not.

Usage
-----
    python hfs-find.py IMAGE /sbin/launchd
    python hfs-find.py IMAGE /usr/lib/dyld

Exit status: 0 found, 1 not found, 2 could not read.
"""
import importlib.util
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))


def load_checker():
    """Import check-hfs-root.py so this file does not reimplement sparse reading."""
    path = os.path.join(HERE, 'check-hfs-root.py')
    spec = importlib.util.spec_from_file_location('chr', path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


C = load_checker()
be16, be32, be64 = C.be16, C.be32, C.be64


def leaf_records(node):
    """Yield (record_offset_in_node) for each record of a leaf node."""
    if len(node) < 14 + 10:
        return
    num = be16(node, 10)          # node descriptor: numRecords
    for i in range(num):
        # The offset table is an array of uint16: 2 bytes per entry, starting at 14.
        # Using i * 4 here read past every second entry, so only the first record of
        # each leaf was ever returned -- and any path deeper than one level could
        # never resolve. The fixture caught it; a real image would have hidden it.
        off = 14 + i * 2
        if off + 2 > len(node):
            return
        roff = be16(node, off)
        if roff < 2 or roff > len(node) - 2:
            continue
        yield len(node) - roff


def key_of(node, start):
    """(parentID, name) of the catalog key starting at start."""
    if start + 8 > len(node):
        return None
    keylen = be16(node, start)
    if keylen < 6 or start + 2 + keylen > len(node):
        return None
    parent = be32(node, start + 2)
    nlen = be16(node, start + 6)
    raw = node[start + 8:start + 8 + 2 * nlen]
    if len(raw) < 2 * nlen:
        return None
    return parent, raw.decode('utf-16-be', 'replace')


def data_of(node, start):
    """Byte offset of the data record that follows the key at start.

    The key is padded so that the data record starts on an even offset. Omitting that
    pad -- which this function did -- made every index record read its 4-byte child
    pointer one byte early, producing a plausible-looking uint32 assembled from the
    wrong bytes. On a real catalog that queued header and map nodes as children and
    produced zero leaves:

        descent: nodes visited 7, kinds {0x0: 3, 0x1: 4}
        descent: children queued 6, records skipped by guard 28, leaves 0

    The invariant is that the total key size -- length field plus key -- is even.
    hfs-reader applies it for CLASSIC HFS, where the length field is one byte:

        data_off = 1 + key_len + (key_len is even)

    HFS+ uses a TWO-byte length field, so the pad condition inverts:

        pad = 1 when key_len is ODD

    Copying the classic-HFS rule verbatim adds a byte to every even-length key, which
    is most catalog keys -- it broke all three fixtures immediately, which is how the
    direction was caught.

    For reference, the misalignment this guards against produced, on a real catalog:

        descent: nodes visited 7, kinds {0x0: 3, 0x1: 4}
        descent: children queued 6, records skipped by guard 28, leaves 0

    i.e. header and map nodes queued as children.
    """
    keylen = be16(node, start)
    pad = 1 if keylen % 2 == 1 else 0
    return start + 2 + keylen + pad


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) < 2:
        print(__doc__)
        return 2
    image, target = args[0], args[1]
    if not os.path.exists(image):
        print('no such image: %s' % image)
        return 2

    img = C.open_image(image)
    vh = img.read(C.HFSPLUS_VOLHEADER_OFF, 512)
    signature = vh[0:2]
    if signature not in (b'H+', b'HX'):
        print('%s: not an HFS+ volume (signature %r)' % (image, signature))
        return 2
    blocksize = be32(vh, 40)

    fork = C.Fork(vh, C.CATALOG_FORK_OFF, 'catalog')
    bt = C.BTree(img, fork, blocksize, 'catalog')
    bt.load_header()
    print('volume   : %s' % image)
    print('  block size %d, catalog node size %d, %d nodes'
          % (blocksize, bt.node_size, bt.total_nodes))
    print('looking for: %s' % target)

    # Collect leaves in catalog order, then scan: HFS+ keys sort by parentID then
    # name, so walking leaves in fLink order visits parents before their children.
    leaves = []
    stack = [bt.root_node]
    guard = 0
    # Counters so a failed descent says WHERE it stopped instead of just reporting
    # zero leaves. Two rounds were spent guessing why a real catalog yielded none.
    seen_kinds = {}
    skipped_roff = 0
    accepted_children = 0
    root_kind = -1
    root_records = -1
    sample_records = []
    index_detail = []
    while stack and guard < bt.total_nodes:
        idx = stack.pop()
        guard += 1
        node = bt.read_node(idx)
        if len(node) < 14:
            continue
        kind = node[8]
        seen_kinds[kind] = seen_kinds.get(kind, 0) + 1
        if idx == bt.root_node:
            root_kind = kind
            root_records = be16(node, 10) if len(node) > 11 else 0
        if kind == 0xff:
            leaves.append(idx)
        elif kind == 0x00:
            # An INDEX node's records are: key, then a uint32 child node number.
            # The offset table (numRecords * uint16 at byte 14) gives where each
            # record STARTS; the child pointer is the last 4 bytes of the record,
            # after its key.
            #
            # This used to read be32(node, 14 + i*2), i.e. it treated the offset
            # table as an array of uint32 child pointers. On a multi-level tree that
            # descends into garbage, finds a handful of leaves and stops -- which is
            # exactly what a real image exposed: 73 leaves for a catalog holding
            # 182380 files. The fixture never caught it because its root node WAS the
            # leaf, so this branch never executed.
            num = be16(node, 10) if len(node) > 11 else 0
            n_ok = 0
            for i in range(num):
                _t = 14 + i * 2
                if _t + 2 <= len(node):
                    _r = be16(node, _t)
                    if 6 <= _r <= len(node) - 4:
                        n_ok += 1
            index_detail.append((idx, num, n_ok, node[9] if len(node) > 9 else -1))
            for i in range(num):
                toff = 14 + i * 2
                if toff + 2 > len(node):
                    break
                roff = be16(node, toff)
                # roff is an offset from the END of the node, so the record starts
                # at len - roff and roff must leave room for a key length AND the
                # child pointer. A corrupt or edge roff of 1 puts start at len-1,
                # where even be16() reads past the buffer -- which is exactly how
                # this crashed on a real 8192-byte node while the 4096-byte fixture
                # never reached that value.
                if roff < 6 or roff > len(node) - 4:
                    skipped_roff += 1
                    continue
                start = len(node) - roff
                if start + 2 > len(node):
                    continue
                keylen = be16(node, start)
                child_at = start + 2 + keylen
                if child_at < 0 or child_at + 4 > len(node):
                    continue
                child = be32(node, child_at)
                if len(sample_records) < 6:
                    sample_records.append((roff, keylen, child))
                stack.append(child)
                accepted_children += 1
    print('  descent: nodes visited %d, kinds %s'
          % (guard, {hex(k): v for k, v in sorted(seen_kinds.items())}))
    print('  descent: children queued %d, records skipped by guard %d, leaves %d'
          % (accepted_children, skipped_roff, len(leaves)))
    # Four header nodes were visited on a real catalog that has exactly one, so
    # several queued children resolved to node 0. Print the root and the first
    # records verbatim: the next run then shows whether root_node itself is wrong,
    # whether the offsets are misread, or whether the child pointers are near zero.
    print('  descent root: node %d kind 0x%02x records %d'
          % (bt.root_node, root_kind, root_records))
    for (r_off, k_len, child) in sample_records:
        print('    rec offset(from end) %-6d keylen %-5d child %d'
              % (r_off, k_len, child))
    # Per-node detail: numRecords against the number of offsets that survive the
    # guard. A large numRecords with many rejected offsets means the node is being
    # read past its used region, which is a different bug from bad child pointers.
    for (nidx, nrec, ok_rec, hgt) in index_detail[:6]:
        print('    index node %-6d numRecords %-4d usable %-4d height %d'
              % (nidx, nrec, ok_rec, hgt))
    leaves.sort()

    path_of = {1: ''}
    want = target.rstrip('/').lower()
    visited = 0
    for li in leaves:
        node = bt.read_node(li)
        if len(node) < 14 or node[8] != 0xff:
            continue
        visited += 1
        for start in leaf_records(node):
            k = key_of(node, start)
            if not k:
                continue
            parent, name = k
            if parent not in path_of:
                continue
            path = path_of[parent] + '/' + name
            d = data_of(node, start)
            if d + 2 > len(node):
                continue
            # HFSPlusCatalogRecord: recordType int16 at +0, flags uint16 at +2,
            # then folderID/fileID uint32 at +8. Reading the type from +2 returns
            # 'flags', which is 0 for both folders and files -- so every record was
            # skipped and no path ever resolved. The fixture caught it.
            vtype = be16(node, d)
            cnid = be32(node, d + 8)
            if vtype in (1, 2):
                path_of[cnid] = path
            if path.lower() == want:
                print('  leaves walked: %d' % visited)
                print()
                if vtype == 2:
                    print('FOUND %s -- it is a DIRECTORY, not a file' % path)
                    return 1
                # File data record: fork starts 88 bytes into it.
                fsize = be64(node, d + 88)
                ffork = C.Fork(node[d + 88:], 0, 'file')
                print('FOUND %s' % path)
                print('  catalog node : %d' % li)
                print('  size         : %d bytes' % fsize)
                print('  extents      : %s'
                      % ' '.join('%d+%d' % e for e in ffork.extents))
                if ffork.extents:
                    start_blk = ffork.extents[0][0]
                    head = img.read(start_blk * blocksize, 16)
                    print('  first 16 bytes: %s' % head.hex(' '))
                    if head[:4] in (b'\xcf\xfa\xed\xfe', b'\xce\xfa\xed\xfe',
                                    b'\xca\xfe\xba\xbe', b'\xfe\xed\xfa\xcf'):
                        print('  => Mach-O header present: this is a real executable')
                    else:
                        print('  => NOT a Mach-O (magic %s)' % head[:4].hex(' '))
                return 0
    print('  leaves walked: %d' % visited)
    print('NOT FOUND: %s' % target)
    print()
    # A walk that reached no leaves has not learned that the path is absent --
    # it has learned that this parser could not walk this tree. Saying 'the path
    # is absent' from that is how the 2026-11-29 build reported /sbin/launchd
    # missing from an image whose launchd boots: the gate above says present,
    # and the file is 541600 bytes of Mach-O. Absence is only a valid conclusion
    # if the walk actually reached leaves and read their records.
    if visited == 0:
        print('=> INCONCLUSIVE: the descent reached no leaf nodes at all, so this')
        print('   tool cannot say whether the path exists. The tree parser stopped')
        print('   at the index level; that is a defect in this script, not in the')
        print('   image. Do not read this as "the file is missing".')
        return 3
    print('=> the walk read %d leaf node(s) and did not find the path, so it is')
    print('   absent from the catalog as this parser reads it. If launchd still')
    print('   boots on the phone, suspect this parser before the image.')
    return 1


if __name__ == '__main__':
    sys.exit(main())
