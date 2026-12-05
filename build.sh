#!/bin/sh
# Builds the Vogas CANable proxy (msimg32.dll, 32-bit: Vogas.exe is a 32-bit program)
# and the mbeprobe test tool (32- and 64-bit). Needs llvm-mingw or mingw-w64.
set -e
cd "$(dirname "$0")"
mkdir -p dist
CFLAGS="-O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -nostdlib -ffreestanding -fno-stack-protector -mno-stack-arg-probe -fno-builtin -D_WIN32_WINNT=0x0501"
LIBS="-lkernel32 -luser32 -ladvapi32 -lsetupapi"
i686-w64-mingw32-gcc $CFLAGS -shared -Wl,--entry=_DllMain@12 -Wl,--enable-stdcall-fixup \
    -o dist/msimg32.dll src/vogas_canable.c src/msimg32.def $LIBS -lgdi32
i686-w64-mingw32-gcc $CFLAGS -mconsole -Wl,--entry=_mainCRTStartup -o dist/mbeprobe_i686.exe src/mbeprobe.c $LIBS
x86_64-w64-mingw32-gcc $CFLAGS -mconsole -Wl,--entry=mainCRTStartup -o dist/mbeprobe_x86_64.exe src/mbeprobe.c $LIBS
# mbecal: calibration backup/write tool (32-bit, loads msimg32.dll from its folder)
i686-w64-mingw32-gcc -O2 -Wall -Wextra -o dist/mbecal.exe src/mbecal.c -lsetupapi
printf "[slcan]\r\nPort=auto\r\nUsbId=\r\nBitrate=500\r\nLog=0\r\nLogMaxMB=20\r\nAllowWrite=1\r\nForceCommit=0\r\n" > dist/VogasCANable.ini
echo "built dist/msimg32.dll dist/mbecal.exe dist/mbeprobe_*.exe"
