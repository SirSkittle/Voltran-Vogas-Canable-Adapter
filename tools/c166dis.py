#!/usr/bin/env python3
"""Minimal Infineon C166/C167 disassembler (recursive descent) for MBE 980 ECU firmware.

usage: c166dis.py image.bin [--entry 0x8004 ...] [--range lo hi] [--dpp 0,1,2,3]

The image is a flat binary where file offset == physical address (see h86.py).
Only the core C166 instruction set is decoded (no MAC/Co* instructions).
"""
import struct
import sys

CC = ['UC', 'NET', 'Z', 'NZ', 'V', 'NV', 'N', 'NN', 'C', 'NC', 'SGT', 'SLE', 'SLT', 'SGE', 'UGT', 'ULE']
OPS8 = ['ADD', 'ADDC', 'SUB', 'SUBC', 'CMP', 'XOR', 'AND', 'OR']
BITOPS = ['BFLDL', 'BFLDH', 'BCMP', 'BMOVN', 'BMOV', 'BOR', 'BAND', 'BXOR']
MULDIV = ['MUL', 'MULU', 'PRIOR', None, 'DIV', 'DIVU', 'DIVL', 'DIVLU']
SHIFTS = ['ROL', 'ROL', 'ROR', 'ROR', 'SHL', 'SHL', 'SHR', 'SHR']

SFR = {  # selected C167 SFRs (word address)
    0xFE00: 'DPP0', 0xFE02: 'DPP1', 0xFE04: 'DPP2', 0xFE06: 'DPP3', 0xFE08: 'CSP',
    0xFE0C: 'MDH', 0xFE0E: 'MDL', 0xFE10: 'CP', 0xFE12: 'SP', 0xFE14: 'STKOV', 0xFE16: 'STKUN',
    0xFF10: 'PSW', 0xFF0C: 'MDC', 0xFF12: 'SYSCON', 0xFF1C: 'ZEROS', 0xFF1E: 'ONES',
    0xFFB0: 'S0TBUF?', 0xFEB0: 'S0TBUF', 0xFEB2: 'S0RBUF', 0xFEB4: 'S0BG', 0xFFB0: 'S0CON',
    0xFF6C: 'S0TIC', 0xFF6E: 'S0RIC', 0xF19C: 'S0TBIC', 0xFF70: 'S0EIC',
    0xFF98: 'XP0IC', 0xF186: 'XP0IC', 0xFF40: 'T2CON', 0xFE40: 'T2', 0xFE42: 'T3', 0xFF42: 'T3CON',
    0xFFC0: 'DP2', 0xFFC2: 'P2', 0xFFA0: 'P3?', 0xFFC4: 'P3', 0xFFC6: 'DP3',
}

def reg_name(r, byte=False):
    if r >= 0xF0:
        n = r & 15
        if byte:
            return ('RL%d' if n % 2 == 0 else 'RH%d') % (n // 2)
        return 'R%d' % n
    a = 0xFE00 + 2 * r
    return SFR.get(a, '%04Xh' % a)

def rw(n): return 'R%d' % n
def rb(n): return ('RL%d' if n % 2 == 0 else 'RH%d') % (n // 2)

def bitoff(q):
    if q >= 0xF0:
        return 'R%d' % (q & 15)
    if q >= 0x80:
        a = 0xFF00 + 2 * (q - 0x80)
        return SFR.get(a, '%04Xh' % a)
    return '%04Xh' % (0xFD00 + 2 * q)

def sext8(v): return v - 256 if v & 0x80 else v


class Insn:
    __slots__ = ('addr', 'size', 'text', 'targets', 'stop', 'mem', 'call')

    def __init__(self, addr, size, text, targets=(), stop=False, mem=None, call=False):
        self.addr, self.size, self.text, self.targets, self.stop, self.mem, self.call = addr, size, text, list(targets), stop, mem, call


def decode(b, a):
    """Return Insn for code at physical address a."""
    op = b[a]
    b1 = b[a + 1]
    w = lambda o: b[a + o] | (b[a + o + 1] << 8)
    hi, lo = op >> 4, op & 15
    n, m = b1 >> 4, b1 & 15
    seg = a & ~0xFFFF
    nxt2, nxt4 = a + 2, a + 4

    def ind(x, byte):
        if x < 8:
            return '#%d' % x
        if x < 12:
            return '[R%d]' % (x & 3)
        return '[R%d+]' % (x & 3)

    # columns 0..9 of rows 0..7: arithmetic/logic
    if hi < 8 and lo <= 9:
        name = OPS8[hi] + ('B' if lo & 1 else '')
        byte = bool(lo & 1)
        R = rb if byte else rw
        if lo in (0, 1):
            return Insn(a, 2, '%s %s,%s' % (name, R(n), R(m)))
        if lo in (2, 3):
            M = w(2); return Insn(a, 4, '%s %s,%04Xh' % (name, reg_name(b1, byte), M), mem=M)
        if lo in (4, 5):
            M = w(2); return Insn(a, 4, '%s %04Xh,%s' % (name, M, reg_name(b1, byte)), mem=M)
        if lo == 6:
            return Insn(a, 4, '%s %s,#%04Xh' % (name, reg_name(b1), w(2)))
        if lo == 7:
            return Insn(a, 4, '%s %s,#%02Xh' % (name, reg_name(b1, True), b[a + 2]))
        if lo in (8, 9):
            return Insn(a, 2, '%s %s,%s' % (name, R(n), ind(m, byte)))
    if hi < 8 and lo == 0xA:
        if hi < 2:  # BFLDL/BFLDH bitoff,#mask,#data
            return Insn(a, 4, '%s %s,#%02Xh,#%02Xh' % (BITOPS[hi], bitoff(b1), b[a + 2], b[a + 3]))
        # QQ ZZ qz : dest ZZ.z, src QQ.q   (op ZZ.z, QQ.q)
        q, z = b[a + 3] >> 4, b[a + 3] & 15
        return Insn(a, 4, '%s %s.%d,%s.%d' % (BITOPS[hi], bitoff(b[a + 2]), z, bitoff(b1), q))
    if hi < 8 and lo == 0xB:
        nm = MULDIV[hi]
        if nm is None:
            return Insn(a, 2, 'DB %02X %02X' % (op, b1))
        if hi in (0, 1, 2):
            return Insn(a, 2, '%s %s,%s' % (nm, rw(n), rw(m)))
        return Insn(a, 2, '%s %s' % (nm, rw(n)))
    if hi < 8 and lo == 0xC:
        nm = SHIFTS[hi]
        if hi & 1:
            return Insn(a, 2, '%s %s,#%d' % (nm, rw(m), n))
        return Insn(a, 2, '%s %s,%s' % (nm, rw(n), rw(m)))
    if lo == 0xD:  # JMPR cc,rel
        t = nxt2 + 2 * sext8(b1)
        return Insn(a, 2, 'JMPR cc_%s,%05Xh' % (CC[hi], t), [t], stop=(hi == 0))
    if lo == 0xE:
        return Insn(a, 2, 'BCLR %s.%d' % (bitoff(b1), hi))
    if lo == 0xF:
        return Insn(a, 2, 'BSET %s.%d' % (bitoff(b1), hi))

    # rows 8..F
    if op in (0x80, 0x90, 0xA0, 0xB0):
        nm = {0x80: 'CMPI1', 0x90: 'CMPI2', 0xA0: 'CMPD1', 0xB0: 'CMPD2'}[op]
        return Insn(a, 2, '%s %s,#%d' % (nm, rw(m), n))
    if op in (0x82, 0x92, 0xA2, 0xB2):
        nm = {0x82: 'CMPI1', 0x92: 'CMPI2', 0xA2: 'CMPD1', 0xB2: 'CMPD2'}[op]
        M = w(2); return Insn(a, 4, '%s %s,%04Xh' % (nm, rw(b1 & 15), M), mem=M)
    if op in (0x86, 0x96, 0xA6, 0xB6):
        nm = {0x86: 'CMPI1', 0x96: 'CMPI2', 0xA6: 'CMPD1', 0xB6: 'CMPD2'}[op]
        return Insn(a, 4, '%s %s,#%04Xh' % (nm, rw(b1 & 15), w(2)))
    if op == 0x81: return Insn(a, 2, 'NEG %s' % rw(n))
    if op == 0x91: return Insn(a, 2, 'CPL %s' % rw(n))
    if op == 0xA1: return Insn(a, 2, 'NEGB %s' % rb(n))
    if op == 0xB1: return Insn(a, 2, 'CPLB %s' % rb(n))
    if op == 0x84: M = w(2); return Insn(a, 4, 'MOV [R%d],%04Xh' % (b1 & 15, M), mem=M)
    if op == 0x94: M = w(2); return Insn(a, 4, 'MOV %04Xh,[R%d]' % (M, b1 & 15), mem=M)
    if op == 0xA4: M = w(2); return Insn(a, 4, 'MOVB [R%d],%04Xh' % (b1 & 15, M), mem=M)
    if op == 0xB4: M = w(2); return Insn(a, 4, 'MOVB %04Xh,[R%d]' % (M, b1 & 15), mem=M)
    if op == 0x87: return Insn(a, 4, 'IDLE')
    if op == 0x97: return Insn(a, 4, 'PWRDN')
    if op == 0xA5: return Insn(a, 4, 'DISWDT')
    if op == 0xA7: return Insn(a, 4, 'SRVWDT')
    if op == 0xB5: return Insn(a, 4, 'EINIT')
    if op == 0xB7: return Insn(a, 4, 'SRST', stop=True)
    if op == 0x88: return Insn(a, 2, 'MOV [-R%d],R%d' % (m, n))
    if op == 0x89: return Insn(a, 2, 'MOVB [-R%d],%s' % (m, rb(n)))
    if op == 0x98: return Insn(a, 2, 'MOV R%d,[R%d+]' % (n, m))
    if op == 0x99: return Insn(a, 2, 'MOVB %s,[R%d+]' % (rb(n), m))
    if op == 0xA8: return Insn(a, 2, 'MOV R%d,[R%d]' % (n, m))
    if op == 0xA9: return Insn(a, 2, 'MOVB %s,[R%d]' % (rb(n), m))
    if op == 0xB8: return Insn(a, 2, 'MOV [R%d],R%d' % (m, n))
    if op == 0xB9: return Insn(a, 2, 'MOVB [R%d],%s' % (m, rb(n)))
    if op == 0xC8: return Insn(a, 2, 'MOV [R%d],[R%d]' % (n, m))
    if op == 0xC9: return Insn(a, 2, 'MOVB [R%d],[R%d]' % (n, m))
    if op == 0xD8: return Insn(a, 2, 'MOV [R%d+],[R%d]' % (n, m))
    if op == 0xD9: return Insn(a, 2, 'MOVB [R%d+],[R%d]' % (n, m))
    if op == 0xE8: return Insn(a, 2, 'MOV [R%d],[R%d+]' % (n, m))
    if op == 0xE9: return Insn(a, 2, 'MOVB [R%d],[R%d+]' % (n, m))
    if op == 0xC4: return Insn(a, 4, 'MOV [R%d+#%04Xh],R%d' % (m, w(2), n))
    if op == 0xD4: return Insn(a, 4, 'MOV R%d,[R%d+#%04Xh]' % (n, m, w(2)))
    if op == 0xE4: return Insn(a, 4, 'MOVB [R%d+#%04Xh],%s' % (m, w(2), rb(n)))
    if op == 0xF4: return Insn(a, 4, 'MOVB %s,[R%d+#%04Xh]' % (rb(n), m, w(2)))
    if op == 0x8A or op == 0x9A or op == 0xAA or op == 0xBA:
        nm = {0x8A: 'JB', 0x9A: 'JNB', 0xAA: 'JBC', 0xBA: 'JNBS'}[op]
        t = nxt4 + 2 * sext8(b[a + 2])
        return Insn(a, 4, '%s %s.%d,%05Xh' % (nm, bitoff(b1), b[a + 3] >> 4, t), [t])
    if op == 0x9B: return Insn(a, 2, 'TRAP #%02Xh' % (b1 >> 1), call=True)
    if op == 0x9C:
        return Insn(a, 2, 'JMPI cc_%s,[R%d]' % (CC[n], m), stop=(n == 0))
    if op == 0xAB:
        return Insn(a, 2, 'CALLI cc_%s,[R%d]' % (CC[n], m), call=True)
    if op == 0xAC: return Insn(a, 2, 'ASHR %s,%s' % (rw(n), rw(m)))
    if op == 0xBC: return Insn(a, 2, 'ASHR %s,#%d' % (rw(m), n))
    if op == 0xBB:
        t = nxt2 + 2 * sext8(b1)
        return Insn(a, 2, 'CALLR %05Xh' % t, [t], call=True)
    if op == 0xC0: return Insn(a, 2, 'MOVBZ %s,%s' % (rw(m), rb(n)))
    if op == 0xD0: return Insn(a, 2, 'MOVBS %s,%s' % (rw(m), rb(n)))
    if op == 0xC2: M = w(2); return Insn(a, 4, 'MOVBZ %s,%04Xh' % (reg_name(b1), M), mem=M)
    if op == 0xD2: M = w(2); return Insn(a, 4, 'MOVBS %s,%04Xh' % (reg_name(b1), M), mem=M)
    if op == 0xC5: M = w(2); return Insn(a, 4, 'MOVBZ %04Xh,%s' % (M, reg_name(b1, True)), mem=M)
    if op == 0xD5: M = w(2); return Insn(a, 4, 'MOVBS %04Xh,%s' % (M, reg_name(b1, True)), mem=M)
    if op == 0xC6: return Insn(a, 4, 'SCXT %s,#%04Xh' % (reg_name(b1), w(2)))
    if op == 0xD6: M = w(2); return Insn(a, 4, 'SCXT %s,%04Xh' % (reg_name(b1), M), mem=M)
    if op == 0xCA:
        t = seg | w(2)
        return Insn(a, 4, 'CALLA cc_%s,%05Xh' % (CC[n], t), [t], call=True)
    if op == 0xEA:
        t = seg | w(2)
        return Insn(a, 4, 'JMPA cc_%s,%05Xh' % (CC[n], t), [t], stop=(n == 0))
    if op == 0xDA:
        t = (b1 << 16) | w(2)
        return Insn(a, 4, 'CALLS %05Xh' % t, [t], call=True)
    if op == 0xFA:
        t = (b1 << 16) | w(2)
        return Insn(a, 4, 'JMPS %05Xh' % t, [t], stop=True)
    if op == 0xE2:
        t = seg | w(2)
        return Insn(a, 4, 'PCALL %s,%05Xh' % (reg_name(b1), t), [t], call=True)
    if op == 0xCB: return Insn(a, 2, 'RET', stop=True)
    if op == 0xDB: return Insn(a, 2, 'RETS', stop=True)
    if op == 0xEB: return Insn(a, 2, 'RETP %s' % reg_name(b1), stop=True)
    if op == 0xFB: return Insn(a, 2, 'RETI', stop=True)
    if op == 0xCC: return Insn(a, 2, 'NOP')
    if op == 0xEC: return Insn(a, 2, 'PUSH %s' % reg_name(b1))
    if op == 0xFC: return Insn(a, 2, 'POP %s' % reg_name(b1))
    if op == 0xD1:
        k = (b1 >> 4) & 3; cnt = ((b1 >> 4) & 3) + 1
        sub = (b1 >> 6) & 3
        return Insn(a, 2, '%s #%d' % ({0: 'ATOMIC', 2: 'EXTR'}.get(sub, 'ATOMIC/EXTR?%d' % sub), cnt))
    if op == 0xD7:
        sub = (b1 >> 6) & 3; cnt = ((b1 >> 4) & 3) + 1
        nm = {1: 'EXTP', 3: 'EXTPR', 0: 'EXTS', 2: 'EXTSR'}[sub]
        if sub in (1, 3):
            return Insn(a, 4, '%s #%03Xh,#%d' % (nm, w(2) & 0x3FF, cnt))
        return Insn(a, 4, '%s #%02Xh,#%d' % (nm, b[a + 2], cnt))
    if op == 0xDC:
        sub = (b1 >> 6) & 3; cnt = ((b1 >> 4) & 3) + 1
        nm = {1: 'EXTP', 3: 'EXTPR', 0: 'EXTS', 2: 'EXTSR'}[sub]
        return Insn(a, 2, '%s R%d,#%d' % (nm, m, cnt))
    if op == 0xE0: return Insn(a, 2, 'MOV %s,#%d' % (rw(m), n))
    if op == 0xE1: return Insn(a, 2, 'MOVB %s,#%d' % (rb(m), n))
    if op == 0xE6: return Insn(a, 4, 'MOV %s,#%04Xh' % (reg_name(b1), w(2)))
    if op == 0xE7: return Insn(a, 4, 'MOVB %s,#%02Xh' % (reg_name(b1, True), b[a + 2]))
    if op == 0xF0: return Insn(a, 2, 'MOV %s,%s' % (rw(n), rw(m)))
    if op == 0xF1: return Insn(a, 2, 'MOVB %s,%s' % (rb(n), rb(m)))
    if op == 0xF2: M = w(2); return Insn(a, 4, 'MOV %s,%04Xh' % (reg_name(b1), M), mem=M)
    if op == 0xF3: M = w(2); return Insn(a, 4, 'MOVB %s,%04Xh' % (reg_name(b1, True), M), mem=M)
    if op == 0xF6: M = w(2); return Insn(a, 4, 'MOV %04Xh,%s' % (M, reg_name(b1)), mem=M)
    if op == 0xF7: M = w(2); return Insn(a, 4, 'MOVB %04Xh,%s' % (M, reg_name(b1, True)), mem=M)
    return Insn(a, 2, 'DB %02Xh,%02Xh ; ???' % (op, b1), stop=True)


def explore(b, entries, valid):
    code = {}
    calls = set()
    work = list(entries)
    while work:
        a = work.pop()
        while valid(a) and a not in code:
            try:
                ins = decode(b, a)
            except IndexError:
                break
            code[a] = ins
            for t in ins.targets:
                if valid(t):
                    work.append(t)
                    if ins.call:
                        calls.add(t)
            if ins.stop:
                break
            a += ins.size
    return code, calls


def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('image')
    ap.add_argument('--entry', action='append', default=[])
    ap.add_argument('--vectors', action='store_true', help='use 0x8000.. JMPS vector table as entries')
    ap.add_argument('--linear', nargs=2, help='linear sweep lo hi instead of recursive descent')
    args = ap.parse_args()
    b = open(args.image, 'rb').read() + b'\xff' * 8
    if args.linear:
        lo, hi = int(args.linear[0], 16), int(args.linear[1], 16)
        a = lo
        while a < hi:
            ins = decode(b, a)
            print('%05X: %-12s %s' % (a, b[a:a + ins.size].hex(), ins.text))
            a += ins.size
        return
    entries = [int(e, 16) for e in args.entry]
    if args.vectors:
        for v in range(0x8000, 0x8200, 4):
            if b[v] == 0xFA:
                entries.append(v)
    valid = lambda x: x < len(b) - 8 and b[x] != 0xFF or (x < len(b) - 8 and b[x + 1] != 0xFF)
    code, calls = explore(b, entries, valid)
    labels = set(calls)
    for ins in code.values():
        labels.update(ins.targets)
    prev = None
    for a in sorted(code):
        ins = code[a]
        if prev is not None and a != prev:
            print('        ; ----')
        if a in calls:
            print('\nsub_%05X:' % a)
        elif a in labels:
            print('loc_%05X:' % a)
        print('  %05X: %-10s %s' % (a, b[a:a + ins.size].hex(), ins.text))
        prev = a + ins.size


if __name__ == '__main__':
    main()
