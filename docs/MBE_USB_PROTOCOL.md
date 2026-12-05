# MBE USB interface protocol (963 USB-CAN box), as used by Vogas.exe mk4

Recovered from `Vogas.exe` (mk4, sha256 `05cd72e9…`). Addresses refer to that build.

## Device access

- The device is found with SetupDi on a device-interface GUID. The path must contain `VID_FEFE` (or `VID_0BE7`, which uses a second transport, not covered here).
- Vogas opens three handles: `<path>` (main), `<path>\PIPE00` (input) and `<path>\PIPE01` (output). The open goes through the MSLU `CreateFileW` slot at `0x6788B8`.
- A transaction (`0x52e120`) is `WriteFile(PIPE01, [cls, fun, data…])` followed by `ReadFile(PIPE00, rxmax+1)`, which returns `[status, data…]`.
- Status codes (`0x52e2b0`): 0 and 4 = OK; 1/2 → `0x80000080`; 3/5 → `0x80000100`; 6 → `0x80008000`; 7 → `0x80004000`; 8 → `0x80001000` (busy / in progress); 9 → `0x80000400`; 10 → `0x80000800`; 11 → `0x80002000`.

## Initialisation (device poll, `0x52c190`)

| cls/fun | name | reply used by Vogas |
|---|---|---|
| 00/00 | Get Identifier | 9 ASCII bytes. Char[1] == `'8'` means boot mode. The string must be at least 8 characters (the emulator sends `963A10100`). |
| 00/01 | Get Boot Block Id | 8 bytes |
| 00/02 | Get Serial Number | 8 bytes |
| 00/03 | Get Supported Classes | **32 bytes** = four 64-bit big-endian masks, stored at dev+0x6C. The device kind is taken from byte 0: `(b0 & 0x1E)==0x1E` → kind 2 (CAN interface); `b0&1` → +4; `b1&0x40` → +1. CAN ECUs are only attached to devices of kind **exactly 2**. |
| 01/00 | Get Device Type | 1 byte (dev+0x8C) |
| 03/00 | Get Buffer Size | 2 bytes |

## CAN ECU set-up (`0x534010`, up to 4 ECUs per interface)

```
02/05 Setup CAN Message  [port, obj, id32 BE, flags, word BE]
  ECU n: obj 2n+1 = TX id (flags 0), obj 2n+2 = RX id (flags 4)
```

Vogas registers `0x0CBE1101/0x0CBE0111` and `0x0CBE1201/0x0CBE0112` (node 1 and 2).

## Transactions with the ECU

```
04/00 Start Single Frame Transaction
      [port, txObj, txlen, retries(3), port, rxObj, rxlen, tmoHi, tmoLo(100 ms), payload…]
04/01 Read Single Frame Transaction  -> [result(0 = ok), len, payload…]
```

The payload is an ECU message (services 1–4, see `MBE_PROTOCOL.md`). The box does the ISO-TP framing itself.

## Buffered transfers

```
06/00 Start Buffered Data Upload (ECU -> box buffer)
      [port, txObj, port, rxObj, 0, tmo(2), len(2), addr(2), seg, class, retries]
06/02 Get Data Transfer Progress -> [error, x, x]; status 8 = still running
03/01 Set Buffer Pointer [hi, lo]
03/03 Read Data From Buffer [n ≤ 61] -> [count, data…]
03/04 Write Data To Buffer [count ≤ 61, data…] -> [written]
06/01 Start Buffered Data Download (box buffer -> ECU, same 14-byte layout as 06/00)
      the box sends ECU 02 02 chunks; Vogas then sends 02 03 itself (04/00) and polls
02/09 Receive CAN Message [port, rxObj] -> [dlc, d0..d7] (an error status means no frame yet)
      Vogas waits here for the ECU's "01 E2" commit-complete frame
```

Vogas reads the calibration as class 1, seg 0, for example `0x2010` (18 bytes) … `0x7A00` (1024 bytes), `0xCC00` (512 bytes).

## Other classes (named in Vogas.exe, not emulated)

| class | commands |
|---|---|
| 05 | code download |
| 07 | data logger |
| 08 | read/write data on USB ECUs |
| 09 | code erase/write |
| 0A | legacy command, virtual mapping knob |
| 0B | protocol switch |
| 0C | lock-down / group security |
| 0D | test output/input |
