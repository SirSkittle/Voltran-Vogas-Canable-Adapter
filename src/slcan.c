/*
 * slcan transport for a CANable / CANable 2.0 (or any other Lawicel "slcan"
 * compatible USB-CDC adapter): COM port discovery by USB ID, slcan framing,
 * a reader thread and a receive queue. Built without a C runtime.
 *
 * This file is #included by vogas_canable.c (the 963 interface emulation) and
 * mbeprobe.c. Call slcan_attach() once at start-up, then port_open(),
 * port_cmd(), send_frame(), q_pop() etc.; slcan_detach() at process exit.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <setupapi.h>

/* ------------------------------------------------------------------------ */
/* minimal freestanding helpers (no CRT)                                     */
/* ------------------------------------------------------------------------ */

void *memset(void *d, int c, size_t n)
{
    unsigned char *p = (unsigned char *)d;
    while (n--) *p++ = (unsigned char)c;
    return d;
}

void *memcpy(void *d, const void *s, size_t n)
{
    unsigned char *p = (unsigned char *)d;
    const unsigned char *q = (const unsigned char *)s;
    while (n--) *p++ = *q++;
    return d;
}

static char up(char c) { return (c >= 'a' && c <= 'z') ? (char)(c - 32) : c; }

/* case-insensitive substring search */
static int contains_ci(const char *hay, const char *needle)
{
    int i, j;
    if (!*needle) return 1;
    for (i = 0; hay[i]; i++) {
        for (j = 0; needle[j] && hay[i + j] && up(hay[i + j]) == up(needle[j]); j++)
            ;
        if (!needle[j]) return 1;
    }
    return 0;
}

static int hexval(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static const char HEX[] = "0123456789ABCDEF";

/* ------------------------------------------------------------------------ */
/* state                                                                     */
/* ------------------------------------------------------------------------ */

typedef struct {
    DWORD id;
    BYTE ext, rtr, dlc;
    BYTE data[8];
} frame_t;

#define QSIZE 512 /* power of two */

static CRITICAL_SECTION g_cs;      /* protects queue + port lifetime */
static CRITICAL_SECTION g_txcs;    /* serialises writes */
static HANDLE g_port = INVALID_HANDLE_VALUE;
static HANDLE g_thread;
static HANDLE g_stopEvt;
static HANDLE g_rxEvt;             /* auto-reset: "a frame was queued" */
static HANDLE g_txEvt;             /* overlapped write completion */
static volatile LONG g_portDead;

static frame_t g_q[QSIZE];
static unsigned g_qhead, g_qcount;
static DWORD g_dropped;

static DWORD g_txIds[8];
static unsigned g_txIdCount;

/* config */
static char g_cfgPort[64];
static char g_cfgUsbId[64];
static int g_log;
static int g_dropOwnTx = 1;
static char g_portInUse[64];

/* ------------------------------------------------------------------------ */
/* logging                                                                   */
/* ------------------------------------------------------------------------ */

static char g_logPath[MAX_PATH];
static void (*g_logHook)(const char *line, int len); /* used by mbeprobe.exe */

static void logf(const char *fmt, ...)
{
    char buf[512];
    int n;
    va_list ap;
    HANDLE h;
    DWORD wr;
    SYSTEMTIME st;

    if (!g_log) return;
    GetLocalTime(&st);
    n = wsprintfA(buf, "%02d:%02d:%02d.%03d ", st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);
    va_start(ap, fmt);
    n += wvsprintfA(buf + n, fmt, ap);
    va_end(ap);
    if (n > (int)sizeof(buf) - 3) n = sizeof(buf) - 3;
    buf[n++] = '\r';
    buf[n++] = '\n';
    if (g_logHook) g_logHook(buf, n);
    h = CreateFileA(g_logPath, FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                    OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) return;
    WriteFile(h, buf, (DWORD)n, &wr, NULL);
    CloseHandle(h);
}

/* ------------------------------------------------------------------------ */
/* COM port discovery                                                        */
/* ------------------------------------------------------------------------ */

/* {4D36E978-E325-11CE-BFC1-08002BE10318} */
static const GUID GUID_PORTS = {0x4D36E978, 0xE325, 0x11CE, {0xBF, 0xC1, 0x08, 0x00, 0x2B, 0xE1, 0x03, 0x18}};

static const char *const KNOWN_IDS[] = {
    "VID_AD50&PID_60C4", /* CANtact / CANable (slcan firmware) */
    "VID_16D0&PID_117E", /* CANable 2.0, normaldotcom canable2 slcan fw (verified) */
    NULL
};

static int multisz_has(const char *ms, DWORD len, const char *needle)
{
    DWORD i = 0;
    while (i < len && ms[i]) {
        if (contains_ci(ms + i, needle)) return 1;
        i += lstrlenA(ms + i) + 1;
    }
    return 0;
}

static int find_slcan_port(char *out, int outlen)
{
    HDEVINFO set;
    SP_DEVINFO_DATA dev;
    DWORD idx;
    int found = 0;

    set = SetupDiGetClassDevsA(&GUID_PORTS, NULL, NULL, DIGCF_PRESENT);
    if (set == INVALID_HANDLE_VALUE) return 0;

    for (idx = 0; !found; idx++) {
        char hwid[1024], name[256];
        DWORD type, sz;
        int match = 0, k;
        HKEY key;

        dev.cbSize = sizeof(dev);
        if (!SetupDiEnumDeviceInfo(set, idx, &dev)) break;

        memset(hwid, 0, sizeof(hwid));
        if (SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_HARDWAREID, &type, (BYTE *)hwid,
                                              sizeof(hwid) - 2, &sz)) {
            for (k = 0; KNOWN_IDS[k]; k++)
                if (multisz_has(hwid, sz, KNOWN_IDS[k])) match = 1;
            if (g_cfgUsbId[0] && multisz_has(hwid, sz, g_cfgUsbId)) match = 1;
        }
        memset(name, 0, sizeof(name));
        if (!match && SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_FRIENDLYNAME, &type,
                                                        (BYTE *)name, sizeof(name) - 1, &sz)) {
            if (contains_ci(name, "canable") || contains_ci(name, "cantact")) match = 1;
        }
        memset(name, 0, sizeof(name));
        if (!match && SetupDiGetDeviceRegistryPropertyA(set, &dev, SPDRP_DEVICEDESC, &type,
                                                        (BYTE *)name, sizeof(name) - 1, &sz)) {
            if (contains_ci(name, "canable") || contains_ci(name, "cantact")) match = 1;
        }
        if (!match) continue;

        key = SetupDiOpenDevRegKey(set, &dev, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
        if (key != INVALID_HANDLE_VALUE) {
            char pn[64];
            DWORD pl = sizeof(pn) - 1;
            memset(pn, 0, sizeof(pn));
            if (RegQueryValueExA(key, "PortName", NULL, &type, (BYTE *)pn, &pl) == ERROR_SUCCESS &&
                pn[0] && lstrlenA(pn) < outlen) {
                lstrcpyA(out, pn);
                found = 1;
                logf("auto-detected adapter on %s (hwid %s)", pn, hwid);
            }
            RegCloseKey(key);
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

/* ------------------------------------------------------------------------ */
/* receive queue                                                             */
/* ------------------------------------------------------------------------ */

static int is_own_tx_id(DWORD id)
{
    unsigned i;
    for (i = 0; i < g_txIdCount; i++)
        if (g_txIds[i] == id) return 1;
    return 0;
}

static void remember_tx_id(DWORD id)
{
    unsigned i;
    for (i = 0; i < g_txIdCount; i++)
        if (g_txIds[i] == id) return;
    if (g_txIdCount < 8) g_txIds[g_txIdCount++] = id;
}

static int (*g_rxFilter)(const frame_t *f); /* optional: return 0 to drop a frame before queueing */

static void q_push(const frame_t *f)
{
    if (g_rxFilter && !g_rxFilter(f)) return;
    EnterCriticalSection(&g_cs);
    if (g_dropOwnTx && is_own_tx_id(f->id)) {
        LeaveCriticalSection(&g_cs);
        if (g_log) logf("RX id=%03lX ignored (same ID as our own TX)", f->id);
        return;
    }
    if (g_qcount == QSIZE) { /* drop oldest, keep data fresh */
        g_qhead = (g_qhead + 1) & (QSIZE - 1);
        g_qcount--;
        g_dropped++;
        if (g_log && (g_dropped & 255) == 1) logf("rx queue overflow, %lu frames dropped so far", g_dropped);
    }
    g_q[(g_qhead + g_qcount) & (QSIZE - 1)] = *f;
    g_qcount++;
    LeaveCriticalSection(&g_cs);
    SetEvent(g_rxEvt);
}

static int q_pop(frame_t *f)
{
    int ok = 0;
    EnterCriticalSection(&g_cs);
    if (g_qcount) {
        *f = g_q[g_qhead];
        g_qhead = (g_qhead + 1) & (QSIZE - 1);
        g_qcount--;
        ok = 1;
    }
    LeaveCriticalSection(&g_cs);
    return ok;
}

static void q_clear(void)
{
    EnterCriticalSection(&g_cs);
    if (g_log && g_qcount) logf("rx queue cleared, %u unread frame(s) discarded", g_qcount);
    g_qhead = g_qcount = 0;
    LeaveCriticalSection(&g_cs);
    ResetEvent(g_rxEvt);
}

static unsigned q_count(void)
{
    unsigned n;
    EnterCriticalSection(&g_cs);
    n = g_qcount;
    LeaveCriticalSection(&g_cs);
    return n;
}

/* ------------------------------------------------------------------------ */
/* slcan line parser                                                         */
/* ------------------------------------------------------------------------ */

static void parse_line(const char *s, int len)
{
    frame_t f;
    int idlen, p, i, v;

    if (len < 1) return;
    switch (s[0]) {
    case 't': idlen = 3; f.ext = 0; f.rtr = 0; break;
    case 'T': idlen = 8; f.ext = 1; f.rtr = 0; break;
    case 'r': idlen = 3; f.ext = 0; f.rtr = 1; break;
    case 'R': idlen = 8; f.ext = 1; f.rtr = 1; break;
    default:
        if (s[0] != 'z' && s[0] != 'Z') {
            char txt[84];
            int n = len < 80 ? len : 80, k;
            for (k = 0; k < n; k++) txt[k] = (s[k] >= 32 && s[k] < 127) ? s[k] : '.';
            txt[n] = 0;
            logf("adapter says: \"%s\"", txt);
        }
        return; /* 'z'/'Z' tx ack, version replies, status etc. */
    }
    if (len < 1 + idlen + 1) return;
    f.id = 0;
    for (p = 1; p <= idlen; p++) {
        v = hexval(s[p]);
        if (v < 0) return;
        f.id = (f.id << 4) | (DWORD)v;
    }
    v = hexval(s[p++]);
    if (v < 0 || v > 8) return; /* CAN-FD lengths are not relevant here */
    f.dlc = (BYTE)v;
    memset(f.data, 0, 8);
    if (!f.rtr) {
        if (len < p + 2 * f.dlc) return;
        for (i = 0; i < f.dlc; i++) {
            int hi = hexval(s[p + 2 * i]), lo = hexval(s[p + 2 * i + 1]);
            if (hi < 0 || lo < 0) return;
            f.data[i] = (BYTE)((hi << 4) | lo);
        }
    }
    /* trailing characters (e.g. timestamp) are ignored */
    q_push(&f);
}

/* ------------------------------------------------------------------------ */
/* reader thread                                                             */
/* ------------------------------------------------------------------------ */

static DWORD WINAPI reader_thread(LPVOID arg)
{
    HANDLE port = (HANDLE)arg;
    OVERLAPPED ov, ovw;
    HANDLE evs[2], evw[2];
    char line[80];
    int linelen = 0;
    BYTE buf[512];

    memset(&ov, 0, sizeof(ov));
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    evs[0] = ov.hEvent;
    evs[1] = g_stopEvt;
    memset(&ovw, 0, sizeof(ovw));
    ovw.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    evw[0] = ovw.hEvent;
    evw[1] = g_stopEvt;

    for (;;) {
        DWORD got = 0, i, w, errs = 0, mask = 0, want;
        COMSTAT st;

        if (WaitForSingleObject(g_stopEvt, 0) == WAIT_OBJECT_0) goto stop;

        /* Portable pattern (real usbser.sys, 3rd party CDC drivers, Wine):
         * wait for EV_RXCHAR, then read exactly what is queued. */
        memset(&st, 0, sizeof(st));
        if (!ClearCommError(port, &errs, &st)) {
            logf("ClearCommError failed (%lu) -> adapter lost", GetLastError());
            break;
        }
        if (st.cbInQue == 0) {
            DWORD dummy;
            ResetEvent(ovw.hEvent);
            if (!WaitCommEvent(port, &mask, &ovw)) {
                if (GetLastError() != ERROR_IO_PENDING) {
                    logf("WaitCommEvent failed (%lu) -> adapter lost", GetLastError());
                    break;
                }
                /* short timeout bounds latency should an event be missed */
                w = WaitForMultipleObjects(2, evw, FALSE, 15);
                if (w != WAIT_OBJECT_0) {
                    CancelIo(port);
                    GetOverlappedResult(port, &ovw, &dummy, TRUE);
                    if (w == WAIT_OBJECT_0 + 1) goto stop;
                    continue;
                }
                GetOverlappedResult(port, &ovw, &dummy, FALSE);
                /* an aborted/failed wait is harmless (Wine aborts it on every
                 * write); a removed adapter is caught by ClearCommError. */
            }
            continue; /* re-check queue */
        }

        want = st.cbInQue < sizeof(buf) ? st.cbInQue : sizeof(buf);
        ResetEvent(ov.hEvent);
        if (!ReadFile(port, buf, want, &got, &ov)) {
            if (GetLastError() != ERROR_IO_PENDING) {
                logf("ReadFile failed (%lu) -> adapter lost", GetLastError());
                break;
            }
            w = WaitForMultipleObjects(2, evs, FALSE, INFINITE);
            if (w != WAIT_OBJECT_0) {
                CancelIo(port);
                GetOverlappedResult(port, &ov, &got, TRUE);
                goto stop;
            }
            if (!GetOverlappedResult(port, &ov, &got, FALSE)) {
                if (GetLastError() == ERROR_OPERATION_ABORTED) continue;
                logf("read completion failed (%lu) -> adapter lost", GetLastError());
                break;
            }
        }
        for (i = 0; i < got; i++) {
            char c = (char)buf[i];
            if (c == '\r' || c == '\n') {
                if (linelen) parse_line(line, linelen);
                linelen = 0;
            } else if (c == 7) { /* BELL = command error */
                if (g_log) logf("slcan: adapter reported error (BEL)");
                linelen = 0;
            } else if (linelen < (int)sizeof(line)) {
                line[linelen++] = c;
            } else {
                linelen = 0; /* garbage, resync on next CR */
            }
        }
    }
    InterlockedExchange(&g_portDead, 1);
    SetEvent(g_rxEvt);
stop:
    CloseHandle(ov.hEvent);
    CloseHandle(ovw.hEvent);
    return 0;
}

/* ------------------------------------------------------------------------ */
/* port management                                                           */
/* ------------------------------------------------------------------------ */

static int port_write(const char *s, int len)
{
    OVERLAPPED ov;
    DWORD wr = 0;
    int ok = 0;

    if (g_port == INVALID_HANDLE_VALUE || g_portDead) return 0;
    EnterCriticalSection(&g_txcs);
    memset(&ov, 0, sizeof(ov));
    ov.hEvent = g_txEvt;
    ResetEvent(g_txEvt);
    if (WriteFile(g_port, s, (DWORD)len, &wr, &ov)) {
        ok = (wr == (DWORD)len);
    } else if (GetLastError() == ERROR_IO_PENDING) {
        if (WaitForSingleObject(g_txEvt, 500) == WAIT_OBJECT_0) {
            ok = GetOverlappedResult(g_port, &ov, &wr, FALSE) && wr == (DWORD)len;
        } else {
            CancelIo(g_port); /* only cancels this thread's I/O */
            GetOverlappedResult(g_port, &ov, &wr, TRUE);
            ok = 0;
        }
    }
    LeaveCriticalSection(&g_txcs);
    if (!ok) logf("write of %d bytes failed (err %lu)", len, GetLastError());
    return ok;
}

static int port_cmd(const char *s)
{
    return port_write(s, lstrlenA(s));
}

static void port_close(void)
{
    if (g_thread) {
        SetEvent(g_stopEvt);
        WaitForSingleObject(g_thread, 2000);
        CloseHandle(g_thread);
        g_thread = NULL;
        ResetEvent(g_stopEvt);
    }
    if (g_port != INVALID_HANDLE_VALUE) {
        CloseHandle(g_port);
        g_port = INVALID_HANDLE_VALUE;
    }
    g_portDead = 0;
    q_clear();
}

static int port_open(void)
{
    char name[80], dev[96];
    HANDLE h;
    DCB dcb;
    COMMTIMEOUTS to;
    DWORD tid;

    if (g_port != INVALID_HANDLE_VALUE && !g_portDead) return 1;
    if (g_port != INVALID_HANDLE_VALUE) port_close();

    if (g_cfgPort[0] && !contains_ci(g_cfgPort, "auto")) {
        lstrcpynA(name, g_cfgPort, sizeof(name));
    } else if (!find_slcan_port(name, sizeof(name))) {
        return 0;
    }

    if (name[0] == '\\')
        lstrcpynA(dev, name, sizeof(dev));
    else
        wsprintfA(dev, "\\\\.\\%s", name);

    h = CreateFileA(dev, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING,
                    FILE_FLAG_OVERLAPPED, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        logf("cannot open %s (err %lu)", dev, GetLastError());
        return 0;
    }

    SetupComm(h, 65536, 4096);
    memset(&dcb, 0, sizeof(dcb));
    dcb.DCBlength = sizeof(dcb);
    GetCommState(h, &dcb);
    dcb.BaudRate = 115200; /* ignored by USB-CDC but must be valid */
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = 1;
    dcb.fParity = 0;
    dcb.fOutxCtsFlow = 0;
    dcb.fOutxDsrFlow = 0;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = RTS_CONTROL_ENABLE;
    dcb.fDsrSensitivity = 0;
    dcb.fOutX = 0;
    dcb.fInX = 0;
    dcb.fNull = 0;
    dcb.fAbortOnError = 0;
    SetCommState(h, &dcb);

    /* return as soon as at least one byte is there */
    to.ReadIntervalTimeout = MAXDWORD;
    to.ReadTotalTimeoutMultiplier = MAXDWORD;
    to.ReadTotalTimeoutConstant = 200;
    to.WriteTotalTimeoutMultiplier = 0;
    to.WriteTotalTimeoutConstant = 500;
    SetCommTimeouts(h, &to);
    SetCommMask(h, EV_RXCHAR);
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);

    {   /* never let the DLL be unmapped while the reader thread runs */
        HMODULE self;
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           (LPCSTR)&port_open, &self);
    }

    g_port = h;
    g_portDead = 0;
    q_clear();
    g_thread = CreateThread(NULL, 0, reader_thread, h, 0, &tid);
    if (!g_thread) {
        CloseHandle(h);
        g_port = INVALID_HANDLE_VALUE;
        return 0;
    }
    lstrcpynA(g_portInUse, name, sizeof(g_portInUse));
    logf("opened %s", dev);
    /* Ask for the firmware version: the reply proves the receive path works
     * ("adapter says: ..." in the log). */
    port_write("\r\r\rC\rV\r", 7);
    Sleep(50);
    return 1;
}

/* ------------------------------------------------------------------------ */
/* frame transmit                                                            */
/* ------------------------------------------------------------------------ */

static int send_frame(DWORD id, BYTE dlc, const BYTE *data)
{
    char s[40];
    int n = 0, i, ext = id > 0x7FF;

    if (dlc > 8) return 0;
    s[n++] = ext ? 'T' : 't';
    for (i = ext ? 7 : 2; i >= 0; i--) s[n++] = HEX[(id >> (4 * i)) & 0xF];
    s[n++] = (char)('0' + dlc);
    for (i = 0; i < dlc; i++) {
        BYTE b = data ? data[i] : 0;
        s[n++] = HEX[b >> 4];
        s[n++] = HEX[b & 0xF];
    }
    s[n++] = '\r';
    s[n] = 0;
    if (g_dropOwnTx) {
        EnterCriticalSection(&g_cs);
        remember_tx_id(id);
        LeaveCriticalSection(&g_cs);
    }
    if (g_log) logf("TX %s", s);
    return port_write(s, n);
}

static int alive(void)
{
    return g_port != INVALID_HANDLE_VALUE && !g_portDead;
}

static void slcan_attach(HINSTANCE hinst)
{
    DisableThreadLibraryCalls(hinst);
    InitializeCriticalSection(&g_cs);
    InitializeCriticalSection(&g_txcs);
    g_stopEvt = CreateEventA(NULL, TRUE, FALSE, NULL);
    g_rxEvt = CreateEventA(NULL, FALSE, FALSE, NULL);
    g_txEvt = CreateEventA(NULL, TRUE, FALSE, NULL);
}

/* at process exit: close the CAN channel so the adapter stops ACKing the bus */
static void slcan_detach(void)
{
    if (g_port != INVALID_HANDLE_VALUE && !g_portDead) {
        DWORD wr;
        OVERLAPPED ov;
        memset(&ov, 0, sizeof(ov));
        ov.hEvent = g_txEvt;
        if (!WriteFile(g_port, "C\r", 2, &wr, &ov) && GetLastError() == ERROR_IO_PENDING)
            WaitForSingleObject(g_txEvt, 200);
    }
}
