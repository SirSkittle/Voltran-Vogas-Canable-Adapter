/* fault_test.exe - fault-injection tests for msimg32.dll (963 emulation) against
 * test/mbe_ecu_emulator.py started with EMU_CTRL=<file>. Run under Wine:
 *   wine fault_test.exe <dir containing msimg32.dll> <EMU_CTRL file as a Windows path>
 *
 * A calibration write is one pass of three buffered downloads (2160 x32,
 * 3000 x100, 3800 x200) followed by the commit 02 03, like Vogas does it.
 * After every scenario the active calibration must be either completely the
 * old data or completely the new data, never a mix.
 */
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <string.h>

static HANDLE hIn, hOut;
static int fails;
static const char *ctrl;

#define CHECK(c, ...) do { if (c) printf("  ok   " __VA_ARGS__); else { printf("  FAIL " __VA_ARGS__); fails++; } printf("\n"); } while (0)

static const WORD RA[3] = {0x2160, 0x3000, 0x3800}, RL[3] = {32, 100, 200};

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

static void fault(const char *cmd)
{
    char tmp[MAX_PATH];
    FILE *f;
    int i;
    snprintf(tmp, sizeof(tmp), "%s.tmp", ctrl);
    f = fopen(tmp, "w");
    if (!f) { printf("cannot write %s\n", tmp); exit(2); }
    fputs(cmd, f); fputs("\n", f); fclose(f);
    MoveFileExA(tmp, ctrl, MOVEFILE_REPLACE_EXISTING);   /* atomic: the emulator never sees a half-written file */
    for (i = 0; i < 100 && GetFileAttributesA(ctrl) != INVALID_FILE_ATTRIBUTES; i++) Sleep(20);
    if (i == 100) { printf("emulator did not pick up '%s'\n", cmd); fails++; }
}

static char inipath[MAX_PATH];

static void set_force(int on)
{
    FILE *f = fopen(inipath, "w");
    fprintf(f, "[slcan]\nPort=COM9\nLog=1\nAllowWrite=1\nForceCommit=%d\n", on);
    fclose(f);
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

static int unlock(void)
{
    BYTE ul[7] = {4, 0, 0x1E, 1, 'A', 'T', 'A'}, r[16];
    return sf(ul, 7, r) == 1 && r[0] == 0x84;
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

static BYTE gen_byte(int g, int region, int i) { return (BYTE)(g * 37 + region * 11 + i * 3 + 1); }

/* one write pass; returns a bitmask of the downloads that succeeded */
static int write_pass(int g)
{
    int k, i, ok = 0;
    for (k = 0; k < 3; k++) {
        BYTE p[2] = {0, 0}, w[62], r[16];
        int off = 0;
        tx(3, 1, p, 2, r, sizeof(r));
        while (off < RL[k]) {
            int n = RL[k] - off > 61 ? 61 : RL[k] - off;
            w[0] = (BYTE)n;
            for (i = 0; i < n; i++) w[1 + i] = gen_byte(g, k, off + i);
            tx(3, 4, w, n + 1, r, sizeof(r));
            off += n;
        }
        if (buffered(1, RA[k], RL[k])) ok |= 1 << k;
    }
    return ok;
}

/* -1 = commit refused / no answer, 0 = C2 but no completion, 1 = completed */
static int commit(DWORD waitms)
{
    BYTE c[2] = {2, 3}, r[300], q[2] = {0, 2};
    DWORD t0;
    int n = sf(c, 2, r);
    if (n != 3 || r[0] != 0xC2) return -1;
    t0 = GetTickCount();
    while (GetTickCount() - t0 < waitms) {
        n = tx(2, 9, q, 2, r, sizeof(r));
        if (n >= 10 && r[0] == 0 && r[2] == 1 && r[3] == 0xE2) return 1;
        Sleep(30);
    }
    return 0;
}

/* which generation the active calibration holds: g if all regions match g, -2 if mixed, -1 if unreadable */
static int active_gen(int ga, int gb)
{
    BYTE buf[200];
    int k, i, match[2] = {1, 1}, g[2] = {ga, gb};
    for (k = 0; k < 3; k++) {
        if (!read_cal(RA[k], RL[k], buf)) return -1;
        for (i = 0; i < RL[k]; i++) {
            if (buf[i] != gen_byte(g[0], k, i)) match[0] = 0;
            if (buf[i] != gen_byte(g[1], k, i)) match[1] = 0;
        }
    }
    return match[0] ? ga : match[1] ? gb : -2;
}

static void drain_async(void)
{
    BYTE q[2] = {0, 2}, r[32];
    while (tx(2, 9, q, 2, r, sizeof(r)) >= 10 && r[0] == 0) ;
}

int main(int argc, char **argv)
{
    char dll[MAX_PATH], path[300];
    SP_DEVICE_INTERFACE_DATA did;
    BYTE detail[600], r[300];
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W dd = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)detail;
    HDEVINFO di;
    DWORD need, t0;
    int ok, c, g, i;

    if (argc < 3) { printf("usage: fault_test <dll dir> <ctrl file>\n"); return 2; }
    ctrl = argv[2];
    snprintf(dll, sizeof(dll), "%s\\msimg32.dll", argv[1]);
    snprintf(inipath, sizeof(inipath), "%s\\VogasCANable.ini", argv[1]);
    if (!LoadLibraryA(dll)) { printf("cannot load %s\n", dll); return 2; }
    di = SetupDiGetClassDevsW(NULL, NULL, NULL, 0x12);
    did.cbSize = sizeof(did);
    if (!SetupDiEnumDeviceInterfaces(di, NULL, NULL, 0, &did)) { printf("no interface (CANable/emulator missing)\n"); return 2; }
    dd->cbSize = 6;
    SetupDiGetDeviceInterfaceDetailW(di, &did, dd, sizeof(detail), &need, NULL);
    WideCharToMultiByte(CP_ACP, 0, dd->DevicePath, -1, path, sizeof(path), NULL, NULL);
    CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    strcat(path, "\\PIPE00"); hIn = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    path[strlen(path) - 1] = '1'; hOut = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    {
        BYTE o1[9] = {0, 1, 0x0C, 0xBE, 0x11, 0x01, 0, 0, 0}, o2[9] = {0, 2, 0x0C, 0xBE, 0x01, 0x11, 4, 0, 0};
        tx(2, 5, o1, 9, r, sizeof(r)); tx(2, 5, o2, 9, r, sizeof(r));
    }
    fault("reset");
    CHECK(unlock(), "unlock");

    printf("0) ECU answers its first request with FF FF FF FF FF FF\n");
    fault("ffreply");
    {   BYTE q[3] = {4, 0, 0x0D};
        int n = sf(q, 3, r);
        CHECK(n > 3 && r[0] == 0xE4, "info request retried and answered correctly (first byte %02X)", n > 0 ? r[0] : 0); }

    printf("1) clean write\n");
    CHECK(write_pass(1) == 7, "all three downloads ok");
    CHECK(commit(8000) == 1, "commit completes (E2)");
    CHECK(active_gen(1, 1) == 1, "active calibration = new data");

    printf("2) ECU stops answering in the middle of a write (half a chunk programmed)\n");
    fault("silent_after 1");
    ok = write_pass(2);
    CHECK(ok == 1, "first download ok, the rest failed (mask %d)", ok);
    fault("reset");
    CHECK(commit(3000) == -1, "commit refused by the driver");
    CHECK(active_gen(1, 2) == 1, "active calibration still completely old");

    printf("3) the same write again, cleanly\n");
    CHECK(write_pass(2) == 7, "rewriting the same data succeeds over the partly programmed bank");
    CHECK(commit(8000) == 1, "commit completes");
    CHECK(active_gen(1, 2) == 2, "active calibration completely new");

    printf("4) ECU answers A5 (flash verify failed) on the second download\n");
    fault("a5_after 1");
    ok = write_pass(3);
    CHECK(!(ok & 2), "second download failed (mask %d)", ok);
    CHECK(commit(3000) == -1, "commit refused");
    CHECK(active_gen(2, 3) == 2, "active calibration completely old");
    CHECK(write_pass(3) == 7 && commit(8000) == 1, "clean retry writes and commits");
    CHECK(active_gen(2, 3) == 3, "active calibration completely new");

    printf("5) ECU resets (locks again) in the middle of a write\n");
    fault("relock_after 1");
    ok = write_pass(4);
    CHECK(ok == 1, "downloads after the reset refused (mask %d)", ok);
    CHECK(commit(3000) == -1, "commit refused");
    CHECK(unlock(), "unlock again");
    CHECK(active_gen(3, 4) == 3, "active calibration completely old");
    CHECK(write_pass(4) == 7 && commit(8000) == 1, "clean retry writes and commits");
    CHECK(active_gen(3, 4) == 4, "active calibration completely new");

    printf("6) after a failed write, a write with DIFFERENT data\n");
    fault("silent_after 1");
    write_pass(5);
    fault("reset");
    commit(2000);
    ok = write_pass(6);
    CHECK(ok != 7, "different data over the partly programmed bank fails verify (mask %d)", ok);
    CHECK(commit(3000) == -1, "commit refused");
    CHECK(active_gen(4, 6) == 4, "active calibration completely old");
    CHECK(write_pass(6) != 7 && commit(2000) == -1, "still stuck: the spare bank now holds parts of both writes");
    set_force(1);
    write_pass(6);
    CHECK(commit(8000) == 1, "ForceCommit=1: commit goes through and clears the spare bank");
    set_force(0);
    CHECK(write_pass(6) == 7 && commit(8000) == 1, "ForceCommit=0, complete write again: clean write and commit");
    CHECK(active_gen(4, 6) == 6, "active calibration completely new");

    printf("7) random loss of 5%% of the ECU's reply frames during reads\n");
    fault("drop 0.05");
    {
        int good = 0, failed = 0, wrong = 0;
        for (i = 0; i < 25; i++) {
            int a = active_gen(6, 6);
            if (a == 6) good++; else if (a == -1) failed++; else wrong++;
        }
        CHECK(wrong == 0, "no read ever returned wrong data (%d good, %d failed cleanly, %d wrong)", good, failed, wrong);
    }
    fault("reset");
    fault("dropcf");
    CHECK(active_gen(6, 6) == 6, "read with one lost frame is retried and correct");
    fault("reset");

    printf("8) random loss of 5%% of the ECU's reply frames during writes\n");
    fault("drop 0.05");
    for (g = 0, c = 0; g < 6; g++) {
        ok = write_pass(7);
        if (ok == 7) { c = commit(8000); break; }
        CHECK(commit(2000) == -1, "pass with a failed download (mask %d): commit refused", ok);
    }
    fault("reset");
    drain_async();
    if (c != 1) { ok = write_pass(7); c = ok == 7 ? commit(8000) : -1; }
    CHECK(c == 1, "a complete pass was committed");
    CHECK(active_gen(6, 7) == 7, "active calibration completely new");

    printf("9) commit acknowledged but never finishes\n");
    CHECK(write_pass(8) == 7, "downloads ok");
    fault("no_e2");
    t0 = GetTickCount();
    c = commit(4000);
    CHECK(c == 0, "no completion seen, driver kept answering (%lu ms)", GetTickCount() - t0);
    CHECK(active_gen(7, 8) == 7, "active calibration completely old");
    CHECK(write_pass(8) == 7 && commit(8000) == 1, "writing again and committing works");
    CHECK(active_gen(7, 8) == 8, "active calibration completely new");

    printf("10) the adapter disappears in the middle of a write\n");
    fault("die_after 1");
    t0 = GetTickCount();
    ok = write_pass(9);
    CHECK(ok == 1, "downloads after the loss failed (mask %d)", ok);
    CHECK(commit(2000) == -1, "commit refused");
    CHECK(GetTickCount() - t0 < 30000, "no hang (%lu ms)", GetTickCount() - t0);

    printf(fails ? "FAILED (%d)\n" : "ALL PASSED\n", fails);
    return fails != 0;
}
