#!/usr/bin/env python3
"""Merge OBD-app CSV logs (SECONDS;PID;VALUE;UNITS, seconds since midnight on the
phone's clock) with rtlog.py output (PC clock). The clock offset is found by
matching the two rpm traces.

usage: obdmerge.py rtlog.csv out.csv obd1.csv [obd2.csv ...]
"""
import bisect, csv, sys

K = {"Motordrehzahl": "rpm", "Abs. Drosselklappenstellung": "tps",
     "Kurzzeit-Gemischregelung in % - Bank 1": "st1", "Langzeit-Gemischregelung in % - Bank 1": "lt1",
     "Kurzzeit-Gemischregelung in % - Bank 2": "st2", "Langzeit-Gemischregelung in % - Bank 2": "lt2",
     "Lambdasonde Sensor 1 Bank 1 Kurzfristige Kraftstofftrimmung": "st1",
     "Lambdasonde Sensor 1 Bank 2 Kurzfristige Kraftstofftrimmung": "st2"}


def ts(t):
    h, m, s = t.split(":")
    return int(h) * 3600 + int(m) * 60 + float(s)


def main():
    V = list(csv.DictReader(open(sys.argv[1])))
    for r in V:
        r["ts"] = ts(r["t"])
    O = []
    for fn in sys.argv[3:]:
        cur = {}
        for r in csv.reader(open(fn, encoding="utf-8"), delimiter=";"):
            if len(r) < 3 or r[1] not in K:
                continue
            k = K[r[1]]
            if k == "rpm" and cur.get("rpm") is not None:
                O.append(dict(cur))
            cur[k] = float(r[2])
            cur["ts"] = float(r[0])
    vt = [r["ts"] for r in V]

    def vat(t):
        i = bisect.bisect_left(vt, t)
        return V[i] if 0 < i < len(V) else None

    best = None
    for off in [x * 0.5 for x in range(-600, 601)]:
        e = n = 0
        for o in O[::3]:
            v = vat(o["ts"] + off)
            if v and v.get("rpm"):
                e += abs(float(v["rpm"]) - o["rpm"]); n += 1
        if n > 50 and (best is None or e / n < best[1]):
            best = (off, e / n, n)
    print("clock offset (PC - phone): %.1f s, mean rpm difference %.0f over %d samples" % best)
    off = best[0]
    cols = [c for c in V[0].keys() if c not in ("t", "ts", "rpm")]
    w = csv.writer(open(sys.argv[2], "w", newline=""))
    w.writerow(["t", "rpm_obd", "tps", "st1", "st2", "lt1", "lt2", "rpm_v"] + cols)
    for o in O:
        v = vat(o["ts"] + off)
        if not v:
            continue
        t = o["ts"] + off
        w.writerow(["%02d:%02d:%04.1f" % (t // 3600, t // 60 % 60, t % 60), o.get("rpm"), o.get("tps"), o.get("st1"),
                    o.get("st2", ""), o.get("lt1"), o.get("lt2", ""), v["rpm"]] + [v.get(c, "") for c in cols])


if __name__ == "__main__":
    main()
