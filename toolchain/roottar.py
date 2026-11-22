#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""A tar.gz for the iPod made on the Mac: every entry owned by root (0:0),
no macOS metadata, and only the named payload directories.

    python3 -I n72-alpine/toolchain/roottar.py OUT.tar.gz BASEDIR ENTRY...

ENTRY is a directory or file under BASEDIR, stored under that name (retro,
n72-browser, ...). "." and anything that would put "./" or "root" at the top
of the archive is refused: unpacking such an archive at / or /root as root
gives that directory the archive's owner and mode (a Mac-made one chowned
/root to uid 501 once, and dropbear then refused every key). Unpack with
tar xzf ... -C /root (or wherever the payload belongs).
"""
import os, sys, tarfile


def clean(ti):
    ti.uid = ti.gid = 0
    ti.uname = ti.gname = "root"
    base = os.path.basename(ti.name)
    if base == ".DS_Store" or base.startswith("._"):
        return None
    return ti


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    out, base, entries = sys.argv[1], sys.argv[2], sys.argv[3:]
    for e in entries:
        n = os.path.normpath(e)
        if n in (".", "root", "") or n.startswith("..") or os.path.isabs(n) or e.startswith("./"):
            sys.exit("roottar: refusing the entry %r (name the payload directory itself)" % e)
        if not os.path.lexists(os.path.join(base, n)):
            sys.exit("roottar: no %s in %s" % (n, base))
    with tarfile.open(out, "w:gz", format=tarfile.GNU_FORMAT) as t:
        for e in entries:
            n = os.path.normpath(e)
            t.add(os.path.join(base, n), arcname=n, filter=clean)


if __name__ == "__main__":
    main()
