#!/usr/bin/env python3
"""Rebuild the calibration areas Vogas uploaded (06/00 + 03/03) from a VogasCANable.log.
usage: log2ecc.py VogasCANable.log base.ecc out.ecc   (areas not uploaded are kept from base.ecc)
Only uploads from the master ECU (port 0, object 1/2) are used; the last upload of each area wins."""
import re, sys
lines = open(sys.argv[1], errors="replace").read().splitlines()
img = bytearray(open(sys.argv[2], "rb").read())
got = bytearray(len(img))
buf, ptr, up = bytearray(0x1000), 0, None
for l in lines:
    m = re.search(r"BOX> 06 00 (.*)$", l)
    if m:
        b = bytes.fromhex(m.group(1))
        up = (b[1], (b[7] << 8) | b[8], (b[9] << 8) | b[10]) if len(b) >= 14 else None
        continue
    m = re.search(r"BOX> 03 01 (\w\w) (\w\w)", l)
    if m:
        ptr = int(m.group(1) + m.group(2), 16); continue
    m = re.search(r"BOX> 03 03 (\w\w)", l)
    if m:
        want = int(m.group(1), 16); continue
    m = re.search(r"BOX< 00 (.*)$", l)
    if m and up and 'want' in dir() and want:
        b = bytes.fromhex(m.group(1))
        if b and b[0] == want and len(b) == want + 1:
            obj, ln, ad = up
            if obj == 1 and ptr + want <= ln:
                img[ad + ptr:ad + ptr + want] = b[1:]
                for i in range(ad + ptr, ad + ptr + want): got[i] = 1
            ptr += want
        want = 0
open(sys.argv[3], "wb").write(img)
print("bytes rebuilt from log:", sum(got))
