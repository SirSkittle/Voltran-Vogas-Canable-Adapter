#!/usr/bin/env python3
"""Rebuild the master ECU's live data from a VogasCANable.log.

Vogas polls RAM with scattered service-1 reads (01 00 00 00 00 <page> <lo>...).
The variable names and scales come from the Easimap .ec2 (mk1 9800063a): an
address written "23xx" on page P is the 16-bit word at P:xx (low byte first).

usage: rtlog.py VogasCANable.log [out.csv]   -> CSV, one row per Vogas poll cycle
"""
import re, sys, csv

P = 104.85 / 65536
VARS = {  # (page, offset): (name, scale function)
    (0xF6, 0x5A): ("petrol_in_ms", lambda r: r * P),
    (0xFA, 0x30): ("petrol_out_ms", lambda r: r * P),
    (0xFA, 0x32): ("gas_ms", lambda r: r * P),
    (0xF7, 0x5C): ("rpm", lambda r: r),
    (0xF7, 0x7C): ("lpg_overall_comp", lambda r: r * 4 / 65536),
    (0xF8, 0x44): ("coolant_C", lambda r: -30 + r * 160 / 65536),
    (0xF8, 0x9C): ("battery_V", lambda r: r * 20 / 65536),
    (0xF8, 0xE2): ("map_kPa", lambda r: 5.5 + r * 511.1 / 65536),
    (0xF8, 0x6A): ("rail_kPa_abs", lambda r: 5.5 + r * 511.1 / 65536),
    (0xFC, 0xAC): ("lpg_diff_kPa", lambda r: r * 505.6 / 65536),
    (0xF8, 0x24): ("mode_raw", lambda r: r),
    (0xFD, 0x4F): ("genbits2", lambda r: r),
    (0xF9, 0x72): ("o2_1_V", lambda r: r * 5 / 65536),
    (0xF9, 0x74): ("o2_2_V", lambda r: r * 5 / 65536),
    (0xF9, 0x76): ("o2_3_V", lambda r: r * 5 / 65536),
    (0xF9, 0x78): ("o2_4_V", lambda r: r * 5 / 65536),
}


def main():
    lines = open(sys.argv[1], errors="replace").read().splitlines()
    cur, rows, pend = {}, [], None
    for l in lines:
        m = re.match(r"^(\S+) BOX> 04 00 00 01 \w\w 03 00 02 \w\w 00 64 01 00 00 00 00 (.*)$", l)
        if m:
            b = bytes.fromhex(m.group(2))
            pend = (b[0], b[1:])
            continue
        m = re.match(r"^(\S+) ECU< 81 (.*)$", l)
        if not (m and pend):
            continue
        page, offs = pend
        rep = bytes.fromhex(m.group(2))
        pend = None
        if len(rep) != len(offs):
            continue
        got = dict(zip(offs, rep))
        for (pg, o), (name, f) in VARS.items():
            if pg != page or o not in got:
                continue
            if name in ("genbits2",):
                cur[name] = got[o]
            elif o + 1 in got:
                cur[name] = round(f(got[o] | got[o + 1] << 8), 3)
        if page == 0xFA:              # one row per cycle
            rows.append(dict(t=m.group(1), **cur))
    out = open(sys.argv[2], "w", newline="") if len(sys.argv) > 2 else sys.stdout
    names = ["t"] + [v[0] for v in VARS.values()]
    w = csv.DictWriter(out, names)
    w.writeheader()
    w.writerows(rows)


if __name__ == "__main__":
    main()
