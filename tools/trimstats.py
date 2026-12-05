#!/usr/bin/env python3
"""Summarise LPG fuel trims from obdmerge.py output(s).

usage: trimstats.py merged1.csv [merged2.csv ...]
Prints trims per petrol-pulse range (LPG mode only), overrun stats
(MAP < 10 kPa), and idle right after overrun.
"""
import csv, sys, statistics as s

R = []
for fn in sys.argv[1:]:
    R += list(csv.DictReader(open(fn)))
f = lambda r, k: float(r[k]) if r.get(k) not in ("", None) else None
L = [r for r in R if r["mode_raw"] == "65535" and f(r, "gas_ms")]
print("LPG rows:", len(L))
print("petrol ms    n   st1    st2    lt1   lt2   peg1 peg2")
for lo, hi in [(2, 2.5), (2.5, 3), (3, 3.5), (3.5, 4), (4, 5), (5, 6), (6, 7), (7, 9), (9, 12), (12, 30)]:
    b = [r for r in L if lo <= f(r, "petrol_in_ms") < hi and f(r, "st1") is not None]
    if not b: continue
    m = lambda k: s.mean(f(r, k) for r in b if f(r, k) is not None)
    print("%4.1f-%-4.1f %4d %+6.1f %+6.1f %+5.1f %+5.1f  %3d  %3d" % (lo, hi, len(b), m("st1"), m("st2"), m("lt1"), m("lt2"),
          sum(f(r, "st1") <= -24 for r in b), sum((f(r, "st2") or 0) <= -24 for r in b)))
ov = [r for r in L if f(r, "map_kPa") < 10]
if ov:
    st1 = [f(r, "st1") for r in ov]; st2 = [f(r, "st2") for r in ov if f(r, "st2") is not None]
    print("overrun (MAP<10): n=%d  st1 mean %+.1f min %+.1f  st2 mean %+.1f min %+.1f  pegged %d/%d  pet %.2f gas %.2f" % (
        len(ov), s.mean(st1), min(st1), s.mean(st2), min(st2), sum(x <= -24 for x in st1), sum(x <= -24 for x in st2),
        s.mean(f(r, "petrol_in_ms") for r in ov), s.mean(f(r, "gas_ms") for r in ov)))
idle = [r for r in L if f(r, "rpm_v") < 800 and f(r, "map_kPa") > 15]
if idle:
    print("idle (<800 rpm): n=%d rpm min %d mean %d  st1 min %+.1f st2 min %+.1f" % (len(idle), min(f(r, "rpm_v") for r in idle),
          s.mean(f(r, "rpm_v") for r in idle), min(f(r, "st1") for r in idle), min(f(r, "st2") for r in idle if f(r, "st2") is not None)))
