/* box_write_test.exe - drives msimg32.dll (963 emulation) the way Vogas does for a
 * calibration write, against test/mbe_ecu_emulator.py. Run under Wine:
 *   wine box_write_test.exe <dir containing msimg32.dll>
 */
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>

static HANDLE hIn, hOut;
static int fails;

#define CHECK(c, ...) do { if (c) printf("  ok   " __VA_ARGS__); else { printf("  FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

static int tx(BYTE cls, BYTE fun, const BYTE *d, int n, BYTE *rep, int repmax)
{
    BYTE b[300];
    DWORD w, r = 0;
    b[0] = cls; b[1] = fun;
    if (n) memcpy(b + 2, d, n);
    WriteFile(hOut, b, n + 2, &w, NULL);
    ReadFile(hIn, rep, repmax, &r, NULL);
    return (int)r;
}

static int sf(const BYTE *payload, int n, BYTE *out)
{
    BYTE q[64], r[300];
    int k;
    q[0] = 0; q[1] = 1; q[2] = (BYTE)n; q[3] = 3; q[4] = 0; q[5] = 2; q[6] = 0; q[7] = 0; q[8] = 100;
    memcpy(q + 9, payload, n);
    tx(4, 0, q, 9 + n, r, sizeof(r));
    k = tx(4, 1, NULL, 0, r, sizeof(r));
    if (k < 3 || r[1] != 0) return -1;
    memcpy(out, r + 3, r[2]);
    return r[2];
}

static int buffered(BYTE fun, WORD addr, WORD len)
{
    BYTE q[14] = {0, 1, 0, 2, 0, 0, 100, (BYTE)(len >> 8), (BYTE)len, (BYTE)(addr >> 8), (BYTE)addr, 0, 1, 3}, r[16];
    tx(6, fun, q, 14, r, sizeof(r));
    tx(6, 2, NULL, 0, r, sizeof(r));
    return r[0] == 0 && r[1] == 0;
}

static int read_cal(WORD addr, WORD len, BYTE *out)
{
    BYTE r[80], p[2] = {0, 0};
    int got = 0;
    if (!buffered(0, addr, len)) return 0;
    tx(3, 1, p, 2, r, sizeof(r));
    while (got < len) {
        BYTE n = (BYTE)(len - got > 61 ? 61 : len - got);
        tx(3, 3, &n, 1, r, sizeof(r));
        if (r[1] != n) return 0;
        memcpy(out + got, r + 2, n);
        got += n;
    }
    return 1;
}

int main(int argc, char **argv)
{
    char dll[MAX_PATH], path[300];
    SP_DEVICE_INTERFACE_DATA did;
    BYTE detail[600], r[300], orig[32], neu[32], back[32], other0[18], other1[18];
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W dd = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)detail;
    HDEVINFO di;
    DWORD need;
    int i, n;

    snprintf(dll, sizeof(dll), "%s\\msimg32.dll", argc > 1 ? argv[1] : ".");
    if (!LoadLibraryA(dll)) { printf("cannot load %s\n", dll); return 2; }

    di = SetupDiGetClassDevsW(NULL, NULL, NULL, 0x12);
    did.cbSize = sizeof(did);
    SetupDiEnumDeviceInterfaces(di, NULL, NULL, 0, &did);
    dd->cbSize = 6;
    SetupDiGetDeviceInterfaceDetailW(di, &did, dd, sizeof(detail), &need, NULL);
    WideCharToMultiByte(CP_ACP, 0, dd->DevicePath, -1, path, sizeof(path), NULL, NULL);
    printf("device %s\n", path);
    CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    strcat(path, "\\PIPE00"); hIn = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    path[strlen(path) - 1] = '1'; hOut = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);

    {   /* objects 1/2 = master TX/RX */
        BYTE o1[9] = {0, 1, 0x0C, 0xBE, 0x11, 0x01, 0, 0, 0}, o2[9] = {0, 2, 0x0C, 0xBE, 0x01, 0x11, 4, 0, 0};
        tx(2, 5, o1, 9, r, sizeof(r)); tx(2, 5, o2, 9, r, sizeof(r));
    }
    {   BYTE ul[7] = {4, 0, 0x1E, 1, 'A', 'T', 'A'};
        n = sf(ul, 7, r); CHECK(n == 1 && r[0] == 0x84, "unlock -> 84"); }

    CHECK(read_cal(0x2160, 32, orig), "read 2160 x32 before write");
    CHECK(read_cal(0x2010, 18, other0), "read 2010 x18 (untouched area) before write");
    for (i = 0; i < 32; i++) neu[i] = (BYTE)(orig[i] ^ 0x5A);

    {   /* fill box buffer: 03/01 ptr 0, 03/04 [count, data] */
        BYTE p[2] = {0, 0}, w[33];
        tx(3, 1, p, 2, r, sizeof(r));
        w[0] = 32; memcpy(w + 1, neu, 32);
        n = tx(3, 4, w, 33, r, sizeof(r));
        CHECK(n == 2 && r[0] == 0 && r[1] == 32, "write 32 bytes to box buffer -> [00 20]");
    }
    CHECK(buffered(1, 0x2160, 32), "buffered download 2160 x32 (02 02 to inactive bank)");

    {   BYTE c[2] = {2, 3};
        n = sf(c, 2, r); CHECK(n == 3 && r[0] == 0xC2, "commit 02 03 -> C2 4E 20"); }
    {   /* Vogas polls 02/09 for the 01 E2 completion frame */
        DWORD t0 = GetTickCount();
        BYTE q[2] = {0, 2};
        int ok = 0;
        while (GetTickCount() - t0 < 20000) {
            n = tx(2, 9, q, 2, r, sizeof(r));
            if (n >= 10 && r[0] == 0) { ok = r[2] == 1 && r[3] == 0xE2; break; }
            Sleep(30);
        }
        CHECK(ok, "completion 01 E2 received via 02/09 after %lu ms", GetTickCount() - t0);
    }
    CHECK(read_cal(0x2160, 32, back) && memcmp(back, neu, 32) == 0, "read-back 2160 equals the written data");
    CHECK(read_cal(0x2010, 18, other1) && memcmp(other0, other1, 18) == 0, "untouched area 2010 kept (copied by ECU)");

    {   /* multi-chunk write: 200 bytes at 3800 via four 03/04 buffer writes, then commit */
        BYTE big[200], chk[200], p[2] = {0, 0}, w[62], c[2] = {2, 3}, q[2] = {0, 2};
        int off = 0, ok = 0;
        DWORD t0;
        for (i = 0; i < 200; i++) big[i] = (BYTE)(i * 3 + 1);
        tx(3, 1, p, 2, r, sizeof(r));
        while (off < 200) { int k = 200 - off > 61 ? 61 : 200 - off; w[0] = (BYTE)k; memcpy(w + 1, big + off, k); tx(3, 4, w, k + 1, r, sizeof(r)); off += k; }
        CHECK(buffered(1, 0x3800, 200), "buffered download 3800 x200 (4 chunks)");
        n = sf(c, 2, r); CHECK(n == 3 && r[0] == 0xC2, "second commit -> C2");
        t0 = GetTickCount();
        while (GetTickCount() - t0 < 20000) { n = tx(2, 9, q, 2, r, sizeof(r)); if (n >= 10 && r[0] == 0) { ok = r[3] == 0xE2; break; } Sleep(30); }
        CHECK(ok, "second completion E2");
        CHECK(read_cal(0x3800, 200, chk) && memcmp(chk, big, 200) == 0, "read-back 3800 x200 equals written data");
        CHECK(read_cal(0x2160, 32, back) && memcmp(back, neu, 32) == 0, "first write still present after second commit");
    }
    {   BYTE er[7] = {3, 1, 0, 'E', 'r', 'a', 0};
        n = sf(er, 6, r); CHECK(n < 0, "erase command 03 01 'Era' refused by the driver"); }
    {   BYTE big[7] = {1, 0, 0x80, 1, 0, 0x38, 0};
        n = sf(big, 7, r); CHECK(n < 0, "oversized 128-byte read refused by the driver"); }

    printf(fails ? "FAILED (%d)\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
