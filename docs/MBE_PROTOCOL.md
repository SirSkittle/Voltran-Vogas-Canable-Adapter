# Voltran Vogas MBE 980 ECU: CAN protocol

This was decoded from the ECU firmware `980x0793.H86` (Vogas MBE mk4 Full Upgrade), and cross-checked against `0722` and `0791`, which have identical structure. `0630` (mk1) handles CAN differently and isn't covered. Addresses below refer to the 0793 image as converted by `tools/h86.py`; `tools/c166dis.py` disassembles it.

**Status:** confirmed on a real dual-ECU system (master and slave both `#980A793`):
- every request got the predicted reply;
- the lock (`A3`) → unlock with `"ATA"` (`84`) → read sequence works;
- multi-frame replies arrive as `10 LL …` / `21 …`;
- calibration writes and commits work on both ECUs.

The lock survives until the ECU loses power.

Note: reply frames are padded with stale buffer bytes, and the ISO-TP length can exceed the bytes the ECU actually filled (`000E` reports 13). In one run the master sent a single stray frame `16 FF FF FF FF FF FF FF` in place of the `000E` reply. A client should time out and retry.

## Hardware

- MCU: Infineon C167-family. The on-chip CAN module sits at `EF00h`.
- Bit timing `EF04h = 3441h` gives 500 kbit/s. All IDs are 29-bit.
- The PC tool talks through MBE's **963 USB-CAN comms interface** (`USB\VID_FEFE&PID_0001`), wired with two wires to the ECU's 2-pin CAN plug.

## Message objects

| obj | ID | dir | use |
|---|---|---|---|
| 1, 2 | `0x0CC00003` | tx/rx | master↔slave broadcast: `[addrLo addrHi valLo valHi 0 0 0 0]` |
| 12 | `0x0CBE1101` master / `0x0CBE1201` slave | rx | PC → ECU |
| 13 | `0x0CBE0111` master / `0x0CBE0112` slave | tx | ECU → PC |
| 15 | – | rx | – |

- `sub_09658` picks the master or slave pair from flag bit `FD5Ah.10`.
- The ID table at `96C6h` has room for 8 channels: `0x0CBE1n01` / `0x0CBE01n1`, n = 1..8.
- Vogas.exe builds the same IDs: `0x0CBE1001 + (n<<8)` and `0x0CBE0110 + n`.

## Transport (ISO 15765-2 style, no flow control)

The CAN interrupt (`XP0INT` → `095C4h`) copies all 8 data bytes of every object-12 frame into a 64-byte ring buffer at `F900h`, ignoring DLC. The main loop (`29020h`) parses frames from that buffer:

| byte 0 | meaning |
|---|---|
| `0L` | single frame, L (≤7) payload bytes follow |
| `10 LL` | first frame, total length LL (8 bit), 6 payload bytes |
| `2N` | consecutive frame, 7 payload bytes |

Replies use the same framing.

**Buffer limit:** request and reply messages live in an 80-byte buffer
(`FB80h`–`FBCFh`), and the firmware doesn't check lengths. A reply longer than
80 bytes (for example a service-1 read of 128 bytes) overwrites the TX pointer
at `FBD0h` and the counters. The ECU then streams garbage frames and resets
through its watchdog, which also re-locks it. This was seen on the real car.
Keep reads at 64 bytes or less.

The consecutive-frame counter is not wrapped (`0x2F` is followed by `0x30`). The ECU sends consecutive frames back to back, without waiting for a flow-control frame, and it never sends one itself. The reassembled message is stored at `FB80h`; byte 0 is the service.

## Services (request byte 0) and replies

The reply byte 0 is the service number OR `80h` (OK) or OR `C0h`/`E0h` (OK with data/info). `Ax` means an error:

| reply | meaning |
|---|---|
| `A3` | locked or bad key |
| `A5` | flash program fail |
| `A8` | bad sub-function |
| `A9` | bad parameter / busy |
| `AA` | bad erase magic |
| `AB` | unknown service-4 command |
| `AC` | bad key format |

### 1: read memory (read-only)

```
req: 01 00 <count> <class> <seg> <addrHi> <addrLo>
rep: 81 <count bytes>
```

- **class 0:** reads `seg:addr`. If seg is 0 and the address is `F000h` or above, the address is remapped to `addr - F000h + E07Ah`.
- **class 1:** reads the calibration flash bank. The ECU picks seg `12h` or `13h` from `FD4Eh.3`, so the seg byte is ignored.
- **count 0 (scattered read):** `01 00 00 <class> <seg> <addrHi> <lo1> <lo2> …` reads one byte at each `addrHi:loN`.
- Byte 1 must be `00`, or the reply is `A8`.
- **Every read returns `A3` until the ECU has been unlocked.** The lock (`FD3Eh.10`) is set at every boot.

### 2: calibration write (double-buffered)

- `02 02 <n> 01 <seg> <addrHi> <addrLo> <data…>` programs n bytes (keep the request ≤ 80 bytes, so n ≤ 64) into the **inactive** bank (seg `13h` if running from `12h`, and the other way round). It also programs `00` at `11h:addr` to mark the byte as written. Replies:
  - `82` OK;
  - `A5` flash verify failed (byte not erased);
  - `A9` locked, wrong class, or engine running (`FAE4h` ≥ 50).
- `02 03` → `C2 4E 20` (allow 20 000 ms), then the background task (`0x28ACC`) runs:
  1. copies every unmarked byte from the active bank;
  2. writes the generation byte at `FFFF` = old + 1 (`FF` → `00`);
  3. switches `FD4E.3`;
  4. erases the old bank and seg `11h`.
- It then sends an unsolicited single frame `01 E2`.
- At boot the bank with the higher generation byte wins, and an erased bank (`FF`) is ignored. If both banks hold data, the older one is erased.
- The spare bank is only erased by step 4 of a commit. After an interrupted write it keeps the bytes already programmed (its generation byte is still `FF`, so it is ignored at boot, not erased). Programming the same values again verifies; different values fail with `A5` until a commit has cleared the bank.
- Never send `03 01 ? "Era"`, `04 00 0B "G"` or `04 00 14 "E"`: these erase the program flash.

### 3: erase (never send)

`03 01 ?? 'E' 'r' 'a'` → `C3 27 10`, then erases.

### 4: commands

The sub-command is a 16-bit value in bytes 1–2.

| sub | request | reply | effect |
|---|---|---|---|
| `000D` | `04 00 0D` | `E4 00 0D` + 9 bytes from `F6EEh` + `00` | read-only info (refused if `FDDEh.11`) |
| `000E` | `04 00 0E` | `E4 00 0E` + 3 bytes from `F716h` | read-only info |
| `005E` | `04 00 5E` | `E4 00 5E` + 4 bytes from `00:0520h` (boot block) | read-only info |
| `001E` | `04 00 1E 01 k1 k2 k3` | `84` / `A3` / `AC` | **unlock**: k1..k3 must equal `00:BFC9h..BFCBh` (`"ATA"` in all four images, stored as `"#ATA"` at `BFC8h`) |
| `0015` | `04 00 15 'F'` | `C4 00 15 03 E8`, later `E4 00 15` | actuator test (never send) |
| `0022` | `04 00 22 hi lo` | `C4 00 22 03 E8`, later `E4 00 22` | actuator test (never send) |
| `001C` | `04 00 1C 'Output' …` | – | output test (never send) |
| `0014` | `04 00 14 'F'/'T'/'E' …` | – | mode change; `'E'` erases flash (never send) |
| `000B` | `04 00 0B 'G'` | `C4 00 0B 27 10` | flash sector erase (never send) |

## ECU identification

`00:C000h` holds the ID string, for example `#980A793` (`#980A722`, `#980A791`, …). Vogas's RS232 search accepts IDs that start with `#9` (application) or `#8` (boot mode). Over CAN, the ID is read with service 1 once the ECU is unlocked.

## Safe probe sequence (`mbeprobe`)

1. `04 00 5E`
2. `04 00 0E`
3. `04 00 0D`
4. `01 00 08 00 00 C0 00` → expect `A3`
5. `04 00 1E 01 41 54 41` → expect `84`
6. `01 00 08 00 00 C0 00` → expect `81 "#980A7xx"`
7. `01 00 04 00 00 BF C8`

Steps 1–7 are sent to the master and then to the slave channel.
