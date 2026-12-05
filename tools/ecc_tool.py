#!/usr/bin/env python3
"""Decode a Vogas/MBE 980 calibration image (.ecc, 64 KB) using an Easimap .ec2
definition file.

  ecc_tool.py defs.ec2 cal.ecc list              list calibration items
  ecc_tool.py defs.ec2 cal.ecc show NAME [...]   print items with physical values
  ecc_tool.py defs.ec2 cal.ecc json OUT.json     export all page-0 items

Scaling: value = min + raw * (max - min) / 2**(8*bytes); C167 is little endian.
For 2D/3D maps the axis sizes come from the axis scales ("Scale Points").
"""
import json
import struct
import sys


def parse_ec2(path):
    sec = None
    items = {}
    cur = None
    for raw in open(path, 'rb').read().decode('latin-1').splitlines():
        line = raw.strip()
        if line.startswith('#') or not line:
            if not line:
                cur = None
            continue
        if line.startswith('[') and line.endswith(']'):
            name = line[1:-1]
            if name.startswith('end '):
                sec = None if name[4:] == sec else sec
                cur = None
            elif sec is None:
                sec = name
            else:
                cur = items.setdefault(name, {'_section': sec})
            continue
        if cur is not None and '=' in line:
            k, v = line.split('=', 1)
            cur[k.strip()] = v.strip()
        elif cur is not None and cur['_section'] == 'STRING SCALES' and line.startswith('English,'):
            cur.setdefault('_states', []).append([p.strip() for p in line.split(',')])
    return items


def scale(items, sname):
    s = items.get(sname, {})
    return s


def phys(items, sname, raw, nbytes):
    s = items.get(sname)
    if not s or 'Scale Minimum' not in s:
        if s and '_states' in s:
            for st in s['_states']:
                try:
                    if int(st[3], 16) == raw:
                        return st[1]
                except (ValueError, IndexError):
                    pass
            return 'raw 0x%X' % raw
        return raw
    lo, hi = float(s['Scale Minimum']), float(s['Scale Maximum'])
    return lo + raw * (hi - lo) / float(1 << (8 * nbytes))


def axis_len(items, sname):
    s = items.get(sname, {})
    try:
        return int(s.get('Scale Points', '0')) or None
    except ValueError:
        return None


def read_item(items, img, name):
    it = items[name]
    addr = int(it['Address'], 16)
    nb = int(it.get('Bytes per Cell', '1'))
    dims = int(it.get('Number of Dimensions', '0'))
    shape = []
    for d in range(1, dims):
        shape.append(axis_len(items, it.get(str(d), '')) or 1)
    count = 1
    for n in shape:
        count *= n
    fmt = {1: 'B', 2: 'H', 4: 'I'}[nb]
    raw = [struct.unpack_from('<' + fmt, img, addr + i * nb)[0] for i in range(count)]
    vals = [phys(items, it.get('0', ''), r, nb) for r in raw]
    unit = items.get(it.get('0', ''), {}).get('Units', '')
    return {'name': name, 'address': addr, 'bytes': nb, 'shape': shape, 'unit': unit,
            'raw': raw, 'values': vals, 'index': [it.get('Index 1'), it.get('Index 2')],
            'params': [it.get('Parameter 1'), it.get('Parameter 2')]}


def cal_items(items):
    out = []
    for name, it in items.items():
        if it['_section'] != 'PARAMETER DEFINITIONS' or 'Address' not in it:
            continue
        if it.get('Page', '0').strip() not in ('0', ''):
            continue  # realtime RAM variables live on other pages
        out.append(name)
    return sorted(out, key=lambda n: int(items[n]['Address'], 16))


def main():
    defs, cal, cmd = sys.argv[1], sys.argv[2], sys.argv[3]
    items = parse_ec2(defs)
    img = open(cal, 'rb').read() + b'\xff' * 4
    if cmd == 'list':
        for n in cal_items(items):
            it = items[n]
            print('%04X %-45s dims=%s bytes=%s' % (int(it['Address'], 16), n, it.get('Number of Dimensions'), it.get('Bytes per Cell')))
    elif cmd == 'show':
        for n in sys.argv[4:]:
            r = read_item(items, img, n)
            print('%s @%04X shape=%s unit=%s index=%s' % (n, r['address'], r['shape'], r['unit'], r['index']))
            v = r['values']
            w = r['shape'][0] if r['shape'] else 1
            for i in range(0, len(v), w):
                print('  ' + ' '.join(('%8.3f' % x) if isinstance(x, float) else ('%8s' % x) for x in v[i:i + w]))
    elif cmd == 'json':
        out = {}
        for n in cal_items(items):
            try:
                out[n] = read_item(items, img, n)
            except (KeyError, struct.error):
                pass
        text = {'comment': img[0xCC00:0xCE00].split(b'\xff')[0].decode('latin-1', 'replace'),
                'reserved': img[0xCE00:0xCE80].decode('latin-1', 'replace')}
        json.dump({'items': out, 'text': text}, open(sys.argv[4], 'w'), indent=0)
        print('wrote %d items' % len(out))


if __name__ == '__main__':
    main()
