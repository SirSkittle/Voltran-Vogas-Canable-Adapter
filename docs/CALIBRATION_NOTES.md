# MBE 980 (Vogas) calibration notes

Findings from firmware `#980A793`, the Easimap mk1 definition file
`9800063a.ec2`, and logs from a real dual-ECU (master/slave, single vaporiser)
V8 installation. Addresses are offsets in the 64 KB calibration image (`.ecc`,
little-endian 16-bit words). Other firmware versions may differ.

## Gas injection time

```
gas time = petrol pulse × BASETRANSLATION(petrol pulse) × overall compensation + opening time
```

* **Base translation map** `2160` (16 words, value = raw / 16384). Its axis is the
  fuel-pulse site map `41C0`; on the tested system the sites were
  0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 14, 18, 22, 26, 30 ms (Vogas labels them
  0–15). Linear interpolation between sites.
* **Overall compensation** (live `F7:7C`, × 4/65536): mostly the LPG pressure
  compensation `20B0` (by differential gas pressure) plus temperature terms.
* **Opening time** `0606`: 3D map, 16 × 16 words (raw × 13.13/65536 ms), axes
  differential gas pressure (index map `0808`, 50–200 kPa) × battery voltage
  (site map `4350`, 5–20 V). Selected when `0806` = `0x1234` ("voltage and rail
  pressure"); the alternative "voltage only" map is `4390`. **Vogas does not show
  or write `0606`, `0806` or `4390`.** The generic Voltran base calibration has
  `0606` flat at 2.00 ms.

### Rich overrun / short pulses

On the tested car, overrun (petrol pulse about 2.0–2.5 ms) was pinned at −25 %
short-term trim on LPG while cruise was balanced. Lowering the base map at the
short sites was not enough: with a 2.00 ms opening time, the base map only
controls a few tenths of a millisecond there. The fix was a lower opening time
(1.60 ms) with the base map re-fitted so that pulses from about 4 ms up stayed
unchanged:

| site (ms) | 0 | 1 | 2 | 3 | 4 | 5 | 6 | 7 | 8 | 10 | 11 | 14 | 18 | 22 | 26 | 30 |
|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|---|
| factor | 0.02 | 0.02 | 0.02 | 0.56 | 0.816 | 0.911 | 0.945 | 0.914 | 0.904 | 0.924 | 0.861 | 0.832 | 0.828 | 0.814 | 0.802 | 0.796 |

Re-fit rule for a new opening time: `new factor = old factor + (old − new opening time) / (site ms × compensation at that site)`.
These numbers are specific to that car and its injectors; use them as an
example, not as a calibration.

## Petrol → LPG change-over (hidden)

Firmware `0x26C4C`–`0x26DFC`: the petrol→LPG fade only advances while

* engine speed (`F7:5C`) ≥ `cal[0ECA]` (factory 2000 rpm), **and**
* MAP (`F8:E2`) ≤ `cal[0F80]` (raw, kPa = 5.5 + raw × 511.1/65536; factory 60 kPa).

Once the condition has been met, the rest of the fade runs on its own. The mode
button (Vogas: service 4 `001C`) forces the change and skips this check. Vogas
can't see or write `0ECA`/`0F80`; its setting "Min MAP for change to LPG"
(`71D0`) only gates the low-gas-pressure check.

## Change-over fade tables

`7A00` (petrol factor) and `7C00` (LPG factor): 512 byte entries each,
`0x80` = 100 %, one step = 0.1 s. Index `0x000`–`0x0FF` = LPG → petrol,
`0x100`–`0x1FF` = petrol → LPG. Vogas hides indices `0x100`–`0x131`; its "+5.0 s"
is index `0x132`. The stock calibration switches instantly. A 0.5–1 s ramp
(e.g. 10 % per step) makes the change-over smooth.

## Start-up

* `2084` "Max engine temp for LPG start": if the engine is **started above**
  this temperature, it runs on petrol for "Number of gasoline revs on start"
  (`4100`, by coolant temperature, axis `42F0`) and then changes to LPG. It does
  not allow starting/cranking on LPG; the system always starts on petrol.
* `2070` minimum coolant temperature for LPG, `218A` the same after a petrol start.

## Live data (RAM, as Vogas polls it)

An Easimap address written `23xx` on page `P` is the 16-bit word at `P:xx`.

| page:offset | value | scale |
|---|---|---|
| `F6:5A` | petrol input pulse | × 104.85/65536 ms |
| `FA:30` | petrol output pulse | same |
| `FA:32` | gas injection time | same |
| `F7:5C` | engine speed | rpm |
| `F7:7C` | overall LPG compensation | × 4/65536 |
| `F8:44` | coolant | −30 + raw × 160/65536 °C |
| `F8:9C` | battery | raw × 20/65536 V |
| `F8:E2` | MAP | 5.5 + raw × 511.1/65536 kPa |
| `F8:6A` | gas rail pressure (absolute) | same as MAP |
| `FC:AC` | differential gas pressure | raw × 505.6/65536 kPa |
| `F8:24` | mode | `FFFF` LPG, `FFFE` changing to LPG, `0` petrol, `8xxx` reason for no LPG |
| `F9:72` / `F9:74` | O2 sensor 1 / 2 | raw × 5/65536 V |

## What Vogas writes

Vogas writes only these areas (start/length, hex/decimal), and always the
master's calibration to every ECU. It never reads the slave's calibration.
"Save to file" reads the full 64 KB, so a Vogas-saved `.ecc` does contain the
hidden values.

```
2010/18 2050/16 2070/2 2084/6 208C/2 208E/4 2092/2 2159/1 215C/2 2160/32
218A/2 218E/2 2192/24 21AC/2 21B4/2 2222/4 2226/4 223C/6 2262/32 22A8/2
22F6/4 233E/2 234C/6 2352/2 3800/2176 4100/64 41C0/32 4220/64 42F0/32
4800/512 7060/2 7108/2 71A0/4 71CA/2 7208/2 7308/2 7A00/1024 CC00/512
```
