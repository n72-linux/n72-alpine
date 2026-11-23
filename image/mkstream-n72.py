#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""mkstream-n72.py IMAGE DUMPE2FS [DEBUGFS-STAT-OF-JOURNAL] > stream

The stream "n72-img install" reads: "N72STRM1", then records {le64 offset,
le32 bytes, data}, ended by a record of 0 bytes. It holds every block the
ext4 file system counts as in use, zeros included (the device's image does
not start out as zeros), except the journal's blocks after its first.
"""
import re
import struct
import sys

BLK = 4096
CHUNK = 256


def ranges(text):
    out = []
    for a, b in re.findall(r'(\d+)(?:-(\d+))?', text):
        out.append((int(a), int(b or a)))
    return out


def main():
    dump = open(sys.argv[2], errors='replace').read()
    total = int(re.search(r'^Block count:\s+(\d+)', dump, re.M).group(1))
    if int(re.search(r'^Block size:\s+(\d+)', dump, re.M).group(1)) != BLK:
        sys.exit('block size is not 4096')
    free = bytearray(total)
    groups = 0
    for m in re.finditer(r'^\s+Free blocks:(.*)$', dump, re.M):
        groups += 1
        for a, b in ranges(m.group(1)):
            free[a:b + 1] = b'\1' * (b + 1 - a)
    if not groups:
        sys.exit('no block groups in the dumpe2fs output')
    skipped = 0
    if len(sys.argv) > 3:
        jr = open(sys.argv[3], errors='replace').read()
        m = re.search(r'EXTENTS:\s*\n(.*)', jr, re.S)
        if m:
            first = True
            for lo, hi in re.findall(r'\(\d+(?:-\d+)?\):\s*(\d+)(?:-(\d+))?', m.group(1)):
                lo, hi = int(lo), int(hi or lo)
                if first:               # the journal's superblock stays
                    lo += 1
                    first = False
                for b in range(lo, hi + 1):
                    if not free[b]:
                        free[b] = 1
                        skipped += 1
    out = sys.stdout.buffer
    out.write(b'N72STRM1')
    used = 0
    with open(sys.argv[1], 'rb') as img:
        b = 0
        while b < total:
            if free[b]:
                b += 1
                continue
            e = b
            while e < total and not free[e] and e - b < CHUNK:
                e += 1
            img.seek(b * BLK)
            data = img.read((e - b) * BLK)
            out.write(struct.pack('<QI', b * BLK, len(data)))
            out.write(data)
            used += e - b
            b = e
    out.write(struct.pack('<QI', 0, 0))
    sys.stderr.write('%d of %d blocks in the stream (%d MiB), %d journal blocks left out\n'
                     % (used, total, used * BLK >> 20, skipped))


main()
