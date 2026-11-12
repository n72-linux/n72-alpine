#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""bt-patch-from-bluetool.py BLUETOOL OUT.hcd [MODULE]

Extract the iPod touch 2G's Bluetooth firmware patch from iOS's BlueTool
(/usr/sbin/BlueTool, iOS 4.2.1). BlueTool carries a patch per device in its
__const section, each in .hcd form: a run of Broadcom "Write RAM" HCI
commands (opcode 0xfc4c: length, 32-bit address, data) closed by "Launch RAM"
(0xfc4e, ffffffff). The N72's (BCM4325D0, "BCM4325D0_004.001.007.0153.0155_
N72_032609.hcd" in BlueTool's table) is the run that names its module
"... Olympic N72 module" (MODULE). Without it the chip runs its ROM, whose ACL
data path stalls after a few packets (A2DP audio choppy, then stuck).
Linux loads it as brcm/BCM.apple,n72.hcd. Apple's code: never published.
"""
import sys

def runs(d):
    o = 0
    while True:
        h = d.find(b'\x4c\xfc', o)
        if h < 0:
            return
        p, n = h, 0
        while d[p:p + 2] == b'\x4c\xfc':
            p += 3 + d[p + 2]
            n += 1
        if n > 3 and d[p:p + 7] == bytes.fromhex('4efc04ffffffff'):
            yield d[h:p + 7]
            o = p + 7
        else:
            o = h + 2

def main():
    src, out = sys.argv[1], sys.argv[2]
    module = (sys.argv[3] if len(sys.argv) > 3 else 'Olympic N72').encode()
    found = [r for r in runs(open(src, 'rb').read()) if module in r]
    if len(found) != 1:
        sys.exit('%s: %d patches name %r' % (src, len(found), module.decode()))
    open(out, 'wb').write(found[0])
    print('%s: %d bytes' % (out, len(found[0])))

main()
