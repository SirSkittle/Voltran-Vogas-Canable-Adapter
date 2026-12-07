# Vogas MBE + CANable

Use the original **Voltran Vogas MBE** PC software (mk4, `Vogas.exe`) with a cheap
**CANable / CANable 2.0 USB-CAN adapter (slcan firmware)** instead of MBE's
discontinued *963 USB-CAN comms interface*.

`Vogas.exe` is not modified. A small DLL placed in its folder emulates the 963
box and sends the ECU traffic through the CANable. A command-line tool
(`mbecal`) adds a few things Vogas cannot do: a quick status overview, full
backups, restores, and some calibration values Vogas doesn't show.

> **Disclaimer.** This is an independent, reverse-engineered project. It is not
> affiliated with or endorsed by Voltran or MBE Systems. It writes to the
> calibration memory of an engine control unit; a wrong calibration can make an
> engine run badly or damage it. Use it at your own risk, keep backups, and only
> change what you understand. Vogas, Voltran and MBE are names of their
> respective owners. No Voltran/MBE software or firmware is included here; you
> need your own copy of Vogas.
> I´m not responsible for wrong fuel maps, broken ecus or you setting your car on fire.

> **AI-assisted code.** Most of the reverse engineering, code and documentation
> in this repository was produced with an AI assistant (Claude, by Anthropic).
> The maintainer has tested it, on an ECU emulator with fault injection and on one
> real dual-ECU installation, but has **not reviewed every line**. Read the code
> before you rely on it, and treat untested paths with extra care.

## What you need

| | Tested | Notes |
|---|---|---|
| PC software | Vogas mk4 (`Vogas.exe`, 32-bit) | other MBE programs that use the 963 box may work but are untested |
| ECU | Vogas MBE 980, firmware `#980A793`, master + slave (dual ECU, single vaporiser) | single-ECU systems should work (the slave is simply absent); other firmware versions: reading should work, `mbecal` writes are refused |
| Adapter | CANable 2.0 with the **slcan** firmware | any Lawicel-slcan USB-CDC adapter should work. **candleLight / gs_usb firmware is not supported** (flash slcan) |
| Windows | Windows 11 (64-bit) | should also work on Windows 7–10. The DLL is 32-bit because Vogas is; it also runs under Wine |

## Wiring

The CANable needs three connections: **CAN-H**, **CAN-L** and **ground**. The
MBE 980 bus runs at 500 kbit/s with 29-bit IDs.

On the installation this was developed on, the ECU harness has two diagnostic
plugs in the engine bay:

| Plug | Pins |
|---|---|
| small 2-pin connector | CAN bus (CAN-H, CAN-L) |
| large 6-pin connector | power, ground and other supply/sensor voltages |

![CANable connected to the Vogas diagnostic plugs](docs/images/wiring_canable.jpg)

*Red = CAN-H and green = CAN-L into the 2-pin plug; black = ground from the
6-pin plug.*

> Plug layout and wire colours can differ between installations. Check with a
> multimeter before connecting: with the ignition on, CAN-H and CAN-L each sit
> at about 2.5 V to ground, and the resistance between them (ignition off) is
> typically 60 Ω (bus terminated at both ends) or 120 Ω (one end). Never
> connect the CANable to a pin that carries battery voltage.

## Install

Pre-built files are on the repository's **Releases** page (zip with `SHA256SUMS.txt`). Or build them yourself, see "Building".

1. Install Vogas as usual. You do **not** need the MBE USB driver.
2. Find the folder that contains `Vogas.exe` (right-click the Vogas shortcut →
   *Open file location*).
3. Copy `msimg32.dll` and `VogasCANable.ini` into that folder (Windows asks for
   admin rights if it is under Program Files).
4. Plug in the CANable, connect it to the ECU, switch the ignition on.
5. Start Vogas. It finds the "interface" and the ECU(s). If the CANable is
   plugged in later, Vogas picks it up as soon as it appears.

To uninstall, delete the two files.

### Antivirus warnings

Some antivirus programs may flag `msimg32.dll`. It is unsigned, it is loaded
in place of a Windows DLL, and it patches another program's imports at run
time; that is how it works, but malware uses the same techniques. To check
your files:

* compare them with `SHA256SUMS.txt` from the release
  (`certutil -hashfile msimg32.dll SHA256` in a command prompt), or
* build them yourself from this source (see "Building").

If your antivirus quarantines the DLL, Vogas will simply not find the
interface (and even with `Log=1` no log is written). Add an exception for the Vogas folder only
after you have verified the files.

## Settings (`VogasCANable.ini`)

```ini
[slcan]
Port=auto        ; or COM5 etc. "auto" finds known CANable USB IDs
UsbId=           ; extra "VID_xxxx&PID_yyyy" for auto-detection of other slcan adapters
Bitrate=500      ; kbit/s: 10 20 50 100 125 250 500 800 1000 (MBE 980: 500)
Log=0            ; 1 = write %TEMP%\VogasCANable.log (for troubleshooting)
LogMaxMB=20      ; above this size the log is renamed to VogasCANable.old.log and a new one starts
AllowWrite=1     ; 0 = refuse every calibration write
ForceCommit=0    ; recovery only, see "If a write fails"
```

## Log

Logging is off by default. Set `Log=1` in `VogasCANable.ini` when you need it
(troubleshooting, a bug report, or live-data analysis). The log is
`%TEMP%\VogasCANable.log` (paste that into Explorer's address bar). It is
appended to on every run; each run starts with a `==== VogasCANable loaded into
…` line. Every interface command (`BOX>` / `BOX<`) and ECU reply (`ECU<`) is
logged, including Vogas's live-data polling, so it grows by several MB per
hour of live data. When it gets bigger than `LogMaxMB` (default 20 MB), it is
renamed to `VogasCANable.old.log` at the next start and a new log begins.
`tools/rtlog.py` turns a log into a CSV of live data. If `Log=1` and the file
still doesn't appear, Windows didn't load the DLL from the program folder.

## Screenshots

Vogas running with the CANable, dual-ECU system, live data on petrol (waiting
for coolant temperature) and on LPG:

![Vogas live data on petrol](docs/images/vogas_petrol.png)

![Vogas live data on LPG](docs/images/vogas_lpg.png)

Tank level page:

![Vogas tank level page](docs/images/vogas_tank_level.png)

## What works

* ✅ interface detection, master + slave ECU set-up, security unlock
* ✅ reading the calibration
* ✅ live data
* ✅ writing a calibration (both ECUs), tested on an emulator with fault
  injection and on a real dual-ECU installation
* ✅ the mode button / forced change-over command
* ❌ firmware upgrade, flash erase, test outputs, data logger: refused (logged as
  `REFUSED` / `NOT SUPPORTED`). See "Firmware flashing" below.

## How writes are protected

The ECU keeps two calibration banks. A write programs the spare bank, then a
"commit" switches banks. The driver adds:

* **Commit guard:** if any part of a write failed, the commit is refused
  (`REFUSED commit` in the log), so the ECU never switches to a half-old,
  half-new calibration. It keeps running the old one.
* No retries of failed flash-programming steps; sequence checks on multi-frame
  replies; a retry when the ECU's first reply after power-up is garbage.
* Only calibration data (class 1, below `FFFE`) can be written. Program-flash
  erase commands are always blocked.

Before writing: engine **off**, ignition **on**, ideally a battery charger
connected. The ECU refuses writes while the engine runs.

### If a write fails

1. **Write again without changing anything.** The spare bank already holds
   part of the same data; programming the same values again verifies, so the
   retry normally completes and commits.
2. If you changed values in between, the retry can keep failing with `A5`
   (flash verify failed): the spare bank holds parts of two different writes,
   and the ECU only erases it after a commit. To recover:
   - set `ForceCommit=1` in `VogasCANable.ini` (Vogas can stay open);
   - write once more. The commit goes through (`FORCED commit` in the log), the
     ECU switches banks and erases the spare one. **The ECU now runs a mix of
     old and new values;**
   - set `ForceCommit=0` and **write the complete calibration again right
     away**; that write goes into a clean bank and commits normally;
   - read back and check before driving.

## mbecal.exe

Command-line tool that uses the same DLL. Copy it next to `msimg32.dll` and
`VogasCANable.ini`, **close Vogas** (it holds the COM port), and run it from a
command prompt in that folder. Commands work with or without leading dashes.

| Command | What it does |
|---|---|
| `mbecal status` | Key settings of both ECUs side by side (firmware, change-over limits, injector opening time, temperatures, pressures, base map, whether master and slave match) plus a live snapshot. Writes nothing. |
| `mbecal read <file.ecc> [--slave]` | Full calibration backup (`0000`–`FFFD`), same format as Vogas's "save calibration". |
| `mbecal write <file.ecc> [--yes]` | Restores a file to both ECUs: every writable area that differs, including the values Vogas can't write. Shows what changes and asks for `YES`. Read-back check afterwards. |
| `mbecal switchover <rpm> <kPa> [--yes]` | Sets the hidden petrol→LPG change-over limits (factory 2000 rpm, 60 kPa). Range 1000–3000 rpm, 30–100 kPa. |
| `mbecal opentime <ms> [--no-refit] [--yes]` | Sets the LPG injector opening-time map (`0606`) flat to `<ms>` (0.5–4.0) and re-fits the base translation map so the gas pulses stay the same. See below. |

`--master-only` limits a write to the master ECU (for testing; master and slave
should always hold the same calibration).

mbecal only writes the areas Vogas itself writes, plus three items Vogas
doesn't know: the change-over limits (`0ECA`, `0F80`) and the LPG injector
opening-time map (`0606`), which `mbecal opentime` changes together with the
base map (`2160`, a Vogas area). These addresses were found in firmware `#980A793`,
so **mbecal refuses to write to ECUs with any other firmware**.

> **If you change the opening-time map (`0606`), always write with mbecal from
> then on.** Vogas can't write it: writing a file from Vogas would change the
> base map but keep whatever opening time the ECU has, and the two only fit
> together.

### Injector opening time (`mbecal opentime`)

The gas injection time is `petrol pulse × base map factor × compensation +
opening time`. The generic Voltran base calibration has a flat **2.00 ms**
opening time, which Vogas can't show or change. With fast injectors that is
too long: short pulses (overrun, light load) then get too much gas, and the
base map can't take it out because its factors can't go below zero. Symptom:
short-term fuel trims pinned at about −25 % on overrun on LPG while cruise is
fine.

`mbecal opentime 1.6` sets the map flat to 1.60 ms and, by default, raises the
base map factors (`factor += (old − new) / (site ms × 0.9)`) so that every gas
pulse stays within a few percent of what it was. So the command alone changes
almost nothing in how the engine runs; it gives the base map room. Then lower
the short-pulse sites (e.g. 1–3 ms) in Vogas, a little at a time, and check the
fuel trims. `--no-refit` changes only the opening time (every gas pulse changes
by the difference), for people who re-fit the map themselves.

Limits: it only changes a flat map (it refuses a map with different values per
cell), and a factor that would go below 0 or above 3.99 is clamped and
reported. On the car this was developed on, 1.60 ms plus lower short-pulse
sites fixed the overrun trims; see
[docs/CALIBRATION_NOTES.md](docs/CALIBRATION_NOTES.md).

What the hidden values do, and other calibration findings, are in
[docs/CALIBRATION_NOTES.md](docs/CALIBRATION_NOTES.md).

## Firmware flashing

Not supported, on purpose. Erasing the ECU's program flash and failing to
reprogram it leaves a dead ECU, and these ECUs are no longer made.

Letting the erase commands through would not be enough anyway: the 963 box
functions Vogas uses for firmware upgrades (classes 05 and 09) and the ECU's
boot mode were never decoded. The source has a build switch,
`MBE_FIRMWARE_FLASHING`, that marks every place where that work would go:
building with `-DMBE_FIRMWARE_FLASHING` stops with an `#error` at each of them.
If you implement it, test on a spare ECU on the bench, never on the only ECU in
a car.

## Building

Linux or WSL with mingw-w64 (`i686-w64-mingw32-gcc`):

```bash
sh build.sh
```

Output in `dist/`: `msimg32.dll`, `VogasCANable.ini`, `mbecal.exe`, and
`mbeprobe_*.exe` (a stand-alone, read-only ECU check).

The DLL uses no C runtime, only kernel32/user32/advapi32/setupapi/gdi32.

## Testing without a car

`test/mbe_ecu_emulator.py` emulates a CANable with an MBE 980 ECU behind it
(on a pty), following the decoded firmware protocol, with fault injection.

```bash
sh test/run_tests.sh
```

This runs, under Wine:

* `box_write_test`: drives the DLL the way Vogas does for a write;
* `fault_test`: the ECU going silent mid-write, `A5`, ECU reset, lost frames,
  a commit that never finishes, the adapter disappearing, `ForceCommit`
  recovery. After every case the active calibration must be completely old or
  completely new;
* an mbecal write and read-back.

You can also run Vogas itself under Wine against the emulator: start the
emulator, link a Wine COM port to the printed pty, and run Vogas with
`WINEDLLOVERRIDES=msimg32=n,b`.

## How it works

* Windows loads `msimg32.dll` from the program folder first. The DLL forwards
  the five real msimg32 functions and patches the program's imports (SetupDi*,
  CreateFile, ReadFile, WriteFile, DeviceIoControl, CloseHandle), including
  Vogas's MSLU `CreateFileW` slot.
* It reports one fake USB device and answers the MBE 963 protocol
  (`[class, function, data…]` → `[status, data…]`), see
  [docs/MBE_USB_PROTOCOL.md](docs/MBE_USB_PROTOCOL.md).
* ECU transactions go out as ISO-TP-style frames, see
  [docs/MBE_PROTOCOL.md](docs/MBE_PROTOCOL.md).
* Vogas is kept from opening the CANable's COM port during its own RS232 ECU
  search.

## Tools (`tools/`, Python 3)

| Tool | Purpose |
|---|---|
| `rtlog.py` | live data CSV from a `VogasCANable.log` |
| `obdmerge.py` | merges an OBD-app CSV (fuel trims) with that CSV, finding the clock offset from rpm. The PID names are those of a German-language OBD app; adjust the table for yours |
| `trimstats.py` | fuel trims per petrol-pulse range, overrun and idle, from merged logs |
| `log2ecc.py` | rebuilds the calibration areas a log contains |
| `ecc_tool.py` | decodes an `.ecc` with an Easimap `.ec2` definition file (not included) |
| `h86.py`, `c166dis.py` | firmware image converter and minimal C166 disassembler, used for the protocol research |

## Support and contributions

This is a hobby project, provided as is. Bug reports and results from other
systems are welcome as GitHub issues; help is best effort, with no guarantee
of an answer or a fix.

When reporting a problem, please include:

* your ECU firmware (shown by `mbecal status` or in Vogas) and whether it is a
  single or dual-ECU system;
* your adapter and its firmware (slcan);
* the log (`Log=1`, see "Log") from a run that shows the problem.

Questions about tuning a specific car or LPG system in general are out of
scope; ask your installer or an LPG forum. Pull requests with fixes,
support for other firmware versions, or test results are welcome.

## License

Copyright (C) 2026 the Voltran-Vogas-Canable-Adapter contributors.

This program is free software: you can redistribute it and/or modify it under
the terms of the GNU General Public License as published by the Free Software
Foundation, either version 3 of the License, or (at your option) any later
version. It is distributed WITHOUT ANY WARRANTY; see [LICENSE](LICENSE) for
the full text.

In short: you may use, change and share it, but anything you distribute that
is based on it, as source or binaries, must also come with its source code
under the GPL.
