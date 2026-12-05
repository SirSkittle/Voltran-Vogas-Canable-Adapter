/* msimg32.dll proxy for Vogas.exe (Voltran Vogas MBE): emulates the MBE 963
 * USB-CAN comms interface on top of a CANable (slcan firmware).
 *
 * How it works
 *   Vogas.exe imports GradientFill from MSIMG32.dll. Windows loads DLLs from the
 *   program folder first, so this file (named msimg32.dll) is loaded instead.
 *   It forwards the five msimg32 exports to the real system DLL and patches the
 *   import table of Vogas.exe:
 *     SetupDiGetClassDevsW / EnumDeviceInterfaces / GetDeviceInterfaceDetailW /
 *     DestroyDeviceInfoList  -> report one fake "\\?\USB#VID_FEFE&PID_0001#..." device
 *     CreateFileA            -> fake handles for <path>, <path>\PIPE00, <path>\PIPE01
 *     WriteFile/ReadFile     -> MBE USB protocol: request [cls, fun, data...],
 *                               reply [status, data...]
 *     DeviceIoControl, CloseHandle -> handled for the fake handles
 *   Everything else is passed to Windows unchanged.
 *
 * The CAN side (ISO-TP style frames to the ECU) is described in docs/MBE_PROTOCOL.md.
 * Settings: VogasCANable.ini next to this DLL, see README.md.
 * Log: %TEMP%\VogasCANable.log
 *
 * Firmware flashing is NOT supported and the program-flash erase commands are
 * blocked. See MBE_FIRMWARE_FLASHING below before changing that.
 */

/* ------------------------------------------------------------------------ */
/* Firmware flashing (build option, NOT implemented)                         */
/* ------------------------------------------------------------------------ */
/* Erasing or reprogramming the ECU's program flash can leave the ECU dead
 * (no application, possibly no working boot loader). This driver therefore
 * refuses the erase commands (service 3, 04/000B, 04/0014 'E') and only
 * allows calibration (class 1) downloads.
 *
 * Simply letting the erase commands through is NOT enough to flash firmware
 * and would be the worst possible outcome: the ECU gets erased, but the
 * programming step fails. What is missing:
 *   - the 963 box classes 05 (code download) and 09 (code erase/write) that
 *     the PC software uses for firmware upgrades are not decoded or emulated;
 *   - the ECU's boot mode (ID "#8...") and its CAN behaviour there are unknown;
 *   - nothing of this has ever been tested on an emulator or a real ECU.
 * If you want to implement it, define MBE_FIRMWARE_FLASHING when building, then
 * work through every #error below. Test against a spare ECU on the bench, never
 * against the only ECU in a car. */
#ifdef MBE_FIRMWARE_FLASHING
#error "Firmware flashing is not implemented. Remove this line only after implementing box classes 05/09 (see the comment above)."
#endif

#include "slcan.c"

/* ------------------------------------------------------------------------ */
/* msimg32 forwarding                                                        */
/* ------------------------------------------------------------------------ */

static HMODULE g_realImg;
static FARPROC p_GradientFill, p_AlphaBlend, p_TransparentBlt, p_vSetDdrawflag;

static void load_real_msimg32(void)
{
    char p[MAX_PATH];
    UINT n;
    if (g_realImg) return;
    n = GetSystemDirectoryA(p, MAX_PATH - 16); /* WOW64 redirects this to SysWOW64 */
    if (n == 0 || n > MAX_PATH - 16) lstrcpyA(p, "C:\\Windows\\System32");
    lstrcatA(p, "\\msimg32.dll");
    g_realImg = LoadLibraryA(p);
    if (!g_realImg) return;
    p_GradientFill = GetProcAddress(g_realImg, "GradientFill");
    p_AlphaBlend = GetProcAddress(g_realImg, "AlphaBlend");
    p_TransparentBlt = GetProcAddress(g_realImg, "TransparentBlt");
    p_vSetDdrawflag = GetProcAddress(g_realImg, "vSetDdrawflag");
}

BOOL WINAPI px_GradientFill(HDC a, PTRIVERTEX b, ULONG c, PVOID d, ULONG e, ULONG f)
{
    load_real_msimg32();
    return p_GradientFill ? ((BOOL(WINAPI *)(HDC, PTRIVERTEX, ULONG, PVOID, ULONG, ULONG))p_GradientFill)(a, b, c, d, e, f) : FALSE;
}
BOOL WINAPI px_AlphaBlend(HDC a, int b, int c, int d, int e, HDC f, int g, int h, int i, int j, BLENDFUNCTION k)
{
    load_real_msimg32();
    return p_AlphaBlend ? ((BOOL(WINAPI *)(HDC, int, int, int, int, HDC, int, int, int, int, BLENDFUNCTION))p_AlphaBlend)(a, b, c, d, e, f, g, h, i, j, k) : FALSE;
}
BOOL WINAPI px_TransparentBlt(HDC a, int b, int c, int d, int e, HDC f, int g, int h, int i, int j, UINT k)
{
    load_real_msimg32();
    return p_TransparentBlt ? ((BOOL(WINAPI *)(HDC, int, int, int, int, HDC, int, int, int, int, UINT))p_TransparentBlt)(a, b, c, d, e, f, g, h, i, j, k) : FALSE;
}
VOID WINAPI px_vSetDdrawflag(void)
{
    load_real_msimg32();
    if (p_vSetDdrawflag) ((VOID(WINAPI *)(void))p_vSetDdrawflag)();
}
BOOL WINAPI px_DllInitialize(HINSTANCE a, DWORD b, LPVOID c)
{
    (void)a; (void)b; (void)c;
    return TRUE;
}

/* ------------------------------------------------------------------------ */
/* fake device                                                               */
/* ------------------------------------------------------------------------ */

#define FAKE_PATH_A "\\\\?\\usb#vid_fefe&pid_0001#canable0#{be4c0014-1df0-4710-89df-3f7e7d35ded5}"
static const WCHAR FAKE_PATH_W[] = L"\\\\?\\usb#vid_fefe&pid_0001#canable0#{be4c0014-1df0-4710-89df-3f7e7d35ded5}";
#define FAKE_HDEVINFO ((HDEVINFO)(ULONG_PTR)0x5E7A1000)

static HANDLE g_hMain, g_hIn, g_hOut; /* events used as unique handle values */
static CRITICAL_SECTION g_boxcs;
static BYTE g_reply[300];
static DWORD g_replyLen;

/* box state */
static DWORD g_objId[32];        /* message object -> CAN id */
static BYTE g_objFlags[32];
static BYTE g_sfResult;          /* last single-frame transaction result */
static BYTE g_sfLen;
static BYTE g_sfData[256];
static int g_canOpen;
#define MAX_READ_CHUNK 64       /* see the comment in the 06/00 handler */
#define MAX_WRITE_CHUNK 64      /* request = 7 + n bytes, must stay below the ECU's 80-byte buffer */
static int g_allowWrite = 1;
static int g_bitrateKbit = 500;  /* VogasCANable.ini Bitrate=, MBE 980 ECUs use 500 */
static BYTE g_buf[0x10000];      /* emulated interface buffer */
static DWORD g_bufPtr;
static BYTE g_xferErr;            /* last buffered transfer error */

/* Commit guard. Vogas writes a calibration as one pass of buffered downloads in
 * ascending address order, then sends the commit (02 03) itself. If any download
 * of that pass failed, the ECU's spare bank holds only part of the new data, and
 * a commit would fill the rest from the old bank: a half-old, half-new
 * calibration. So the commit is refused until a later pass completes cleanly
 * (rewriting the same data succeeds, because flash bits already programmed to
 * the same value verify fine). One entry per ECU, keyed by its request ID. */
typedef struct { DWORD txid; DWORD lastAddr; int inPass; int passFailed; } wnode_t;
static wnode_t g_wnode[4];
static char g_iniPath[MAX_PATH];

static wnode_t *wnode(DWORD txid)
{
    int i;
    for (i = 0; i < 4; i++) if (g_wnode[i].txid == txid) return &g_wnode[i];
    for (i = 0; i < 4; i++) if (!g_wnode[i].txid) { g_wnode[i].txid = txid; return &g_wnode[i]; }
    return &g_wnode[3];
}

static BOOL(WINAPI *real_CreateFileA_ok)(void);
static HANDLE(WINAPI *r_CreateFileA)(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
static BOOL(WINAPI *r_ReadFile)(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL(WINAPI *r_WriteFile)(HANDLE, LPCVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL(WINAPI *r_DeviceIoControl)(HANDLE, DWORD, LPVOID, DWORD, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
static BOOL(WINAPI *r_CloseHandle)(HANDLE);
static HDEVINFO(WINAPI *r_SetupDiGetClassDevsW)(const GUID *, PCWSTR, HWND, DWORD);
static BOOL(WINAPI *r_SetupDiEnumDeviceInterfaces)(HDEVINFO, PSP_DEVINFO_DATA, const GUID *, DWORD, PSP_DEVICE_INTERFACE_DATA);
static BOOL(WINAPI *r_SetupDiGetDeviceInterfaceDetailW)(HDEVINFO, PSP_DEVICE_INTERFACE_DATA, PSP_DEVICE_INTERFACE_DETAIL_DATA_W, DWORD, PDWORD, PSP_DEVINFO_DATA);
static BOOL(WINAPI *r_SetupDiDestroyDeviceInfoList)(HDEVINFO);

static int is_fake(HANDLE h) { return h && (h == g_hMain || h == g_hIn || h == g_hOut); }

static void hexlog(const char *pfx, const BYTE *d, DWORD n)
{
    char s[600];
    DWORD i, p = 0;
    if (!g_log) return;
    for (i = 0; i < n && p < 580; i++) p += wsprintfA(s + p, "%02X ", d[i]);
    s[p] = 0;
    logf("%s%s", pfx, s);
}

/* ---- CAN / ISO-TP ------------------------------------------------------- */

static int g_openFailed; /* last open attempt failed: retry quietly, Vogas polls every 250 ms */

static int can_ensure_open(void)
{
    int ok, saved = g_log;
    if (g_canOpen && alive()) return 1;
    if (g_openFailed) g_log = 0;
    ok = port_open();
    g_log = saved;
    if (!ok) {
        if (!g_openFailed) logf("CANable not found (retrying quietly until it appears)");
        g_openFailed = 1;
        return 0;
    }
    if (g_openFailed) logf("CANable appeared");
    g_openFailed = 0;
    {   /* slcan bitrate codes S0..S8 */
        static const int kb[9] = {10, 20, 50, 100, 125, 250, 500, 800, 1000};
        char cmd[16] = "\r\r\rC\rS6\rO\r";
        int k;
        for (k = 0; k < 9; k++) if (kb[k] == g_bitrateKbit) cmd[6] = (char)('0' + k);
        port_cmd(cmd);
    }
    Sleep(20);
    g_canOpen = 1;
    logf("CAN open at %d kbit/s on %s", g_bitrateKbit, g_portInUse);
    return 1;
}

/* ECU frames that arrive outside a transaction (the commit-finished "01 E2"
 * notice) are kept here for 02/09 Receive CAN Message. */
#define ASYNC_MAX 16
static frame_t g_async[ASYNC_MAX];
static int g_asyncN;

static int is_rx_object_id(DWORD id)
{
    int i;
    for (i = 0; i < 32; i++)
        if (g_objId[i] == id && (g_objFlags[i] & 4)) return 1;
    return 0;
}

/* Only queue frames Vogas can ask for (registered RX objects). The master and
 * slave talk to each other on 0x0CC00003 all the time; queueing that traffic
 * overflowed the queue while Vogas was idle. */
static int rx_filter(const frame_t *f)
{
    return f->ext && is_rx_object_id(f->id);
}

static void keep_async(const frame_t *f)
{
    if (!f->ext || !is_rx_object_id(f->id)) return;
    if (g_asyncN == ASYNC_MAX) { memcpy(g_async, g_async + 1, sizeof(frame_t) * (ASYNC_MAX - 1)); g_asyncN--; }
    g_async[g_asyncN++] = *f;
    logf("kept unsolicited frame from %08lX: %02X %02X", f->id, f->data[0], f->data[1]);
}

/* move queued frames into the async store instead of throwing them away */
static void drain_to_async(void)
{
    frame_t f;
    while (q_pop(&f)) keep_async(&f);
}

/* send payload with ISO-TP framing (no flow control), wait for reply on rxid */
static int isotp_transact(DWORD txid, DWORD rxid, const BYTE *tx, int txlen, BYTE *rx, int rxmax, DWORD tmo)
{
    BYTE f8[8];
    frame_t f;
    DWORD start;
    int i, want = -1, got = 0, p, seq, rxseq = 0;

    if (!can_ensure_open()) return -1;
    drain_to_async();
    memset(f8, 0, 8);
    if (txlen <= 7) {
        f8[0] = (BYTE)txlen;
        for (i = 0; i < txlen; i++) f8[1 + i] = tx[i];
        send_frame(txid, 8, f8);
    } else {
        f8[0] = 0x10; f8[1] = (BYTE)txlen;
        for (i = 0; i < 6; i++) f8[2 + i] = tx[i];
        send_frame(txid, 8, f8);
        for (p = 6, seq = 1; p < txlen; seq++) {
            memset(f8, 0, 8);
            f8[0] = (BYTE)(0x20 | (seq & 15));
            for (i = 0; i < 7 && p < txlen; i++) f8[1 + i] = tx[p++];
            Sleep(1);
            send_frame(txid, 8, f8);
        }
    }
    start = GetTickCount();
    while (GetTickCount() - start < tmo && alive()) {
        if (!q_pop(&f)) { WaitForSingleObject(g_rxEvt, 5); continue; }
        if (!f.ext || f.id != rxid) { keep_async(&f); continue; }
        switch (f.data[0] >> 4) {
        case 0:
            want = f.data[0] & 15;
            if (want > 7) want = 7;
            for (i = 0; i < want && got < rxmax; i++) rx[got++] = f.data[1 + i];
            return got;
        case 1:
            want = f.data[1]; got = 0; rxseq = 1;
            for (i = 0; i < 6 && got < rxmax && got < want; i++) rx[got++] = f.data[2 + i];
            break;
        default: /* consecutive frame (the ECU does not wrap its 0x2N counter) */
            if (want < 0) { logf("ignored odd frame %02X from %08lX", f.data[0], f.id); break; }
            if (f.data[0] != (BYTE)(0x20 + rxseq)) {
                /* a frame of this reply was lost: never splice the remaining data
                 * in at the wrong offset, fail the transaction instead */
                logf("reply frame out of sequence (got %02X, expected %02X): dropped reply", f.data[0], 0x20 + rxseq);
                return -1;
            }
            rxseq++;
            for (i = 0; i < 7 && got < rxmax && got < want; i++) rx[got++] = f.data[1 + i];
            if (got >= want) return got;
            break;
        }
    }
    return want >= 0 ? got : -1; /* -1 = timeout / no reply */
}

/* ---- MBE USB protocol (963 interface emulation) -------------------------- */

static void reply(BYTE status, const BYTE *d, DWORD n)
{
    g_reply[0] = status;
    if (n > sizeof(g_reply) - 1) n = sizeof(g_reply) - 1;
    if (n) memcpy(g_reply + 1, d, n);
    g_replyLen = n + 1;
}

static void box_request(const BYTE *q, DWORD n)
{
    BYTE cls = q[0], fun = n > 1 ? q[1] : 0;
    const BYTE *d = q + 2;
    DWORD dl = n > 2 ? n - 2 : 0;

    hexlog("BOX> ", q, n);
    switch ((cls << 8) | fun) {
    case 0x0000: { /* Get Identifier */
        static const BYTE id0[9] = "#963A101";
        static const BYTE id1[9] = {'#', 0, '9', 0, '6', 0, '3', 0, 0};
        static const BYTE id2[9] = {'9', '6', '3', 'A', '1', '0', '1', '0', '0'};
        char m[8];
        int mode = GetEnvironmentVariableA("VOGAS_IDMODE", m, sizeof(m)) ? m[0] - '0' : 2;
        reply(0, mode == 1 ? id1 : mode == 2 ? id2 : id0, 9);
        break;
    }
    case 0x0001: { static const BYTE id[8] = {'#','9','6','3','B','0','0','1'}; reply(0, id, 8); break; } /* boot block id */
    case 0x0002: { static const BYTE sn[8] = {'0','0','0','0','0','0','0','1'}; reply(0, sn, 8); break; } /* serial */
    case 0x0003: { /* supported classes: four 64-bit masks (big endian), 32 bytes */
        /* Vogas derives the device kind from byte 0 (0x52d290):
         * (b0 & 0x1E) == 0x1E -> kind 2 = CAN interface; b0 bit0 or b1 bit6
         * would add other kinds, and CAN ECUs are only attached to kind == 2. */
        BYTE cl[32];
        memset(cl, 0, sizeof(cl));
        cl[0] = 0x1E;
        reply(0, cl, 32);
        break;
    }
    case 0x0100: { BYTE t = 0x01; reply(0, &t, 1); break; }                         /* device type */
    case 0x0200: { BYTE nports = 1; reply(0, &nports, 1); break; }                  /* number of CAN ports */
    case 0x0201: case 0x0202: case 0x0203: case 0x0204: case 0x0207:
        reply(0, NULL, 0); break;
    case 0x0205: /* Setup CAN Message [port, obj, id32 BE, flags, word BE] */
        if (dl >= 7 && d[1] < 32) {
            g_objId[d[1]] = ((DWORD)d[2] << 24) | ((DWORD)d[3] << 16) | ((DWORD)d[4] << 8) | d[5];
            g_objFlags[d[1]] = d[6];
            logf("object %u -> id %08lX flags %02X", d[1], g_objId[d[1]], d[6]);
            can_ensure_open();
        }
        reply(0, NULL, 0);
        break;
    case 0x0206: /* Clear CAN Message [port, obj] */
        if (dl >= 2 && d[1] < 32) g_objId[d[1]] = 0;
        reply(0, NULL, 0);
        break;
    case 0x0209: { /* Receive CAN Message [port, obj] -> [dlc, d0..d7]; error status = nothing */
        DWORD id = dl >= 2 && d[1] < 32 ? g_objId[d[1]] : 0;
        int i, found = -1;
        drain_to_async();
        for (i = 0; i < g_asyncN; i++) if (g_async[i].id == id) { found = i; break; }
        if (found < 0) { reply(1, NULL, 0); break; }
        {
            BYTE r[9];
            r[0] = g_async[found].dlc;
            memcpy(r + 1, g_async[found].data, 8);
            memcpy(g_async + found, g_async + found + 1, sizeof(frame_t) * (g_asyncN - found - 1));
            g_asyncN--;
            reply(0, r, 9);
        }
        break;
    }
    case 0x0300: { BYTE bs[2] = {0x10, 0x00}; reply(0, bs, 2); break; }             /* buffer size 4096 */
    case 0x0400: { /* Start Single Frame Transaction */
        /* [port, txObj, txlen, retries, port, rxObj, rxlen, tmoHi, tmoLo, payload...] */
        DWORD txid, rxid, tmo;
        BYTE txo, rxo, txl;
        int r, tries;
        if (dl < 9) { reply(3, NULL, 0); break; }
        txo = d[1] & 31; txl = d[2]; rxo = d[5] & 31;
        tmo = ((DWORD)d[7] << 8) | d[8];
        if (tmo < 50) tmo = 50;
        if (tmo > 2000) tmo = 2000;
        txid = g_objId[txo] ? g_objId[txo] : 0x0CBE1101;
        rxid = g_objId[rxo] ? g_objId[rxo] : 0x0CBE0111;
        if (9u + txl > dl) txl = (BYTE)(dl - 9);
        if (txl >= 1 && (d[9] == 0x03 || (d[9] == 0x04 && txl >= 3 && d[10] == 0x00 && (d[11] == 0x0B || d[11] == 0x14)))) {
            /* service 3 = erase, 04/000B and 04/0014 'E' erase the program flash:
             * only used for firmware flashing, which this driver does not support
             * (see MBE_FIRMWARE_FLASHING at the top of this file) */
#ifdef MBE_FIRMWARE_FLASHING
#error "Decide here how erase commands are handled once flashing is implemented."
#endif
            logf("REFUSED erase/firmware command %02X %02X %02X", d[9], txl > 1 ? d[10] : 0, txl > 2 ? d[11] : 0);
            g_sfResult = 1; g_sfLen = 0;
            reply(0, NULL, 0);
            break;
        }
        if (txl >= 3 && d[9] == 0x01 && d[11] > MAX_READ_CHUNK + 8) {
            logf("refused service-1 read of %u bytes (ECU buffer limit)", d[11]);
            g_sfResult = 1; g_sfLen = 0;
            reply(0, NULL, 0);
            break;
        }
        if (txl >= 2 && d[9] == 0x02 && d[10] == 0x03) {
            wnode_t *wn = wnode(txid);
            int bad = wn->passFailed;
            wn->inPass = 0;
            /* ForceCommit is re-read here so it can be switched on while Vogas runs.
             * The ECU only erases its spare bank after a commit, so when the spare
             * bank holds different data from an interrupted write (rewrites fail
             * with A5), a forced commit is the only way to clear it. */
            if (bad && GetPrivateProfileIntA("slcan", "ForceCommit", 0, g_iniPath)) {
                logf("FORCED commit 02 03 to %08lX despite a failed download (ForceCommit=1): the ECU now runs a "
                     "mix of old and new values. Write the complete calibration again before driving, "
                     "and set ForceCommit=0.", txid);
                bad = 0;
            } else if (bad) {
                logf("REFUSED commit 02 03 to %08lX: a download of this write failed, the spare bank is incomplete. "
                     "Write again without changing anything. If that keeps failing (A5), see ForceCommit in the README.", txid);
                g_sfResult = 1; g_sfLen = 0;
                reply(0, NULL, 0);
                break;
            } else
                logf("commit 02 03 to %08lX: every download of this write succeeded", txid);
        }
        g_sfResult = 1; g_sfLen = 0;
        for (tries = 0; tries <= (d[3] & 7); tries++) {
            r = isotp_transact(txid, rxid, d + 9, txl, g_sfData, sizeof(g_sfData), tmo);
            if (r > 0 && g_sfData[0] == 0xFF) {
                /* seen right after ignition on: the ECU answers its first request with
                 * FF FF ..., which is never a valid reply code. Ask again. */
                hexlog("ECU< invalid reply, retrying: ", g_sfData, (DWORD)r);
                continue;
            }
            if (r > 0) { g_sfResult = 0; g_sfLen = (BYTE)r; break; }
        }
        if (g_sfResult) logf("no reply from ECU on %08lX", rxid);
        else hexlog("ECU< ", g_sfData, g_sfLen);
        reply(0, NULL, 0);
        break;
    }
    case 0x0401: { /* Read Single Frame Transaction -> [result, len, data] */
        BYTE r[258];
        r[0] = g_sfResult; r[1] = g_sfLen;
        if (g_sfLen) memcpy(r + 2, g_sfData, g_sfLen);
        reply(0, r, 2u + g_sfLen);
        break;
    }
    case 0x0301: /* Set Buffer Pointer [hi, lo] */
        if (dl >= 2) g_bufPtr = ((DWORD)d[0] << 8) | d[1];
        reply(0, NULL, 0);
        break;
    case 0x0302: { BYTE p2[2] = {(BYTE)(g_bufPtr >> 8), (BYTE)g_bufPtr}; reply(0, p2, 2); break; }
    case 0x0303: { /* Read Data From Buffer [n] -> [count, data...] (0x530810) */
        BYTE r[64];
        DWORD k = dl >= 1 ? d[0] : 0;
        if (k > 61) k = 61;
        if (g_bufPtr + k > sizeof(g_buf)) k = sizeof(g_buf) - g_bufPtr;
        r[0] = (BYTE)k;
        memcpy(r + 1, g_buf + g_bufPtr, k);
        reply(0, r, k + 1);
        g_bufPtr += k;
        break;
    }
    case 0x0304: { /* Write Data To Buffer [count, data...] -> [written] (0x5309f0) */
        BYTE w;
        DWORD k = dl >= 1 ? d[0] : 0;
        if (k > dl - 1) k = dl - 1;
        if (g_bufPtr + k > sizeof(g_buf)) k = sizeof(g_buf) - g_bufPtr;
        memcpy(g_buf + g_bufPtr, d + 1, k);
        g_bufPtr += k;
        w = (BYTE)k;
        reply(0, &w, 1);
        break;
    }
    case 0x0600: { /* Start Buffered Data Upload (ECU -> buffer) */
        /* [port, txObj, port, rxObj, 0, tmo(2), len(2), addr(2), seg, class, retries] */
        DWORD txid, rxid, len, addr, done = 0, tmo;
        BYTE seg, cls2;
        if (dl < 14) { reply(3, NULL, 0); break; }
        txid = g_objId[d[1] & 31] ? g_objId[d[1] & 31] : 0x0CBE1101;
        rxid = g_objId[d[3] & 31] ? g_objId[d[3] & 31] : 0x0CBE0111;
        tmo = ((DWORD)d[5] << 8) | d[6];
        if (tmo < 100) tmo = 100;
        len = ((DWORD)d[7] << 8) | d[8];
        addr = ((DWORD)d[9] << 8) | d[10];
        seg = d[11]; cls2 = d[12];
        logf("upload: class %u seg %02X addr %04lX len %lu", cls2, seg, addr, len);
        g_xferErr = 0;
        while (done < len) {
            BYTE rq[7], rp[256];
            DWORD chunk = len - done, a = addr + done;
            int r, tries;
            /* The ECU assembles replies in an 80-byte buffer (FB80h..FBCFh) with
             * no length check; a longer reply overwrites its TX pointer and the
             * ECU resets. Keep replies (1 + chunk) well below 80 bytes. */
            if (chunk > MAX_READ_CHUNK) chunk = MAX_READ_CHUNK;
            rq[0] = 0x01; rq[1] = 0x00; rq[2] = (BYTE)chunk; rq[3] = cls2; rq[4] = seg;
            rq[5] = (BYTE)(a >> 8); rq[6] = (BYTE)a;
            for (tries = 0, r = -1; tries < 3; tries++) {
                r = isotp_transact(txid, rxid, rq, 7, rp, sizeof(rp), tmo);
                if (r >= 1 && rp[0] == 0x81 && (DWORD)r >= 1 + chunk) break;
            }
            if (r < 1 || rp[0] != 0x81 || (DWORD)r < 1 + chunk) {
                logf("upload failed at %04lX (reply %d bytes, code %02X)", a, r, r > 0 ? rp[0] : 0);
                g_xferErr = 1;
                break;
            }
            memcpy(g_buf + done, rp + 1, chunk);
            done += chunk;
        }
        g_bufPtr = 0;
        reply(0, NULL, 0);
        break;
    }
    case 0x0601: { /* Start Buffered Data Download (buffer -> ECU, inactive calibration bank) */
        /* same layout as 06/00: [port, txObj, port, rxObj, 0, tmo(2), len(2), addr(2), seg, class, retries]
         * ECU: 02 02 <n> <class=1> <seg> <addrHi> <addrLo> <data> -> 82 | A5 verify | A9 engine running/bad */
        DWORD txid, rxid, len, addr, done = 0, tmo;
        BYTE seg, cls2;
        wnode_t *wn;
        if (dl < 14) { reply(3, NULL, 0); break; }
        txid = g_objId[d[1] & 31] ? g_objId[d[1] & 31] : 0x0CBE1101;
        rxid = g_objId[d[3] & 31] ? g_objId[d[3] & 31] : 0x0CBE0111;
        tmo = ((DWORD)d[5] << 8) | d[6];
        if (tmo < 300) tmo = 300;
        len = ((DWORD)d[7] << 8) | d[8];
        addr = ((DWORD)d[9] << 8) | d[10];
        seg = d[11]; cls2 = d[12];
        wn = wnode(txid);
        if (!wn->inPass || addr <= wn->lastAddr) {   /* addresses went back: a new write pass */
            wn->inPass = 1; wn->passFailed = 0;
        }
        wn->lastAddr = addr;
        if (!g_allowWrite) {
            logf("download refused: AllowWrite=0 in VogasCANable.ini");
            wn->passFailed = 1; reply(3, NULL, 0); break;
        }
        logf("download: class %u seg %02X addr %04lX len %lu", cls2, seg, addr, len);
        g_xferErr = 0;
#ifdef MBE_FIRMWARE_FLASHING
#error "Downloads of class 0 / program flash need the boot-mode protocol, see the top of this file."
#endif
        if (cls2 != 1 || addr + len > 0xFFFE) {
            logf("download refused: only calibration (class 1, below FFFE) may be written");
            g_xferErr = 1; wn->passFailed = 1; reply(0, NULL, 0); break;
        }
        while (done < len) {
            BYTE rq[7 + MAX_WRITE_CHUNK], rp[16];
            DWORD chunk = len - done, a = addr + done;
            int r;
            if (chunk > MAX_WRITE_CHUNK) chunk = MAX_WRITE_CHUNK;
            rq[0] = 0x02; rq[1] = 0x02; rq[2] = (BYTE)chunk; rq[3] = cls2; rq[4] = seg;
            rq[5] = (BYTE)(a >> 8); rq[6] = (BYTE)a;
            memcpy(rq + 7, g_buf + done, chunk);
            /* no retries: a failed program must not be repeated over half-written flash */
            r = isotp_transact(txid, rxid, rq, 7 + (int)chunk, rp, sizeof(rp), tmo);
            if (r < 1 || rp[0] != 0x82) {
                logf("download failed at %04lX (reply %d bytes, code %02X%s)", a, r, r > 0 ? rp[0] : 0,
                     r > 0 && rp[0] == 0xA5 ? " = flash verify failed" : r > 0 && rp[0] == 0xA9 ? " = refused (engine running?)" :
                     r > 0 && rp[0] == 0xA3 ? " = ECU locked" : "");
                g_xferErr = 1;
                break;
            }
            done += chunk;
        }
        if (!g_xferErr) logf("download ok: %lu bytes written to the inactive bank (commit 02 03 switches banks)", len);
        else wn->passFailed = 1;
        reply(0, NULL, 0);
        break;
    }
    case 0x0602: { /* Get Data Transfer Progress -> [error, hi, lo] */
        BYTE pr[3] = {g_xferErr, 0, 0};
        reply(0, pr, 3);
        break;
    }
    case 0x0B00: case 0x0B01:
        reply(0, NULL, 0);
        break;
    default:
        /* Not implemented: calibration download (06/01), flash/code erase and
         * write (05, 08, 09), test outputs (0D), security (0C), logging (07).
         * Answer with an error so Vogas reports a failure instead of believing
         * that a write succeeded. */
        logf("NOT SUPPORTED box request %02X/%02X (%lu data bytes) -> error", cls, fun, dl);
        reply(3, NULL, 0);
        break;
    }
    hexlog("BOX< ", g_reply, g_replyLen);
}

/* ---- hooks -------------------------------------------------------------- */

static HDEVINFO WINAPI h_SetupDiGetClassDevsW(const GUID *g, PCWSTR e, HWND w, DWORD fl)
{
    (void)g; (void)e; (void)w;
    if (!g_openFailed) logf("SetupDiGetClassDevsW(flags %lX) -> fake device list", fl);
    return FAKE_HDEVINFO;
}

static BOOL WINAPI h_SetupDiEnumDeviceInterfaces(HDEVINFO s, PSP_DEVINFO_DATA dd, const GUID *g, DWORD idx, PSP_DEVICE_INTERFACE_DATA out)
{
    if (s != FAKE_HDEVINFO) return r_SetupDiEnumDeviceInterfaces(s, dd, g, idx, out);
    if (idx > 0 || GetEnvironmentVariableA("VOGAS_NODEV", NULL, 0)) { SetLastError(ERROR_NO_MORE_ITEMS); return FALSE; }
    /* Only report the interface when the CANable can actually be opened: Vogas crashes (NULL call)
     * if a listed device then fails to open. Unlisted, it just keeps "searching for canbox". */
    if (!can_ensure_open()) { SetLastError(ERROR_NO_MORE_ITEMS); return FALSE; }
    if (out) {
        out->cbSize = sizeof(*out);
        if (g) out->InterfaceClassGuid = *g;
        out->Flags = SPINT_ACTIVE;
        out->Reserved = 0;
    }
    return TRUE;
}

static BOOL WINAPI h_SetupDiGetDeviceInterfaceDetailW(HDEVINFO s, PSP_DEVICE_INTERFACE_DATA i, PSP_DEVICE_INTERFACE_DETAIL_DATA_W o, DWORD sz, PDWORD req, PSP_DEVINFO_DATA dd)
{
    DWORD need = (DWORD)(4 + sizeof(FAKE_PATH_W));
    if (s != FAKE_HDEVINFO) return r_SetupDiGetDeviceInterfaceDetailW(s, i, o, sz, req, dd);
    if (req) *req = need;
    if (!o || sz < need) { SetLastError(ERROR_INSUFFICIENT_BUFFER); return FALSE; }
    memcpy(o->DevicePath, FAKE_PATH_W, sizeof(FAKE_PATH_W));
    return TRUE;
}

static BOOL WINAPI h_SetupDiDestroyDeviceInfoList(HDEVINFO s)
{
    if (s == FAKE_HDEVINFO) return TRUE;
    return r_SetupDiDestroyDeviceInfoList(s);
}

/* "COM5", "\\.\COM5" -> 1 if it names the port the CANable is on */
static int is_canable_port(const char *n)
{
    const char *p = n;
    if (p[0] == '\\' && p[1] == '\\' && p[2] == '.' && p[3] == '\\') p += 4;
    if (!((p[0] | 32) == 'c' && (p[1] | 32) == 'o' && (p[2] | 32) == 'm' && p[3] >= '0' && p[3] <= '9')) return 0;
    if (!can_ensure_open()) return 0;
    return lstrcmpiA(p, g_portInUse) == 0;
}

static HANDLE WINAPI h_CreateFileA(LPCSTR n, DWORD a, DWORD sh, LPSECURITY_ATTRIBUTES sa, DWORD cd, DWORD fl, HANDLE t)
{
    int L = lstrlenA(FAKE_PATH_A);
    if (n && is_canable_port(n)) {
        logf("blocked Vogas from opening %s (in use by the CANable driver)", n);
        SetLastError(ERROR_ACCESS_DENIED);
        return INVALID_HANDLE_VALUE;
    }
    if (n && lstrlenA(n) >= L) {
        char head[160];
        lstrcpynA(head, n, L + 1);
        if (lstrcmpiA(head, FAKE_PATH_A) == 0) {
            const char *rest = n + L;
            HANDLE h;
            if (!can_ensure_open()) { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
            if (*rest == 0) h = g_hMain;
            else if (lstrcmpiA(rest, "\\PIPE00") == 0) h = g_hIn;
            else if (lstrcmpiA(rest, "\\PIPE01") == 0) h = g_hOut;
            else { SetLastError(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE_VALUE; }
            logf("open %s -> fake handle", n);
            return h;
        }
    }
    return r_CreateFileA(n, a, sh, sa, cd, fl, t);
}

static HANDLE(WINAPI *r_CreateFileW)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);

static HANDLE WINAPI h_CreateFileW(LPCWSTR n, DWORD a, DWORD sh, LPSECURITY_ATTRIBUTES sa, DWORD cd, DWORD fl, HANDLE t)
{
    if (n && (n[0] == '\\' || (n[0] | 32) == 'c')) {
        char an[260];
        int i;
        for (i = 0; i < 259 && n[i]; i++) an[i] = (char)(n[i] < 128 ? n[i] : '?');
        an[i] = 0;
        if (is_canable_port(an)) return h_CreateFileA(an, a, sh, sa, cd, fl, t);
        if (lstrlenA(an) >= lstrlenA(FAKE_PATH_A)) {
            char head[160];
            lstrcpynA(head, an, lstrlenA(FAKE_PATH_A) + 1);
            if (lstrcmpiA(head, FAKE_PATH_A) == 0) return h_CreateFileA(an, a, sh, sa, cd, fl, t);
        }
    }
    return r_CreateFileW(n, a, sh, sa, cd, fl, t);
}

/* Vogas uses the MSLU (unicows) loader: CreateFileW is reached through a
 * pointer in .data that a lazy stub fills in. Find the stub by pattern
 *   68 <ptr> 68 <"CreateFileW">  and point the slot at our hook. */
static void patch_mslu_createfilew(HMODULE exe)
{
    BYTE *base = (BYTE *)exe;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
    DWORD size = nt->OptionalHeader.SizeOfImage, i, name = 0;
    static const char nm[] = "CreateFileW";
    for (i = 0; i + sizeof(nm) < size; i++)
        if (base[i] == 'C' && lstrcmpA((const char *)(base + i), nm) == 0) { name = (DWORD)(ULONG_PTR)(base + i); break; }
    if (!name) { logf("MSLU CreateFileW name not found"); return; }
    for (i = 0; i + 10 < size; i++) {
        if (base[i] == 0x68 && base[i + 5] == 0x68 && *(DWORD *)(base + i + 6) == name) {
            DWORD slot = *(DWORD *)(base + i + 1), old;
            void **p = (void **)(ULONG_PTR)slot;
            if (slot < (DWORD)(ULONG_PTR)base || slot >= (DWORD)(ULONG_PTR)base + size) continue;
            VirtualProtect(p, sizeof(void *), PAGE_READWRITE, &old);
            *p = (void *)h_CreateFileW;
            VirtualProtect(p, sizeof(void *), old, &old);
            logf("hooked MSLU CreateFileW slot at %08lX", slot);
            return;
        }
    }
    logf("MSLU CreateFileW stub not found");
}

static BOOL WINAPI h_WriteFile(HANDLE h, LPCVOID b, DWORD n, LPDWORD w, LPOVERLAPPED o)
{
    if (!is_fake(h)) return r_WriteFile(h, b, n, w, o);
    if (h != g_hOut || n < 2) { if (w) *w = n; return TRUE; }
    EnterCriticalSection(&g_boxcs);
    box_request((const BYTE *)b, n);
    LeaveCriticalSection(&g_boxcs);
    if (w) *w = n;
    return TRUE;
}

static BOOL WINAPI h_ReadFile(HANDLE h, LPVOID b, DWORD n, LPDWORD r, LPOVERLAPPED o)
{
    DWORD k;
    if (!is_fake(h)) return r_ReadFile(h, b, n, r, o);
    EnterCriticalSection(&g_boxcs);
    k = g_replyLen < n ? g_replyLen : n;
    if (k) memcpy(b, g_reply, k);
    g_replyLen = 0;
    LeaveCriticalSection(&g_boxcs);
    if (r) *r = k;
    return TRUE;
}

static BOOL WINAPI h_DeviceIoControl(HANDLE h, DWORD code, LPVOID in, DWORD inl, LPVOID out, DWORD outl, LPDWORD ret, LPOVERLAPPED o)
{
    if (!is_fake(h)) return r_DeviceIoControl(h, code, in, inl, out, outl, ret, o);
    logf("DeviceIoControl %08lX in=%lu out=%lu", code, inl, outl);
    if (out && outl) {
        static const BYTE devdesc[18] = {18, 1, 0x10, 1, 0, 0, 0, 64, 0xFE, 0xFE, 0x01, 0x00, 0x00, 0x01, 1, 2, 3, 1};
        memset(out, 0, outl);
        if (code == 0x222051) memcpy(out, devdesc, outl < 18 ? outl : 18);
    }
    if (ret) *ret = code == 0x222051 ? (outl < 18 ? outl : 18) : 0;
    return TRUE;
}

static BOOL WINAPI h_CloseHandle(HANDLE h)
{
    if (is_fake(h)) return TRUE; /* keep our events alive for re-opens */
    return r_CloseHandle(h);
}

/* ---- crash diagnostics -------------------------------------------------- */

static LONG WINAPI crash_logger(EXCEPTION_POINTERS *ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION) {
#ifdef _M_IX86
        DWORD *sp = (DWORD *)ep->ContextRecord->Esp, i;
        logf("CRASH: access violation at %08lX (esp %08lX)", (DWORD)ep->ContextRecord->Eip, (DWORD)sp);
        for (i = 0; i < 24; i++) {
            MEMORY_BASIC_INFORMATION mbi;
            if (!VirtualQuery(sp + i, &mbi, sizeof(mbi)) || mbi.State != MEM_COMMIT) break;
            if (sp[i] >= 0x401000 && sp[i] < 0x700000) logf("  stack[%2lu] = %08lX", i, sp[i]);
        }
#endif
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ---- import table patching ---------------------------------------------- */

static void patch_iat(HMODULE mod, const char *dll, const char *fn, void *hook, void **orig)
{
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    IMAGE_DATA_DIRECTORY *dir = &nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    IMAGE_IMPORT_DESCRIPTOR *imp;
    if (!dir->VirtualAddress) return;
    for (imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + dir->VirtualAddress); imp->Name; imp++) {
        IMAGE_THUNK_DATA *names, *addrs;
        if (lstrcmpiA((char *)(base + imp->Name), dll) != 0) continue;
        names = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        addrs = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);
        for (; names->u1.AddressOfData; names++, addrs++) {
            IMAGE_IMPORT_BY_NAME *ibn;
            DWORD old;
            if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) continue;
            ibn = (IMAGE_IMPORT_BY_NAME *)(base + names->u1.AddressOfData);
            if (lstrcmpA((char *)ibn->Name, fn) != 0) continue;
            if (orig && !*orig) *orig = (void *)addrs->u1.Function;
            VirtualProtect(&addrs->u1.Function, sizeof(void *), PAGE_READWRITE, &old);
            addrs->u1.Function = (ULONG_PTR)hook;
            VirtualProtect(&addrs->u1.Function, sizeof(void *), old, &old);
            logf("hooked %s!%s", dll, fn);
        }
    }
}

static void load_settings(HINSTANCE self)
{
    char ini[MAX_PATH];
    DWORD n = GetModuleFileNameA(self, ini, MAX_PATH - 20), i;
    for (i = n; i > 0 && ini[i - 1] != '\\' && ini[i - 1] != '/'; i--) {}
    ini[i] = 0;
    lstrcatA(ini, "VogasCANable.ini");
    lstrcpynA(g_iniPath, ini, MAX_PATH);
    GetPrivateProfileStringA("slcan", "Port", "auto", g_cfgPort, sizeof(g_cfgPort), ini);
    g_log = GetPrivateProfileIntA("slcan", "Log", 0, ini);
    g_allowWrite = GetPrivateProfileIntA("slcan", "AllowWrite", 1, ini);
    g_bitrateKbit = (int)GetPrivateProfileIntA("slcan", "Bitrate", 500, ini);
    GetPrivateProfileStringA("slcan", "UsbId", "", g_cfgUsbId, sizeof(g_cfgUsbId), ini);
    g_rxFilter = rx_filter;
    g_dropOwnTx = 0;
    n = GetTempPathA(MAX_PATH - 24, g_logPath);
    if (n == 0 || n > MAX_PATH - 24) g_logPath[0] = 0;
    lstrcatA(g_logPath, "VogasCANable.log");
    {   /* keep the log from growing without limit: past LogMaxMB, the old log
         * becomes VogasCANable.old.log (replacing an older one) and a new one starts */
        WIN32_FILE_ATTRIBUTE_DATA fa;
        DWORD maxMB = GetPrivateProfileIntA("slcan", "LogMaxMB", 20, ini);
        if (g_log && maxMB && GetFileAttributesExA(g_logPath, GetFileExInfoStandard, &fa) &&
            (fa.nFileSizeHigh || fa.nFileSizeLow > maxMB * 1024 * 1024)) {
            char old[MAX_PATH];
            lstrcpynA(old, g_logPath, MAX_PATH - 8);
            old[lstrlenA(old) - 4] = 0;            /* strip ".log" */
            lstrcatA(old, ".old.log");
            MoveFileExA(g_logPath, old, MOVEFILE_REPLACE_EXISTING);
        }
    }
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        HMODULE exe = GetModuleHandleA(NULL);
        slcan_attach(hinst);
        load_settings(hinst);
        InitializeCriticalSection(&g_boxcs);
        AddVectoredExceptionHandler(1, crash_logger);
        g_hMain = CreateEventA(NULL, TRUE, FALSE, NULL);
        g_hIn = CreateEventA(NULL, TRUE, FALSE, NULL);
        g_hOut = CreateEventA(NULL, TRUE, FALSE, NULL);
        {   SYSTEMTIME st;
            char exe_name[MAX_PATH], *b = exe_name, *q;
            GetLocalTime(&st);
            if (!GetModuleFileNameA(NULL, exe_name, MAX_PATH)) lstrcpyA(exe_name, "?");
            for (q = exe_name; *q; q++) if (*q == '\\' || *q == '/') b = q + 1;
            logf("==== VogasCANable loaded into %s, %04d-%02d-%02d ====", b, st.wYear, st.wMonth, st.wDay); }
        patch_iat(exe, "SETUPAPI.dll", "SetupDiGetClassDevsW", (void *)h_SetupDiGetClassDevsW, (void **)&r_SetupDiGetClassDevsW);
        patch_iat(exe, "SETUPAPI.dll", "SetupDiEnumDeviceInterfaces", (void *)h_SetupDiEnumDeviceInterfaces, (void **)&r_SetupDiEnumDeviceInterfaces);
        patch_iat(exe, "SETUPAPI.dll", "SetupDiGetDeviceInterfaceDetailW", (void *)h_SetupDiGetDeviceInterfaceDetailW, (void **)&r_SetupDiGetDeviceInterfaceDetailW);
        patch_iat(exe, "SETUPAPI.dll", "SetupDiDestroyDeviceInfoList", (void *)h_SetupDiDestroyDeviceInfoList, (void **)&r_SetupDiDestroyDeviceInfoList);
        r_CreateFileW = (HANDLE(WINAPI *)(LPCWSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE))
            GetProcAddress(GetModuleHandleA("kernel32.dll"), "CreateFileW");
        patch_mslu_createfilew(exe);
        patch_iat(exe, "KERNEL32.dll", "CreateFileW", (void *)h_CreateFileW, NULL);
        patch_iat(exe, "KERNEL32.dll", "CreateFileA", (void *)h_CreateFileA, (void **)&r_CreateFileA);
        patch_iat(exe, "KERNEL32.dll", "ReadFile", (void *)h_ReadFile, (void **)&r_ReadFile);
        patch_iat(exe, "KERNEL32.dll", "WriteFile", (void *)h_WriteFile, (void **)&r_WriteFile);
        patch_iat(exe, "KERNEL32.dll", "DeviceIoControl", (void *)h_DeviceIoControl, (void **)&r_DeviceIoControl);
        patch_iat(exe, "KERNEL32.dll", "CloseHandle", (void *)h_CloseHandle, (void **)&r_CloseHandle);
        if (!r_CreateFileA) r_CreateFileA = CreateFileA;
        if (!r_ReadFile) r_ReadFile = ReadFile;
        if (!r_WriteFile) r_WriteFile = WriteFile;
        if (!r_DeviceIoControl) r_DeviceIoControl = DeviceIoControl;
        if (!r_CloseHandle) r_CloseHandle = CloseHandle;
        (void)real_CreateFileA_ok;
    } else if (reason == DLL_PROCESS_DETACH) {
        slcan_detach();
    }
    return TRUE;
}
