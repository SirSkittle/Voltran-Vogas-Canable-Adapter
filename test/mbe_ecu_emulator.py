#!/usr/bin/env python3
"""
Emulates a CANable (slcan) with a Voltran Vogas MBE 980 master ECU on the bus,
behaving as decoded from firmware 980x0793 (see docs/MBE_PROTOCOL.md).
Creates a pty; point Wine's COM port at it (dosdevices/comN -> printed path).

  500 kbit/s (S6). PC->ECU 0x0CBE1101, ECU->PC 0x0CBE0111 (master only).
  ISO-TP framing without flow control. Also streams the 0x0CC00003 broadcast.
"""
import os, sys, time, threading, tty, select, random

# Fault injection for test/fault_test.c. Commands are read from the file named
# in EMU_CTRL (one per line, the file is deleted after reading):
#   reset              clear all faults
#   silent_after N     after N more successful writes, program half of the next
#                      chunk (power cut / bus loss mid-write) and stop answering
#   a5_after N         after N more successful writes, answer the next one A5
#   relock_after N     after N more successful writes, reset (locks again)
#   drop P             lose each ECU->PC reply frame with probability P
#   dropcf             lose the first consecutive frame of the next long reply
#   no_e2              next commit answers C2 but never finishes
#   die_after N        after N more successful writes, the adapter disappears
#   ffreply            answer the next request with FF FF FF FF FF FF (seen after ignition on)
CTRL = os.environ.get("EMU_CTRL")
F = {}

master, slave = os.openpty()
tty.setraw(slave)
print(os.ttyname(slave), flush=True)

lock = threading.Lock()
st = {"open": False, "bitrate": None, "locked": True}
MEM = bytearray(0x10000)
MEM[0xC000:0xC008] = b"#980A793"
MEM[0xBFC8:0xBFCC] = b"#ATA"
MEM[0x0520:0x0524] = bytes([0x12, 0x34, 0x56, 0x78])
CAL = bytearray((i * 7 + 3) & 0xFF for i in range(0x10000))   # class 1 calibration bank
rxbuf = {"want": -1, "data": b""}
INACTIVE = bytearray(b"\xff" * 0x10000)      # erased inactive calibration bank
MARK = bytearray(b"\xff" * 0x10000)          # seg 0x11: 00 = byte written by the PC
CAL[0xFFFF] = 0x05                             # generation byte of the active bank
if os.environ.get("EMU_CAL"):                   # start from a real calibration (.ecc, 0000-FFFD)
    _c = open(os.environ["EMU_CAL"], "rb").read()
    CAL[:len(_c)] = _c
st["commit"] = None
RX, TX = 0x0CBE1101, 0x0CBE0111


def log(s):
    sys.stderr.write("%.3f %s\n" % (time.time() % 100, s)); sys.stderr.flush()


def can_send(cid, data):
    data = bytes(data) + bytes(8 - len(data))
    if cid == TX:
        if F.get("drop") and random.random() < F["drop"]:
            log("FAULT: lost reply frame %s" % data.hex()); return
        if F.get("dropcf") and data[0] == 0x21:
            F.pop("dropcf"); log("FAULT: lost consecutive frame"); return
    line = "T%08X8%s\r" % (cid, data.hex().upper())
    with lock:
        if st["open"] and st["bitrate"] == "6":
            os.write(master, line.encode())


def send_msg(msg):
    if len(msg) > 80:   # real ECU: 80-byte reply buffer at FB80h, overflow -> corruption + watchdog reset
        log("!!! REPLY OF %d BYTES WOULD OVERFLOW THE ECU BUFFER - ECU RESETS" % len(msg))
        st["locked"] = True
        return
    if F.pop("ffreply", None):
        log("FAULT: answering FF FF FF FF FF FF instead of " + msg.hex())
        can_send(TX, [6, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF]); return
    log("ECU> " + msg.hex())
    if len(msg) <= 7:
        can_send(TX, [len(msg)] + list(msg))
        return
    can_send(TX, [0x10, len(msg)] + list(msg[:6]))
    seq, p = 1, 6
    while p < len(msg):
        can_send(TX, [0x20 + (seq & 15)] + list(msg[p:p + 7]))
        seq += 1; p += 7


def handle(msg):
    log("PC>  " + msg.hex())
    if F.get("silent"):
        log("FAULT: silent, request ignored"); return
    svc = msg[0]
    if svc == 1:
        if msg[1] != 0:
            return send_msg(b"\xA8")
        cnt, cls, seg, addr = msg[2], msg[3], msg[4], (msg[5] << 8) | msg[6]
        if st["locked"]:
            return send_msg(b"\xA3")
        src = CAL if cls == 1 else MEM
        if cnt == 0:   # scattered read: one byte per low address, high byte = msg[5]
            return send_msg(b"\x81" + bytes(src[(msg[5] << 8) | lo] for lo in msg[6:]))
        if cls not in (0, 1) or (cls == 0 and seg != 0):
            return send_msg(b"\xA9")
        return send_msg(b"\x81" + bytes(src[addr:addr + cnt]))
    if svc == 2:
        if st["locked"]:
            return send_msg(b"\xA9")              # firmware: locked -> A9 for writes
        if msg[1] == 2:
            n, cls, seg, a = msg[2], msg[3], msg[4], (msg[5] << 8) | msg[6]
            data = msg[7:7 + n]
            if cls != 1 or len(data) != n:
                return send_msg(b"\xA9")
            for k, mode in (("die_after", "die"), ("silent_after", "silent"), ("a5_after", "a5"), ("relock_after", "relock")):
                if k in F:
                    if F[k] > 0:
                        continue
                    F.pop(k)
                    if mode == "die":
                        log("FAULT: adapter disappears"); os._exit(3)
                    if mode == "a5":
                        log("FAULT: A5 for write at %04X" % a); return send_msg(b"\xA5")
                    if mode == "relock":
                        log("FAULT: ECU reset before write at %04X" % a); st["locked"] = True
                        return send_msg(b"\xA9")
                    if mode == "silent":
                        for i, b in enumerate(data[:n // 2]):
                            INACTIVE[a + i] &= b; MARK[a + i] = 0
                        log("FAULT: programmed %d of %d bytes at %04X, then silent" % (n // 2, n, a))
                        F["silent"] = True
                        return
            for i, b in enumerate(data):
                old = INACTIVE[a + i]
                if (old & b) != b:                 # flash can only clear bits
                    log("!!! PROGRAM OVER NON-ERASED BYTE at %04X" % (a + i))
                    return send_msg(b"\xA5")
                INACTIVE[a + i] = b; MARK[a + i] = 0
            for k in ("die_after", "silent_after", "a5_after", "relock_after"):
                if k in F:
                    F[k] -= 1
            return send_msg(b"\x82")
        if msg[1] == 3:
            send_msg(b"\xC2\x4E\x20")
            if F.pop("no_e2", None):
                log("FAULT: commit never finishes"); return
            st["commit"] = time.time() + 1.5        # background copy + bank switch
            return
        return send_msg(b"\xA8")
    if svc == 4:
        sub = (msg[1] << 8) | msg[2]
        if sub == 0x5E:
            return send_msg(b"\xE4\x00\x5E" + bytes(MEM[0x520:0x524]))
        if sub == 0x0E:
            return send_msg(b"\xE4\x00\x0E\x01\x02\x03")
        if sub == 0x0D:
            return send_msg(b"\xE4\x00\x0D" + bytes(range(1, 10)) + b"\x00")
        if sub == 0x1E:
            if msg[3] != 1:
                return send_msg(b"\xAC")
            if bytes(msg[4:7]) == MEM[0xBFC9:0xBFCC]:
                st["locked"] = False
                return send_msg(b"\x84")
            return send_msg(b"\xA3")
        return send_msg(b"\xAB")
    log("!!! UNEXPECTED SERVICE %02X" % svc)


def finish_commit():
    for i in range(0xFFFF):
        if MARK[i]:
            INACTIVE[i] = CAL[i]
    g = (CAL[0xFFFF] + 1) & 0xFF
    INACTIVE[0xFFFF] = 0 if g == 0xFF else g
    CAL[:] = INACTIVE
    INACTIVE[:] = b"\xff" * 0x10000
    MARK[:] = b"\xff" * 0x10000
    log("commit done: bank switched, generation %02X" % CAL[0xFFFF])
    send_msg(b"\xE2")


def poll_ctrl():
    if not CTRL or not os.path.exists(CTRL):
        return
    try:
        lines = open(CTRL).read().split("\n"); os.remove(CTRL)
    except OSError:
        return
    for l in lines:
        w = l.split()
        if not w:
            continue
        if w[0] == "reset":
            F.clear(); log("FAULT: cleared")
        elif w[0] in ("dropcf", "no_e2", "ffreply"):
            F[w[0]] = True
        elif w[0] == "drop":
            F["drop"] = float(w[1])
        else:
            F[w[0]] = int(w[1])
        log("FAULT: set %s" % l)


def broadcast():
    a = 0xFD8E
    tick = 0
    while True:
        time.sleep(0.002)
        tick += 1
        if tick % 10 == 0:
            poll_ctrl()
        if st["commit"] and time.time() > st["commit"]:
            st["commit"] = None
            finish_commit()
        can_send(0x0CC00003, [a & 0xFF, a >> 8, 0xC4, 0x09, 0, 0, 0, 0])
        a = 0xFD8E if a > 0xFDC8 else a + 2


threading.Thread(target=broadcast, daemon=True).start()
buf = b""
while True:
    r, _, _ = select.select([master], [], [], 0.5)
    if not r:
        continue
    try:
        buf += os.read(master, 4096)
    except OSError:
        time.sleep(0.1); continue
    while b"\r" in buf:
        line, buf = buf.split(b"\r", 1)
        line = line.decode(errors="replace").strip()
        if not line:
            continue
        c = line[0]
        if c == "C":
            st["open"] = False
        elif c == "S":
            st["bitrate"] = line[1:]
        elif c == "O":
            st["open"] = True
        elif c == "V":
            os.write(master, b"V16e7497-emulated\r")
        elif c == "T" and st["open"] and st["bitrate"] == "6":
            cid = int(line[1:9], 16); dlc = int(line[9]); d = bytes.fromhex(line[10:10 + 2 * dlc])
            if cid == RX and d:
                t = d[0] >> 4
                if t == 0:
                    handle(d[1:1 + (d[0] & 15)])
                elif t == 1:
                    rxbuf["want"] = d[1]; rxbuf["data"] = d[2:8]
                elif t == 2 and rxbuf["want"] >= 0:
                    rxbuf["data"] += d[1:8]
                    if len(rxbuf["data"]) >= rxbuf["want"]:
                        msg = rxbuf["data"][:rxbuf["want"]]; rxbuf["want"] = -1
                        handle(msg)
        elif c == "t":
            log("unexpected std frame " + line)
