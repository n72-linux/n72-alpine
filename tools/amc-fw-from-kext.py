#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Pull the AMC (S5L8720 audio coprocessor) firmware out of iOS's AppleAMC_r2.

    amc-fw-from-kext.py KEXT.bin OUTDIR [--check]

KEXT.bin is the AMC driver kext carved from the iOS 4.2.1 kernelcache
(base VA 0x8067a000). Writes
OUTDIR/amc-{mp3,aac,heaac,alac,audb,aacenc,test-de,test-bsu}.bin for the
s5l8720-amc kernel driver. Apple's code: these files stay on this machine.

The kext keeps each codec as a tree of chunks (DE program planes and data
memories); the placement into the 0x22000000 SRAM window depends on the
codec's MMU table. This script does
the placement so the kernel only copies bytes. File format (all LE u32):

    'AMCF' version=1 type nmmu=18 mmu[18]
    section 0 then section 1: nrec, nrec x { sram_offset, nbytes, data[nbytes] (padded to 4) }

Section 0 = boot stub + initialised data, section 1 = the codec program.
"""
import hashlib, struct, sys, os

BASE = 0x8067a000
KEXT_SHA = '7d9dccfee05ac4db790e7a043e168faf81e53f304fce032cff2f3691078558a0'
REGION = [0x10000, 0x00000]           # region 0 = window+0x10000, region 1 = window+0
DEFAULT = {1: 0x10000, 2: 0x18000}    # D1 / D2 without MMU entries (internal = host - 0x10000)

# (entry, mem, cell16, region, start word, end word, target byte offset in region)
MMU = {
 0: [(2, 1, 0, 0, 0x0000, 0x119f, 0x10000), (10, 2, 1, 0, 0x0000, 0x172d, 0x18000),
     (11, 2, 0, 0, 0x1780, 0x187f, 0x1af00), (12, 2, 1, 0, 0xfd80, 0xfdff, 0x1ff00)],
 1: [(2, 1, 0, 0, 0x0000, 0x1bf8, 0x10000), (10, 2, 1, 0, 0x0000, 0x2e6f, 0x18000),
     (11, 2, 0, 0, 0x2e80, 0x2eff, 0x1dd00), (12, 2, 1, 0, 0xfd80, 0xfdff, 0x1ff00)],
 2: [(2, 1, 0, 0, 0x0000, 0x1fff, 0x10000), (3, 1, 0, 0, 0x2000, 0x217f, 0x03a00),
     (4, 1, 0, 0, 0x2180, 0x22ff, 0x07a00), (5, 1, 0, 0, 0x2300, 0x247f, 0x0ba00),
     (6, 1, 0, 0, 0x2480, 0x25ff, 0x0fa00), (7, 1, 0, 1, 0x2600, 0x2dbe, 0x08000),
     (10, 2, 1, 0, 0x0000, 0x207f, 0x18000), (11, 2, 0, 0, 0x2080, 0x20e2, 0x1c100),
     (12, 2, 1, 0, 0x2180, 0x31ce, 0x1c300), (13, 2, 0, 0, 0x3200, 0x387f, 0x1e400),
     (14, 2, 0, 1, 0x3880, 0x5042, 0x0a000), (15, 2, 1, 0, 0xfd80, 0xfdff, 0x1ff00)],
 3: [(2, 1, 0, 0, 0x0000, 0x1fff, 0x10000), (3, 1, 0, 0, 0x2000, 0x20c7, 0x1e000),
     (10, 2, 1, 0, 0x0000, 0x2205, 0x18000), (11, 2, 0, 0, 0x2400, 0x2663, 0x1c500),
     (12, 2, 1, 0, 0xfd80, 0xfdff, 0x1ff00)],
 4: [(2, 1, 0, 0, 0x0000, 0x0320, 0x10000), (10, 2, 1, 0, 0x0000, 0x15b8, 0x18000),
     (11, 2, 0, 0, 0x2000, 0x20f3, 0x1ac00), (12, 2, 1, 0, 0xfd80, 0xfdff, 0x1ff00)],
 5: [(2, 1, 0, 0, 0x0000, 0x1f7f, 0x10000), (3, 1, 0, 0, 0x1f80, 0x264f, 0x0e400),
     (10, 2, 0, 0, 0x0000, 0x007f, 0x1a100), (11, 2, 1, 0, 0x0100, 0x117f, 0x18000),
     (12, 2, 0, 0, 0x1180, 0x1614, 0x1a300), (13, 2, 1, 0, 0x1680, 0x292c, 0x1b700),
     (14, 2, 0, 0, 0x2c80, 0x2e93, 0x1dd00), (15, 2, 1, 0, 0x2f00, 0x3a7f, 0x1e700),
     (16, 2, 0, 0, 0x3a80, 0x3ad6, 0x17e00), (17, 2, 1, 0, 0xfd80, 0xfdff, 0x1ff00)],
}
ROOTS = [  # (file name, type, root VA)
    ('mp3', 0, 0x806a5f74), ('aac', 1, 0x806d3030), ('heaac', 2, 0x806ec698),
    ('alac', 3, 0x806b1ca8), ('audb', 4, 0x806aebd0), ('aacenc', 5, 0x806c17f4),
    ('test-bsu', 0x10, 0x8069cf2c), ('test-de', 0x11, 0x8069d014),
]
# SHA-256 of the 0x30000-byte window after section 0 / after both
VECTORS = {
 0: ('e5332ad1e10b985f37b25a1dac9423d817ac3139e51197d430d7514ac7bf0b3b', '9575767d8946b69f6f5c6f36b5804e419f561580622af9dd6f72f6c8c9613b51'),
 1: ('5abcee419a34fee8524e025d0076a9c8c813a350ac50912ebda16e79da561789', 'c68e85eb148aae36714f962abed98f7cad02f5818c5e1c9c89be32f8dcc058af'),
 2: ('198a9bfe1f837da4fdfc0523e57a77d27c24cc89b1c1668e6325ea4ea37880cb', '24c6652b1fc4e9ca61ec94b191b5cb9e09dc5d794f930234a13eecd0ce10a8ad'),
 3: ('3797b903f669d2f988ce6aeacb21a9f10c6af103b9e5739b083e48f3548b7a84', '2c3aa43bc4a3525f8ff9281e5da2053edf40a46defa2fe925c4bef78bc9b9b78'),
 4: ('97f38f0c5a026f44933cf5060024e08cdd169258b77997ce7afcb89a91a29d1b', '139ee39b9f3c05c3fead410463d6dd544a8feafdcc9ee1344d0685537ad397ed'),
 5: ('a9c14a49d8e33d463ea80285be9c0a279412ef6499fa1764152c1278d625441a', 'bdeeaabae7c1a85c085dd35e1b76a1a6a0015e14dc95143ada54dcd857c269ff'),
 0x10: ('8c274209c6da108b5bedfef86bef5e787f758c5cfeadcc989e0fae2f7477d3cd', '17e6129b49a980d03017f9c43cdc54e400536a4cfcd940c3a2093455c33acfae'),
 0x11: ('8c274209c6da108b5bedfef86bef5e787f758c5cfeadcc989e0fae2f7477d3cd', '2fdf512f227f2b35b9b357fc793c2e47e5e1ab59db9bce35fa3e5527e4b21497'),
}


def mmu_regs(t):
    regs = [0] * 18
    for ent, mem, c16, rg, st, en, a0 in MMU.get(t, []):
        cb = 2 if c16 else 4
        assert st % 128 == 0
        base8 = ((a0 - (st & ~0x7f) * cb) >> 8) & 0x7ff
        regs[ent] = (1 << 31 | c16 << 30 | rg << 29 | base8 << 18 |
                     ((en >> 7) & 0x1ff) << 9 | ((st >> 7) & 0x1ff))
    return regs


def segments(k, root):
    w = lambda va: struct.unpack_from('<I', k, va - BASE)[0]
    for i in range(w(root)):
        s = w(root + 4) + 16 * i
        mem, sec, ch, chunks = w(s), w(s + 4), w(s + 12), []
        while ch:
            chunks.append((w(ch), w(ch + 8), w(ch + 12)))
            ch = w(ch + 4)
        yield mem, sec, chunks


def writes(k, t, root, section):
    """(sram offset, bytes) in the order iOS's loader stores them."""
    ents = MMU.get(t, [])
    for mem, sec, chunks in segments(k, root):
        if sec != section:
            continue
        for n_, (addr, n, data) in enumerate(chunks):
            src = k[data - BASE: data - BASE + 4 * n]
            if mem == 0:   # program: list position = plane
                yield REGION[0] + (n_ << 14) + 4 * addr, src
                continue
            me = [e for e in ents if e[1] == mem]
            if not me:
                yield REGION[0] + DEFAULT[mem] + 4 * addr, src
                continue
            for _, _, c16, rg, st, en, a0 in me:
                lo, hi = max(addr, st), min(addr + n - 1, (((en >> 7) + 1) << 7) - 1)
                if lo > hi:
                    continue
                if c16:   # 16-bit cells: low half of each word
                    b = b''.join(src[4 * (a - addr): 4 * (a - addr) + 2] for a in range(lo, hi + 1))
                    yield REGION[rg] + a0 + 2 * (lo - st), b
                else:
                    yield REGION[rg] + a0 + 4 * (lo - st), src[4 * (lo - addr): 4 * (hi - addr + 1)]


def coalesce(ws):
    out = []
    for off, b in ws:
        if out and out[-1][0] + len(out[-1][1]) == off:
            out[-1][1].extend(b)
        else:
            out.append([off, bytearray(b)])
    return out


def main():
    kext_path, outdir = sys.argv[1], sys.argv[2]
    k = open(kext_path, 'rb').read()
    if hashlib.sha256(k).hexdigest() != KEXT_SHA:
        sys.exit('unexpected kext (not AppleAMC_r2 162.0.0 from iOS 4.2.1)')
    os.makedirs(outdir, exist_ok=True)
    for name, t, root in ROOTS:
        img = bytearray(0x30000)
        f = bytearray(b'AMCF' + struct.pack('<3I', 1, t, 18) + struct.pack('<18I', *mmu_regs(t)))
        for sec in (0, 1):
            recs = coalesce(writes(k, t, root, sec))
            f += struct.pack('<I', len(recs))
            for off, b in recs:
                img[off:off + len(b)] = b
                f += struct.pack('<2I', off, len(b)) + b + b'\0' * (-len(b) % 4)
            got = hashlib.sha256(img).hexdigest()
            if got != VECTORS[t][sec]:
                sys.exit('%s: section %d image hash mismatch' % (name, sec))
        open(os.path.join(outdir, 'amc-%s.bin' % name), 'wb').write(f)
        print('amc-%s.bin %d bytes' % (name, len(f)))


main()
