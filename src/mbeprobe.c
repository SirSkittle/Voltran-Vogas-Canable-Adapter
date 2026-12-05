/* mbeprobe.exe - read-only test of the Voltran Vogas MBE ECU protocol over a CANable (slcan).
 *
 * Protocol (decoded from ECU firmware 980x0722/0791/0793, see docs/MBE_PROTOCOL.md):
 *   500 kbit/s, 29-bit IDs. Master ECU: PC->ECU 0x0CBE1101, ECU->PC 0x0CBE0111.
 *                           Slave ECU:  PC->ECU 0x0CBE1201, ECU->PC 0x0CBE0112.
 *   ISO-TP style framing without flow control. Message byte 0 = service.
 *
 * SAFETY: only a fixed list of read-only requests is ever sent. There is no way
 * to send anything else from this tool. Services 2 (flash write), 3 (erase) and
 * the actuator / erase sub-commands of service 4 are never used.
 *
 * usage: mbeprobe.exe [COMx]
 */
#include "slcan.c"

static HANDLE g_out;

static void console_hook(const char *line, int len)
{
    DWORD wr;
    WriteFile(g_out, line, (DWORD)len, &wr, NULL);
}

struct req {
    const char *what;
    BYTE len;
    BYTE data[7];
};

/* every request is a single frame (<= 7 bytes) */
static const struct req REQS[] = {
    {"info 005E (4 bytes from 00:0520)",            3, {0x04, 0x00, 0x5E}},
    {"info 000E (3 bytes from F716)",               3, {0x04, 0x00, 0x0E}},
    {"info 000D (9 bytes from F6EE)",               3, {0x04, 0x00, 0x0D}},
    {"read ID 00:C000 x8 (expect A3 = locked)",     7, {0x01, 0x00, 0x08, 0x00, 0x00, 0xC0, 0x00}},
    {"unlock 001E key 'ATA' (expect 84)",           7, {0x04, 0x00, 0x1E, 0x01, 0x41, 0x54, 0x41}},
    {"read ID 00:C000 x8 (expect #980Axxx)",        7, {0x01, 0x00, 0x08, 0x00, 0x00, 0xC0, 0x00}},
    {"read key area 00:BFC8 x4",                    7, {0x01, 0x00, 0x04, 0x00, 0x00, 0xBF, 0xC8}},
};

static void hexdump(const char *pfx, const BYTE *d, int n)
{
    char line[400];
    int i, p = 0;
    for (i = 0; i < n && p < 360; i++) p += wsprintfA(line + p, "%02X ", d[i]);
    line[p] = 0;
    p = lstrlenA(line);
    line[p++] = ' '; line[p++] = '"';
    for (i = 0; i < n && p < 395; i++) line[p++] = (d[i] >= 32 && d[i] < 127) ? (char)d[i] : '.';
    line[p++] = '"'; line[p] = 0;
    logf("%s%s", pfx, line);
}

/* Send one request and reassemble the reply. Returns reply length, 0 = none. */
static int transact(DWORD txid, DWORD rxid, const struct req *r, BYTE *out, int outmax)
{
    BYTE f8[8];
    frame_t f;
    DWORD start;
    int want = -1, got = 0, i;

    memset(f8, 0, 8);
    f8[0] = r->len; /* single frame: 0x0L */
    for (i = 0; i < r->len; i++) f8[1 + i] = r->data[i];
    q_clear();
    send_frame(txid, 8, f8);
    start = GetTickCount();
    while (GetTickCount() - start < 400 && !g_portDead) {
        if (!q_pop(&f)) { WaitForSingleObject(g_rxEvt, 20); continue; }
        if (!f.ext || f.id != rxid) continue;
        hexdump("    frame: ", f.data, f.dlc);
        switch (f.data[0] >> 4) {
        case 0: /* single frame */
            want = f.data[0] & 15;
            for (i = 0; i < want && i < 7 && got < outmax; i++) out[got++] = f.data[1 + i];
            return got;
        case 1: /* first frame */
            want = f.data[1];
            got = 0;
            for (i = 0; i < 6 && got < outmax; i++) out[got++] = f.data[2 + i];
            break;
        case 2: /* consecutive frame */
            for (i = 0; i < 7 && got < outmax && got < want; i++) out[got++] = f.data[1 + i];
            if (want >= 0 && got >= want) return got;
            break;
        default:
            break;
        }
    }
    return got;
}

void __cdecl mainCRTStartup(void)
{
    char *cl = GetCommandLineA(), *arg;
    char path[MAX_PATH];
    DWORD n, i;
    int node, k, any = 0;

    g_out = GetStdHandle(STD_OUTPUT_HANDLE);
    slcan_attach(GetModuleHandleA(NULL));
    n = GetModuleFileNameA(NULL, path, MAX_PATH - 16);
    for (i = n; i > 0 && path[i - 1] != '\\' && path[i - 1] != '/'; i--) {}
    path[i] = 0;
    lstrcatA(path, "mbeprobe.txt");
    lstrcpyA(g_logPath, path);
    g_log = 1;
    g_logHook = console_hook;
    g_dropOwnTx = 0;

    if (*cl == '"') { cl++; while (*cl && *cl != '"') cl++; if (*cl) cl++; }
    else while (*cl && *cl != ' ') cl++;
    while (*cl == ' ') cl++;
    arg = cl;
    while (*cl && *cl != ' ') cl++;
    *cl = 0;
    lstrcpynA(g_cfgPort, *arg ? arg : "auto", sizeof(g_cfgPort));

    logf("mbeprobe start (read-only), port=%s", g_cfgPort);
    if (!port_open()) {
        logf("RESULT: no CANable found. Close other programs or pass the port: mbeprobe.exe COM3");
        goto done;
    }
    port_cmd("C\rS6\rO\r"); /* 500 kbit/s */
    Sleep(50);

    for (node = 1; node <= 2; node++) {
        DWORD txid = 0x0CBE1001 + ((DWORD)node << 8), rxid = 0x0CBE0110 + (DWORD)node;
        logf("=== %s ECU: TX %08lX  RX %08lX ===", node == 1 ? "master" : "slave", txid, rxid);
        for (k = 0; k < (int)(sizeof(REQS) / sizeof(REQS[0])); k++) {
            BYTE rep[256];
            int len;
            logf("-> %s", REQS[k].what);
            hexdump("   request: ", REQS[k].data, REQS[k].len);
            len = transact(txid, rxid, &REQS[k], rep, sizeof(rep));
            if (len > 0) { hexdump("   REPLY:   ", rep, len); any = 1; }
            else logf("   (no reply)");
            Sleep(30);
        }
    }
    port_cmd("C\r");
    logf(any ? "RESULT: the ECU answered - please send mbeprobe.txt"
             : "RESULT: no replies (check that the CAN bus was at 500 kbit/s with the ECU powered)");
done:
    {
        static const char msg[] = "\r\nPress Enter to close...";
        char b[4];
        DWORD wr;
        WriteFile(g_out, msg, sizeof(msg) - 1, &wr, NULL);
        ReadFile(GetStdHandle(STD_INPUT_HANDLE), b, 1, &wr, NULL);
    }
    ExitProcess(0);
}
