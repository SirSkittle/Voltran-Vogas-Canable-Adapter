/* mbecal.exe - calibration backup/write tool for the Vogas MBE 980 ECUs through
 * the CANable, using msimg32.dll (the 963 interface emulation) from its own
 * folder. Vogas must be closed (it holds the COM port).
 *
 *   mbecal status                            key settings of both ECUs + a live snapshot
 *   mbecal read <out.ecc> [--slave]          read the complete calibration (0000-FFFD) into a file
 *   mbecal write <in.ecc> [--master-only] [--yes]
 *                                            write the differences to both ECUs, including
 *                                            the change-over limits stored in the file
 *                                            (a saved .ecc holds whatever the ECU had when
 *                                            it was saved; Vogas writes never touch them)
 *   mbecal switchover <rpm> <maxMAP_kPa> [--master-only] [--yes]
 *                                            change the hidden petrol->LPG change-over
 *                                            limits (firmware 0793: rpm >= cal[0ECA],
 *                                            MAP <= cal[0F80]); Vogas cannot write these
 *   mbecal opentime <ms> [--no-refit] [--master-only] [--yes]
 *                                            set the LPG injector opening time map 0606 flat
 *                                            to <ms>; by default the base translation map
 *                                            2160 is re-fitted so that every gas pulse stays
 *                                            the same (see the README)
 *
 * Only these calibration areas are ever written: the areas Vogas itself writes
 * (taken from a real Vogas write) plus the two change-over words and the LPG
 * injector opening time map 0606 (16x16 cells, 13.13/65536 ms; Vogas cannot
 * write it, so a file that changes it must be written with mbecal). A file that
 * differs anywhere else is refused. Each write is: unlock, read the ECU's current
 * calibration, write every changed area into the spare bank, commit (the driver
 * refuses the commit if any part failed), wait for the ECU's "done", read back
 * and compare.
 */
#include <windows.h>
#include <setupapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAL_LEN 0xFFFE
static HANDLE hIn, hOut;

typedef struct { WORD a, n; } area_t;
static const area_t AREAS[] = {   /* ascending: Vogas writes in this order */
    {0x0606, 512},                /* LPG injector opening time map (3D, 16x16; not written by Vogas) */
    {0x0ECA, 2}, {0x0F80, 2},     /* change-over: min rpm, max MAP (not written by Vogas) */
    {0x2010, 18}, {0x2050, 16}, {0x2070, 2}, {0x2084, 6}, {0x208C, 2}, {0x208E, 4}, {0x2092, 2},
    {0x2159, 1}, {0x215C, 2}, {0x2160, 32}, {0x218A, 2}, {0x218E, 2}, {0x2192, 24}, {0x21AC, 2},
    {0x21B4, 2}, {0x2222, 4}, {0x2226, 4}, {0x223C, 6}, {0x2262, 32}, {0x22A8, 2}, {0x22F6, 4},
    {0x233E, 2}, {0x234C, 6}, {0x2352, 2}, {0x3800, 2176}, {0x4100, 64}, {0x41C0, 32}, {0x4220, 64},
    {0x42F0, 32}, {0x4800, 512}, {0x7060, 2}, {0x7108, 2}, {0x71A0, 4}, {0x71CA, 2}, {0x7208, 2},
    {0x7308, 2}, {0x7A00, 1024}, {0xCC00, 512},
};
#define NAREAS (sizeof(AREAS) / sizeof(AREAS[0]))

typedef struct { BYTE txo, rxo; DWORD tx, rx; const char *name; } ecu_t;
static ecu_t ECUS[2] = {{1, 2, 0x0CBE1101, 0x0CBE0111, "master"}, {3, 4, 0x0CBE1201, 0x0CBE0112, "slave"}};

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

static int sf(const ecu_t *e, const BYTE *payload, int n, BYTE *out)
{
    BYTE q[64], r[300];
    int k;
    q[0] = 0; q[1] = e->txo; q[2] = (BYTE)n; q[3] = 3; q[4] = 0; q[5] = e->rxo; q[6] = 0; q[7] = 0; q[8] = 100;
    memcpy(q + 9, payload, n);
    tx(4, 0, q, 9 + n, r, sizeof(r));
    k = tx(4, 1, NULL, 0, r, sizeof(r));
    if (k < 3 || r[1] != 0) return -1;
    memcpy(out, r + 3, r[2]);
    return r[2];
}

static int buffered(const ecu_t *e, BYTE fun, WORD addr, WORD len)
{
    BYTE q[14] = {0, e->txo, 0, e->rxo, 0, 0, 100, (BYTE)(len >> 8), (BYTE)len, (BYTE)(addr >> 8), (BYTE)addr, 0, 1, 3}, r[16];
    tx(6, fun, q, 14, r, sizeof(r));
    tx(6, 2, NULL, 0, r, sizeof(r));
    return r[0] == 0 && r[1] == 0;
}

static int read_cal(const ecu_t *e, WORD addr, WORD len, BYTE *out)
{
    BYTE r[80], p[2] = {0, 0};
    int got = 0;
    if (!buffered(e, 0, addr, len)) return 0;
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

static int write_area(const ecu_t *e, WORD addr, WORD len, const BYTE *data)
{
    BYTE p[2] = {0, 0}, w[62], r[16];
    int off = 0;
    tx(3, 1, p, 2, r, sizeof(r));
    while (off < len) {
        int n = len - off > 61 ? 61 : len - off;
        w[0] = (BYTE)n;
        memcpy(w + 1, data + off, n);
        tx(3, 4, w, n + 1, r, sizeof(r));
        off += n;
    }
    return buffered(e, 1, addr, len);
}

/* one progress line, rewritten in place: percent, bytes, speed, elapsed, time left */
static void progress(const char *what, const char *name, DWORD done, DWORD total, DWORD t0)
{
    DWORD ms = GetTickCount() - t0, left = 0;
    double bps = ms ? done * 1000.0 / ms : 0;
    if (bps > 0) left = (DWORD)((total - done) / bps);
    printf("\r  %s %s: %3lu%%  %5.1f/%.1f KB  %5.2f KB/s  %lu:%02lu elapsed, ~%lu:%02lu left   ", what, name,
           total ? done * 100 / total : 100, done / 1024.0, total / 1024.0, bps / 1024, ms / 60000, ms / 1000 % 60, left / 60, left % 60);
    fflush(stdout);
}

static int read_full(const ecu_t *e, BYTE *img)
{
    DWORD a, t0 = GetTickCount();
    progress("reading", e->name, 0, CAL_LEN, t0);
    for (a = 0; a < CAL_LEN; a += 0x200) {
        WORD n = (WORD)(CAL_LEN - a < 0x200 ? CAL_LEN - a : 0x200);
        if (!read_cal(e, (WORD)a, n, img + a)) { printf("\n  read failed at %04lX\n", a); return 0; }
        progress("reading", e->name, a + n, CAL_LEN, t0);
    }
    printf("\n");
    return 1;
}

static int unlock(const ecu_t *e)
{
    BYTE ul[7] = {4, 0, 0x1E, 1, 'A', 'T', 'A'}, r[16];
    return sf(e, ul, 7, r) == 1 && r[0] == 0x84;
}

static int commit(const ecu_t *e)
{
    BYTE c[2] = {2, 3}, r[300], q[2] = {0, e->rxo};
    DWORD t0;
    int n;
    while (tx(2, 9, q, 2, r, sizeof(r)) >= 10 && r[0] == 0) ;   /* drop old notices */
    n = sf(e, c, 2, r);
    if (n != 3 || r[0] != 0xC2) { printf("  commit refused or not answered (see VogasCANable.log)\n"); return 0; }
    t0 = GetTickCount();
    while (GetTickCount() - t0 < 30000) {
        n = tx(2, 9, q, 2, r, sizeof(r));
        if (n >= 10 && r[0] == 0 && r[2] == 1 && r[3] == 0xE2) {
            printf("\r  ECU finished the bank switch after %.1f s                                   \n", (GetTickCount() - t0) / 1000.0);
            return 1;
        }
        printf("\r  commit sent, waiting for the ECU to switch banks: %lu s (up to 30)", (GetTickCount() - t0) / 1000);
        fflush(stdout);
        Sleep(50);
    }
    printf("\n  no 'done' message from the ECU within 30 s\n");
    return 0;
}

static int open_box(void)
{
    char dll[MAX_PATH], path[300];
    SP_DEVICE_INTERFACE_DATA did;
    BYTE detail[600], r[32];
    PSP_DEVICE_INTERFACE_DETAIL_DATA_W dd = (PSP_DEVICE_INTERFACE_DETAIL_DATA_W)detail;
    HDEVINFO di;
    DWORD need, i, n = GetModuleFileNameA(NULL, dll, MAX_PATH - 16);
    for (i = n; i > 0 && dll[i - 1] != '\\' && dll[i - 1] != '/'; i--) {}
    strcpy(dll + i, "msimg32.dll");
    if (!LoadLibraryA(dll)) { printf("cannot load %s (put mbecal.exe next to msimg32.dll)\n", dll); return 0; }
    di = SetupDiGetClassDevsW(NULL, NULL, NULL, 0x12);
    did.cbSize = sizeof(did);
    if (!SetupDiEnumDeviceInterfaces(di, NULL, NULL, 0, &did)) { printf("CANable not found (is Vogas still running?)\n"); return 0; }
    dd->cbSize = 6;
    SetupDiGetDeviceInterfaceDetailW(di, &did, dd, sizeof(detail), &need, NULL);
    WideCharToMultiByte(CP_ACP, 0, dd->DevicePath, -1, path, sizeof(path), NULL, NULL);
    CreateFileA(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    strcat(path, "\\PIPE00"); hIn = CreateFileA(path, GENERIC_READ, 0, NULL, OPEN_EXISTING, 0, NULL);
    path[strlen(path) - 1] = '1'; hOut = CreateFileA(path, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, 0, NULL);
    for (i = 0; i < 2; i++) {
        BYTE o1[9] = {0, ECUS[i].txo, (BYTE)(ECUS[i].tx >> 24), (BYTE)(ECUS[i].tx >> 16), (BYTE)(ECUS[i].tx >> 8), (BYTE)ECUS[i].tx, 0, 0, 0};
        BYTE o2[9] = {0, ECUS[i].rxo, (BYTE)(ECUS[i].rx >> 24), (BYTE)(ECUS[i].rx >> 16), (BYTE)(ECUS[i].rx >> 8), (BYTE)ECUS[i].rx, 4, 0, 0};
        tx(2, 5, o1, 9, r, sizeof(r)); tx(2, 5, o2, 9, r, sizeof(r));
    }
    return 1;
}

static int area_of(DWORD a)
{
    int k;
    for (k = 0; k < (int)NAREAS; k++) if (a >= AREAS[k].a && a < (DWORD)AREAS[k].a + AREAS[k].n) return k;
    return -1;
}

static BYTE cur[2][0x10000], want[0x10000], back[0x10000];

/* LPG injector opening time map 0606: 256 cells, raw * 13.13 / 65536 ms */
static void ot_range(const BYTE *img, double *lo, double *hi)
{
    int k;
    *lo = 1e9; *hi = -1;
    for (k = 0; k < 256; k++) {
        double v = (img[0x0606 + 2 * k] | img[0x0607 + 2 * k] << 8) * 13.13 / 65536;
        if (v < *lo) *lo = v;
        if (v > *hi) *hi = v;
    }
}

static void ot_text(const BYTE *img, char *buf, size_t n)
{
    double lo, hi;
    ot_range(img, &lo, &hi);
    if (hi - lo < 0.005) snprintf(buf, n, "%.2f ms", lo);
    else snprintf(buf, n, "%.2f-%.2f ms", lo, hi);
}

/* The area list (and the hidden change-over words) were taken from firmware
 * #980A793. Other firmware versions may keep different data at those addresses. */
#define SUPPORTED_FW "#980A793"
static int firmware_ok(const ecu_t *e)
{
    BYTE q[7] = {1, 0, 8, 0, 0, 0xC0, 0x00}, r[32];
    char id[9] = "";
    if (sf(e, q, 7, r) == 9 && r[0] == 0x81) { memcpy(id, r + 1, 8); id[8] = 0; }
    if (!strcmp(id, SUPPORTED_FW)) return 1;
    printf("%s ECU runs firmware \"%s\"; mbecal only knows the calibration layout of %s. Nothing written.\n",
           e->name, id[0] ? id : "?", SUPPORTED_FW);
    return 0;
}

/* write `want` to the given ECUs; only areas in AREAS, only areas that differ */
static int do_write(int necu, int yes)
{
    int i, k, changed[2][NAREAS], nch = 0, outside = 0, ownarea = 0;
    DWORD a;
    for (i = 0; i < necu; i++) {
        if (!unlock(&ECUS[i])) { printf("%s ECU does not answer / unlock failed: nothing written\n", ECUS[i].name); return 1; }
        if (!firmware_ok(&ECUS[i])) return 1;
        if (!read_full(&ECUS[i], cur[i])) return 1;
    }
    memset(changed, 0, sizeof(changed));
    for (i = 0; i < necu; i++)
        for (a = 0; a < CAL_LEN; a++) {
            if (cur[i][a] == want[a]) continue;
            k = area_of(a);
            if (k < 0) {
                if (a >= 0xF000) { if (i == 0) ownarea++; }   /* the ECU's own counters/log: always differ */
                else if (i == 0 && outside++ < 8) printf("  differs outside the writable areas at %04lX (%02X -> %02X)\n", a, cur[i][a], want[a]);
            }
            else if (!changed[i][k]) { changed[i][k] = 1; nch++; }
        }
    if (outside) printf("  %d bytes differ outside the areas Vogas writes; they are left as they are\n", outside);
    (void)ownarea;   /* F000-FFFD is the ECU's own working data (counters, log); never written */
    for (i = 0; i < necu; i++)
        printf("%s change-over: now >= %u rpm, MAP <= %.1f kPa  ->  after write >= %u rpm, MAP <= %.1f kPa\n", ECUS[i].name,
               cur[i][0x0ECA] | cur[i][0x0ECB] << 8, 5.5 + (cur[i][0x0F80] | cur[i][0x0F81] << 8) * 511.1 / 65536,
               want[0x0ECA] | want[0x0ECB] << 8, 5.5 + (want[0x0F80] | want[0x0F81] << 8) * 511.1 / 65536);
    for (i = 0; i < necu; i++) {
        char t0[32], t1[32];
        ot_text(cur[i], t0, sizeof(t0)); ot_text(want, t1, sizeof(t1));
        printf("%s LPG injector opening time: now %s  ->  after write %s\n", ECUS[i].name, t0, t1);
    }
    if (!nch) { printf("nothing to write: the ECU calibration already matches\n"); return 0; }
    for (i = 0; i < necu; i++) {
        printf("%s ECU, areas to write:", ECUS[i].name);
        for (k = 0; k < (int)NAREAS; k++) if (changed[i][k]) printf(" %04X+%u", AREAS[k].a, AREAS[k].n);
        printf("\n");
    }
    if (!yes) {
        char ans[16] = "";
        printf("Engine off, ignition on, battery charger connected? Type YES to write: ");
        fflush(stdout);
        if (!fgets(ans, sizeof(ans), stdin) || _strnicmp(ans, "YES", 3)) { printf("cancelled, nothing written\n"); return 1; }
    }
    for (i = 0; i < necu; i++) {
        const ecu_t *e = &ECUS[i];
        int ok = 1;
        printf("%s:\n", e->name);
        int any = 0;
        for (k = 0; k < (int)NAREAS; k++) any |= changed[i][k];
        if (!any) { printf("  already up to date\n"); continue; }
        {   /* areas in ascending order, split into pieces of at most 256 bytes for progress */
            DWORD total = 0, done = 0, t0 = GetTickCount();
            for (k = 0; k < (int)NAREAS; k++) if (changed[i][k]) total += AREAS[k].n;
            progress("writing", e->name, 0, total, t0);
            for (k = 0; k < (int)NAREAS && ok; k++) {
                WORD off;
                if (!changed[i][k]) continue;
                for (off = 0; off < AREAS[k].n && ok; off += 256) {
                    WORD n = (WORD)(AREAS[k].n - off < 256 ? AREAS[k].n - off : 256);
                    if (!write_area(e, (WORD)(AREAS[k].a + off), n, want + AREAS[k].a + off)) {
                        printf("\n  writing %04X+%u FAILED: the ECU keeps its old calibration. Run the same command again.\n",
                               AREAS[k].a + off, n);
                        ok = 0;
                    }
                    done += n;
                    progress("writing", e->name, done, total, t0);
                }
            }
            if (ok) printf("\n");
        }
        if (!ok || !commit(e)) return 1;
        printf("  verifying...\n");
        for (k = 0; k < (int)NAREAS; k++)
            if (changed[i][k]) {
                if (!read_cal(e, AREAS[k].a, AREAS[k].n, back + AREAS[k].a) ||
                    memcmp(back + AREAS[k].a, want + AREAS[k].a, AREAS[k].n)) {
                    printf("  read-back of %04X+%u does NOT match\n", AREAS[k].a, AREAS[k].n);
                    return 1;
                }
            }
        printf("  read-back matches\n");
    }
    printf("done. Switch the ignition off and on before starting the engine.\n");
    return 0;
}

static WORD w16(const BYTE *b) { return (WORD)(b[0] | b[1] << 8); }
static double t_temp(WORD r) { return -30 + r * 160.0 / 65536; }
static double t_map(WORD r) { return 5.5 + r * 511.1 / 65536; }

static const char *mode_text(WORD m)
{
    switch (m) {
    case 0xFFFF: return "LPG";
    case 0xFFFE: return "Changing to LPG";
    case 0x0000: return "Gasoline";
    case 0x8001: return "No LPG: engine speed low";
    case 0x8002: return "No LPG: coolant temp low";
    case 0x8003: return "No LPG start: coolant temp high";
    case 0x800A: return "No LPG: was a cold gasoline start";
    case 0x800B: return "No split fuel: low gasoline";
    case 0x7F04: return "No LPG: LPG pressure low";
    case 0x7F05: return "No LPG: open loop lean detected";
    case 0x7F06: return "No LPG: bank to bank pressure difference";
    case 0x7F07: return "No LPG: CAN failure";
    case 0x7FFF: return "No LPG: had low gas pressure";
    case 0x8107: return "No LPG: water temp sensor fault";
    case 0x8108: return "No LPG: MAP sensor fault";
    case 0x8109: return "No LPG: rail pressure sensor fault";
    default: return "other";
    }
}

/* scattered RAM read (class 0): one byte from page:lo for each lo */
static int ram(const ecu_t *e, BYTE page, const BYTE *lo, int n, BYTE *out)
{
    BYTE q[32], r[64];
    int k;
    q[0] = 1; q[1] = 0; q[2] = 0; q[3] = 0; q[4] = 0; q[5] = page;
    memcpy(q + 6, lo, n);
    k = sf(e, q, 6 + n, r);
    if (k != n + 1 || r[0] != 0x81) return 0;
    memcpy(out, r + 1, n);
    return 1;
}

static int status(void)
{
    static const struct { WORD a; WORD n; } CAL[] = {
        {0x0606, 512}, {0x0ECA, 2}, {0x0F80, 2}, {0x2002, 2}, {0x2070, 2}, {0x2084, 2}, {0x218A, 2}, {0x2086, 2},
        {0x2092, 2}, {0x7108, 2}, {0x7208, 2}, {0x2159, 1}, {0x2160, 32}};
    static BYTE c[2][0x10000];
    BYTE id[2][9], live[2][24];
    int ok[2] = {0, 0}, lv[2] = {0, 0}, i, k;
    memset(c, 0, sizeof(c)); memset(id, 0, sizeof(id));
    for (i = 0; i < 2; i++) {
        const ecu_t *e = &ECUS[i];
        BYTE q[7] = {1, 0, 8, 0, 0, 0xC0, 0x00}, r[32];
        if (!unlock(e)) continue;
        ok[i] = 1;
        if (sf(e, q, 7, r) == 9 && r[0] == 0x81) memcpy(id[i], r + 1, 8);
        for (k = 0; k < (int)(sizeof(CAL) / sizeof(CAL[0])); k++)
            if (!read_cal(e, CAL[k].a, CAL[k].n, c[i] + CAL[k].a)) ok[i] = 2;
        {
            static const BYTE f7[] = {0x5C, 0x5D, 0x7C, 0x7D}, f8[] = {0x44, 0x45, 0x9C, 0x9D, 0xE2, 0xE3, 0x6A, 0x6B, 0x24, 0x25},
                              fc[] = {0xAC, 0xAD}, f6[] = {0x5A, 0x5B}, fa[] = {0x32, 0x33};
            BYTE *L = live[i];
            lv[i] = ram(e, 0xF7, f7, 4, L) && ram(e, 0xF8, f8, 10, L + 4) && ram(e, 0xFC, fc, 2, L + 14) &&
                    ram(e, 0xF6, f6, 2, L + 16) && ram(e, 0xFA, fa, 2, L + 18);
        }
    }
    if (!ok[0] && !ok[1]) { printf("no ECU answers (ignition on? CAN wires?)\n"); return 1; }
    printf("%-40s %-18s %-18s\n", "", "MASTER", "SLAVE");
#define ROW(label, ...) do { printf("%-40s", label); for (i = 0; i < 2; i++) { char v[64] = "-"; if (ok[i]) snprintf(v, sizeof(v), __VA_ARGS__); printf(" %-18s", v); } printf("\n"); } while (0)
    ROW("ECU firmware", "%s", id[i][0] ? (char *)id[i] : "?");
    ROW("System type", "%s", c[i][0x2159] == 0x80 ? "M/S single vap." : c[i][0x2159] == 0x81 ? "M/S twin vap." : c[i][0x2159] == 0xFF ? "standalone" : "?");
    ROW("Change to LPG: engine speed at least", "%u rpm", w16(c[i] + 0x0ECA));
    ROW("Change to LPG: MAP at most", "%.1f kPa", t_map(w16(c[i] + 0x0F80)));
    { char ot[2][32]; for (k = 0; k < 2; k++) ot_text(c[k], ot[k], sizeof(ot[k]));
      ROW("LPG injector opening time (0606)", "%s", ot[i]); }
    ROW("Min. engine speed for LPG", "%u rpm", w16(c[i] + 0x2002));
    ROW("Min. coolant temp for LPG", "%.1f C", t_temp(w16(c[i] + 0x2070)));
    ROW("Min. coolant for LPG after petrol start", "%.1f C", t_temp(w16(c[i] + 0x218A)));
    ROW("Max. coolant temp for LPG start", "%.1f C", t_temp(w16(c[i] + 0x2084)));
    ROW("Min. LPG differential pressure", "%.1f kPa", w16(c[i] + 0x2086) * 505.6 / 65536);
    ROW("Min. gasoline input pulse", "%.2f ms", w16(c[i] + 0x2092) * 104.85 / 65536);
    ROW("MAP sensor valid range", "%.1f-%.1f kPa", t_map(w16(c[i] + 0x7208)), t_map(w16(c[i] + 0x7108)));
    printf("Base translation map (0,1,2,3,4,5,6,7,8,10,11,14,18,22,26,30 ms):\n");
    for (i = 0; i < 2; i++) {
        if (!ok[i]) continue;
        printf("  %-7s", ECUS[i].name);
        for (k = 0; k < 16; k++) printf(" %.3f", w16(c[i] + 0x2160 + 2 * k) / 16384.0);
        printf("\n");
    }
    if (ok[0] && ok[1]) {
        int same = 1;
        for (k = 0; k < (int)(sizeof(CAL) / sizeof(CAL[0])); k++)
            if (memcmp(c[0] + CAL[k].a, c[1] + CAL[k].a, CAL[k].n)) same = 0;
        printf("master and slave settings above: %s\n", same ? "identical" : "DIFFERENT");
    }
    printf("\nLive (single-vaporiser system: only the MASTER has the sensors, the slave column is not meaningful):\n");
    ROW("Mode", "%s", lv[i] ? mode_text(w16(live[i] + 12)) : "?");
    ROW("Engine speed", "%u rpm", lv[i] ? w16(live[i]) : 0);
    ROW("MAP", "%.1f kPa", lv[i] ? t_map(w16(live[i] + 8)) : 0);
    ROW("LPG rail pressure (abs)", "%.1f kPa", lv[i] ? t_map(w16(live[i] + 10)) : 0);
    ROW("LPG differential pressure", "%.1f kPa", lv[i] ? w16(live[i] + 14) * 505.6 / 65536 : 0);
    ROW("Coolant", "%.1f C", lv[i] ? t_temp(w16(live[i] + 4)) : 0);
    ROW("Battery", "%.1f V", lv[i] ? w16(live[i] + 6) * 20.0 / 65536 : 0);
    ROW("Gasoline input pulse", "%.2f ms", lv[i] ? w16(live[i] + 16) * 104.85 / 65536 : 0);
    ROW("LPG injection time", "%.2f ms", lv[i] ? w16(live[i] + 18) * 104.85 / 65536 : 0);
    ROW("LPG overall compensation", "%.3f", lv[i] ? w16(live[i] + 2) * 4.0 / 65536 : 0);
#undef ROW
    return 0;
}

/* Set the opening-time map 0606 flat to `ms`. With refit, change the base
 * translation map 2160 so the gas time (petrol x factor x comp + opening time)
 * stays the same at every fuel-pulse site: factor += (old - new) / (site ms x comp).
 * The overall compensation differs per car and load; REFIT_COMP is a typical
 * value (0.85-0.95 seen on a real car), so pulses move by a few hundredths of
 * a millisecond at most. Returns 0 when nothing could be done. */
#define REFIT_COMP 0.9
static int set_opentime(BYTE *img, double ms, int refit)
{
    double lo, hi, delta;
    WORD raw = (WORD)(ms * 65536 / 13.13 + 0.5);
    int k, clamped = 0;
    ot_range(img, &lo, &hi);
    if (hi - lo >= 0.005) {
        printf("the opening-time map is not flat (%.2f-%.2f ms); mbecal only changes flat maps. Nothing written.\n", lo, hi);
        return 0;
    }
    delta = lo - ms;
    if (delta < 0.005 && delta > -0.005) { printf("the opening time is already %.2f ms\n", lo); return 1; }
    printf("LPG injector opening time: %.2f ms -> %.2f ms\n", lo, ms);
    for (k = 0; k < 256; k++) { img[0x0606 + 2 * k] = (BYTE)raw; img[0x0607 + 2 * k] = (BYTE)(raw >> 8); }
    if (!refit) {
        printf("--no-refit: the base map is NOT changed, so every gas pulse changes by %+.2f ms.\n", -delta);
        return 1;
    }
    printf("base translation map re-fitted so the gas pulses stay the same (assumed compensation %.2f):\n", REFIT_COMP);
    printf("  site ms  factor now -> new\n");
    for (k = 0; k < 16; k++) {
        double site = w16(img + 0x41C0 + 2 * k) * 104.85 / 65536;
        double f = w16(img + 0x2160 + 2 * k) / 16384.0, nf = f;
        if (site >= 0.5) nf = f + delta / (site * REFIT_COMP);
        if (nf < 0) { nf = 0; clamped = 1; }
        if (nf > 3.99) { nf = 3.99; clamped = 1; }
        {
            WORD r = (WORD)(nf * 16384 + 0.5);
            img[0x2160 + 2 * k] = (BYTE)r; img[0x2161 + 2 * k] = (BYTE)(r >> 8);
        }
        printf("  %7.1f  %6.3f -> %6.3f\n", site, f, nf);
    }
    if (clamped) printf("NOTE: some factors hit their limit, so the gas pulses there do change. Check the result.\n");
    return 1;
}

static int load_ecc(const char *fn, BYTE *img)
{
    FILE *f = fopen(fn, "rb");
    size_t n;
    if (!f) { printf("cannot open %s\n", fn); return 0; }
    memset(img, 0xFF, 0x10000);
    n = fread(img, 1, 0x10000, f);
    fclose(f);
    if (n != CAL_LEN) { printf("%s: %u bytes, expected %u (a Vogas .ecc)\n", fn, (unsigned)n, CAL_LEN); return 0; }
    return 1;
}

static void usage(void)
{
    printf("mbecal status\n"
           "mbecal read <out.ecc> [--slave]\n"
           "mbecal write <in.ecc> [--yes]\n"
           "mbecal switchover <rpm 1000-3000> <max MAP kPa 30-100> [--yes]\n"
           "mbecal opentime <ms 0.5-4.0> [--no-refit] [--yes]\n"
           "(--slave: read the slave instead of the master. --master-only: write only the master, for testing.)\n"
           "The command can also be written with dashes: --status, --read, --write, --switchover.\n"
           "Close Vogas first. Engine off, ignition on.\n");
}

int main(int argc, char **argv)
{
    int i, yes = 0, necu = 2, slave = 0, refit = 1;
    for (i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--yes")) yes = 1;
        else if (!strcmp(argv[i], "--master-only")) necu = 1;
        else if (!strcmp(argv[i], "--slave")) slave = 1;
        else if (!strcmp(argv[i], "--no-refit")) refit = 0;
    }
    if (argc >= 2) while (argv[1][0] == '-' && argv[1][1] && strcmp(argv[1], "--yes") && strcmp(argv[1], "--slave") && strcmp(argv[1], "--master-only") && strcmp(argv[1], "--no-refit")) argv[1]++;
    if (argc >= 2 && !strcmp(argv[1], "status")) {
        if (!open_box()) return 1;
        return status();
    }
    if (argc < 3) { usage(); return 2; }
    if (!strcmp(argv[1], "read") || !strcmp(argv[1], "backup")) {
        FILE *f;
        if (!open_box()) return 1;
        if (!unlock(&ECUS[slave])) { printf("%s ECU does not answer\n", ECUS[slave].name); return 1; }
        if (!read_full(&ECUS[slave], cur[0])) return 1;
        f = fopen(argv[2], "wb");
        if (!f) { printf("cannot write %s\n", argv[2]); return 1; }
        fwrite(cur[0], 1, CAL_LEN, f);
        fclose(f);
        printf("saved %s (%s ECU calibration, %u bytes)\n", argv[2], ECUS[slave].name, CAL_LEN);
        return 0;
    }
    if (!strcmp(argv[1], "write")) {
        if (!load_ecc(argv[2], want) || !open_box()) return 1;
        return do_write(necu, yes);
    }
    if (!strcmp(argv[1], "switchover") && argc >= 4) {
        int rpm = atoi(argv[2]);
        double kpa = atof(argv[3]);
        WORD raw;
        if (rpm < 1000 || rpm > 3000 || kpa < 30 || kpa > 100) { usage(); return 2; }
        raw = (WORD)((kpa - 5.5) * 65536 / 511.1 + 0.5);
        if (!open_box()) return 1;
        if (!unlock(&ECUS[0]) || !read_full(&ECUS[0], want)) { printf("master ECU does not answer\n"); return 1; }
        printf("current: change to LPG at >= %u rpm and MAP <= %.1f kPa\n", want[0x0ECA] | want[0x0ECB] << 8,
               5.5 + (want[0x0F80] | want[0x0F81] << 8) * 511.1 / 65536);
        want[0x0ECA] = (BYTE)rpm; want[0x0ECB] = (BYTE)(rpm >> 8);
        want[0x0F80] = (BYTE)raw; want[0x0F81] = (BYTE)(raw >> 8);
        printf("new:     change to LPG at >= %d rpm and MAP <= %.1f kPa\n", rpm, 5.5 + raw * 511.1 / 65536);
        return do_write(necu, yes);
    }
    if (!strcmp(argv[1], "opentime")) {
        double ms = atof(argv[2]);
        if (ms < 0.5 || ms > 4.0) { usage(); return 2; }
        if (!open_box()) return 1;
        if (!unlock(&ECUS[0]) || !read_full(&ECUS[0], want)) { printf("master ECU does not answer\n"); return 1; }
        if (!set_opentime(want, ms, refit)) return 1;
        return do_write(necu, yes);
    }
    usage();
    return 2;
}
