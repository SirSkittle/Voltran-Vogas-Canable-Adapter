#!/bin/sh
# Runs the driver tests under Wine against the ECU emulator (Linux, no hardware).
#   test/run_tests.sh            uses a throwaway Wine prefix in a temp folder
#   WINEPREFIX=... test/run_tests.sh   reuses an existing prefix
# Needs: wine, python3, i686-w64-mingw32-gcc. Run ./build.sh first.
set -e
cd "$(dirname "$0")/.."
ROOT=$(pwd)
WORK=$(mktemp -d)
export WINEDEBUG=-all
if [ -z "$WINEPREFIX" ]; then
    export WINEPREFIX="$WORK/wineprefix"
    echo "creating Wine prefix (takes a minute)..."
    wineboot -i >/dev/null 2>&1
fi
i686-w64-mingw32-gcc -O2 -o "$WORK/box_write_test.exe" test/box_write_test.c -lsetupapi
i686-w64-mingw32-gcc -O2 -o "$WORK/fault_test.exe" test/fault_test.c -lsetupapi
cp dist/msimg32.dll dist/mbecal.exe "$WORK/"
printf '[slcan]\r\nPort=COM9\r\nLog=1\r\nAllowWrite=1\r\nForceCommit=0\r\n' > "$WORK/VogasCANable.ini"
EMU_PID=
start_emu() {   # $1 = optional .ecc to seed the calibration with
    [ -n "$EMU_PID" ] && kill "$EMU_PID" 2>/dev/null || true
    EMU_CAL="$1" EMU_CTRL="$WORK/emu_ctrl" python3 test/mbe_ecu_emulator.py > "$WORK/emu.out" 2> "$WORK/emu.err" &
    EMU_PID=$!
    sleep 1
    ln -sf "$(head -1 "$WORK/emu.out")" "$WINEPREFIX/dosdevices/com9"
}
trap '[ -n "$EMU_PID" ] && kill "$EMU_PID" 2>/dev/null; rm -rf "$WORK"' EXIT
fail=0
WDIR=$(winepath -w "$WORK")

echo "== box_write_test"
start_emu ""
wine "$WORK/box_write_test.exe" "$WDIR" 2>&1 | tr -d '\r' > "$WORK/t1.txt" || true
grep -c "  ok " "$WORK/t1.txt" | sed 's/$/ checks ok/'; grep "FAIL" "$WORK/t1.txt" || true
grep -q "ALL PASSED" "$WORK/t1.txt" || fail=1

echo "== fault_test"
start_emu ""
wine "$WORK/fault_test.exe" "$WDIR" "$WDIR\\emu_ctrl" 2>&1 | tr -d '\r' > "$WORK/t2.txt" || true
grep -c "  ok " "$WORK/t2.txt" | sed 's/$/ checks ok/'; grep "FAIL" "$WORK/t2.txt" || true
grep -q "ALL PASSED" "$WORK/t2.txt" || fail=1

echo "== mbecal write / read-back (master only, the emulator has one ECU)"
python3 - "$WORK/a.ecc" "$WORK/b.ecc" <<'EOF'
import sys
a = bytearray((i * 7 + 3) & 0xFF for i in range(0xFFFE))
b = bytearray(a); b[0x2160:0x2180] = bytes(range(32)); b[0x0606:0x0806] = b"\x34\x1f" * 256
open(sys.argv[1], "wb").write(a); open(sys.argv[2], "wb").write(b)
EOF
start_emu "$WORK/a.ecc"
( cd "$WORK" && wine mbecal.exe write b.ecc --master-only --yes ) | tr -d '\r' | sed 's/.*\r//' | grep -E "areas|matches|NOT|refus|Nothing" || fail=1
( cd "$WORK" && wine mbecal.exe read back.ecc ) >/dev/null 2>&1
python3 -c "import sys;a=open(sys.argv[1],'rb').read();b=open(sys.argv[2],'rb').read();d=sum(a[i]!=b[i] for i in range(0xF000));print('read-back differences below F000:',d);sys.exit(d!=0)" "$WORK/b.ecc" "$WORK/back.ecc" || fail=1

[ $fail = 0 ] && echo "ALL TESTS PASSED" || { echo "SOME TESTS FAILED"; exit 1; }
