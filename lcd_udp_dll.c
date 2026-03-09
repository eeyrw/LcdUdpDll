/* lcd_udp_dll.c — LCD Smartie DLL, UDP version
 *
 * Architecture: state-snapshot + dirty-flag model.
 *
 * All DISPLAYDLL_* export functions update an in-memory snapshot of the LCD
 * state (gLcdState) and set dirty flags.  They return immediately; no UDP
 * send happens on the caller's thread.
 *
 * A background FrameSendThread polls every FRAME_SEND_INTERVAL_MS, snapshots
 * the state, and sends the full screen as a single CMD_LCD_FULLFRAME packet,
 * eliminating vertical tearing on the device.
 *
 * A separate HeartbeatThread handles connection monitoring (§12).
 *
 * Thread safety:
 *   g_sendLock   — protects UdpSendCommand (serialises UDP sends).
 *   gLcdState is written only by the host's single thread (LCD Smartie)
 *   and read by FrameSendThread.  No lock needed: worst case a frame
 *   contains partially-updated data, corrected 30ms later.
 */

#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include "udp.h"
#include "debug.h"


/* ---------------------------------------------------------------
 *  LCD Smartie type compat
 * --------------------------------------------------------------- */

typedef unsigned char  LCDS_BYTE;
typedef unsigned short LCDS_WORD;
typedef int            LCDS_BOOL;

#ifndef TRUE
#define TRUE 1
#endif
#ifndef FALSE
#define FALSE 0
#endif

#define DLL_EXPORT __declspec(dllexport)

/* ---------------------------------------------------------------
 *  DebugString implementation (OutputDebugString based)
 * --------------------------------------------------------------- */

#if defined(DEBUG_LEVEL_1_EN) || defined(DEBUG_LEVEL_2_EN)
void WINAPI DebugString(LPCSTR format, ...)
{
    va_list arglist;
    char buffer[1024];
    va_start(arglist, format);
    _vsnprintf(buffer, sizeof(buffer) - 2, format, arglist);
    buffer[sizeof(buffer) - 2] = '\0';
    va_end(arglist);
    strcat(buffer, "\n");
    OutputDebugString(buffer);
}
#endif

/* ---------------------------------------------------------------
 *  Module constants
 * --------------------------------------------------------------- */

static char s_DefaultParameters[] = "192.168.1.134:2400";
static char s_DriverName[]        = "LCD Smartie DLL UDP mingw";
static char s_Usage[]             = "IP address like: 192.168.1.134:2400";

/* 退化为看门狗轮询；正常更新由 dirty 事件驱动 */
#define FRAME_SEND_INTERVAL_MS  10000
/* debounce 窗口：等待 LCD Smartie 写完所有行再发帧 */
#define FRAME_DEBOUNCE_MS       5

/* ---------------------------------------------------------------
 *  Connection status
 * --------------------------------------------------------------- */

enum {
    CONN_DISCONNECTED = 0,
    CONN_CONNECTED    = 1
};

/* ---------------------------------------------------------------
 *  LCD state snapshot (lock-free; written by host thread, read by FrameSendThread)
 * --------------------------------------------------------------- */

#define MAX_LCD_ROWS 8
#define MAX_LCD_COLS 40
#define MAX_CUSTOM_CHARS 8

/* Dirty-flag bits */
#define DIRTY_SCREEN     0x01
#define DIRTY_CONTRAST   0x02
#define DIRTY_BACKLIGHT  0x04
#define DIRTY_BRIGHTNESS 0x08
#define DIRTY_CUSTOMCHAR 0x10
#define DIRTY_INIT       0x20
#define DIRTY_ALL        0x3F

typedef struct _LCD_STATE {
    /* Config */
    char     paramStr[512];
    int      sizeX;
    int      sizeY;

    /* Cursor (1-based, LCD Smartie convention) */
    int      cursorX;
    int      cursorY;

    /* Screen content */
    char     screenData[MAX_LCD_ROWS][MAX_LCD_COLS];

    /* Custom characters */
    char     customChar[MAX_CUSTOM_CHARS][8];
    uint8_t  customCharMask;  /* bitmask: which chars have been defined */

    /* Display settings */
    unsigned char contrast;
    unsigned char backlight;
    unsigned char brightness;

    /* Dirty flags — set by export functions, cleared by FrameSendThread */
    volatile LONG dirty;
} LCD_STATE;

static LCD_STATE gLcdState;

/* ---------------------------------------------------------------
 *  Module state
 * --------------------------------------------------------------- */

static char      result_str[80] = "";
static volatile int globalConnStatus = CONN_DISCONNECTED;
static int       IP_Array[4];
static uint32_t  u32_IP;
static uint32_t  portNum;

/* Lock */
static CRITICAL_SECTION g_sendLock;   /* protects UdpSendCommand */
static int              g_locksInit = 0;

/* Thread handles */
static HANDLE  g_hbThread      = NULL;
static HANDLE  g_frameThread   = NULL;
static HANDLE  g_stopEvent     = NULL;   /* signalled to request all threads exit */
static HANDLE  g_dirtyEvent    = NULL;   /* ← 新增：auto-reset，dirty 时 Set */
static int     g_threadsRunning = 0;

/* Heartbeat state */
static uint8_t  g_hbSeq = 0;
static DWORD    g_startTick = 0;

/* Forward declarations */
static int  InitLcdInternal(LCDS_BYTE size_x, LCDS_BYTE size_y,
                            char *startup_parameters, LCDS_BOOL *ok);
static int  RestoreLcdState(void);
static DWORD WINAPI HeartbeatThread(LPVOID param);
static DWORD WINAPI FrameSendThread(LPVOID param);

/* ---------------------------------------------------------------
 *  Thread-safe send helper
 * --------------------------------------------------------------- */

static int LockedSendCommand(uint8_t cmd, const uint8_t *payload,
                              uint16_t payloadLen, int ackReq)
{
    EnterCriticalSection(&g_sendLock);
    int ret = UdpSendCommand(cmd, payload, payloadLen, ackReq);
    LeaveCriticalSection(&g_sendLock);
    return ret;
}

/* ---------------------------------------------------------------
 *  Build and send CMD_LCD_FULLFRAME (§13)
 *
 *  Payload layout (v2 — lean):
 *    CONTRAST(1) + BACKLIGHT(1) + BRIGHTNESS(1) + CUSTOMCHAR_MASK(1)
 *    + [index(1)+font(8)]×N   (only when dirtyBits & DIRTY_CUSTOMCHAR)
 *    + screen_data(COL×ROW)
 *
 *  COL/ROW are NOT included — the device already knows dimensions
 *  from CMD_LCD_INIT.  Custom characters are only sent when the
 *  DIRTY_CUSTOMCHAR flag is set, so the device doesn't rebuild
 *  fonts on every frame.
 * --------------------------------------------------------------- */

/*
 * Build a CMD_LCD_FULLFRAME payload from the snapshot and send it.
 * Only includes custom character data when dirtyBits has DIRTY_CUSTOMCHAR.
 * Acquires g_sendLock internally.
 */
static int SendFullFrame(const LCD_STATE *snap, LONG dirtyBits)
{
    /* Max payload: 4 header + 8*(1+8) custom + 8*40 screen = 396 bytes.
     * Well under MAX_FRAG_PAYLOAD (1400). */
    uint8_t payload[512];
    uint16_t pos = 0;

    uint8_t col = (uint8_t)snap->sizeX;
    uint8_t row = (uint8_t)snap->sizeY;
    if (col > MAX_LCD_COLS) col = MAX_LCD_COLS;
    if (row > MAX_LCD_ROWS) row = MAX_LCD_ROWS;

    /* Fixed header: CONTRAST + BACKLIGHT + BRIGHTNESS + CUSTOMCHAR_MASK */
    payload[pos++] = snap->contrast;
    payload[pos++] = snap->backlight;
    payload[pos++] = snap->brightness;

    /* Only include custom characters when they actually changed */
    uint8_t ccMask = (dirtyBits & DIRTY_CUSTOMCHAR) ? snap->customCharMask : 0;
    payload[pos++] = ccMask;

    /* Custom characters: for each bit set in mask, append index(1) + font(8) */
    for (int i = 0; i < MAX_CUSTOM_CHARS; i++) {
        if (ccMask & (1 << i)) {
            payload[pos++] = (uint8_t)i;
            for (int j = 0; j < 8; j++)
                payload[pos++] = (uint8_t)snap->customChar[i][j];
        }
    }

    /* Screen data: COL × ROW bytes, row-major */
    for (int r = 0; r < row; r++) {
        for (int c = 0; c < col; c++) {
            payload[pos++] = (uint8_t)snap->screenData[r][c];
        }
    }

    d2printf("SendFullFrame: %dx%d, ccMask=0x%02X, payload=%d bytes",
             col, row, ccMask, pos);
    return LockedSendCommand(CMD_LCD_FULLFRAME, payload, pos, 0);
}

/* ---------------------------------------------------------------
 *  Heartbeat: send one PC heartbeat
 * --------------------------------------------------------------- */

/*
 * Build and send one CMD_HEARTBEAT (ROLE=PC).
 * Caller must hold g_sendLock.
 */
static void SendHeartbeat_Locked(void)
{
    uint16_t uptime = (uint16_t)((GetTickCount() - g_startTick) / 1000);
    uint8_t payload[HB_PAYLOAD_SIZE];
    payload[0] = HB_ROLE_PC;
    payload[1] = g_hbSeq++;          /* wraps at 255→0 */
    payload[2] = (uint8_t)(uptime & 0xFF);
    payload[3] = (uint8_t)(uptime >> 8);
    UdpSendCommand(CMD_HEARTBEAT, payload, HB_PAYLOAD_SIZE, 0);
}

/* ---------------------------------------------------------------
 *  Restore LCD state after reconnect (§12.6)
 * --------------------------------------------------------------- */

/*
 * Restore full LCD state after reconnection (§12.6).
 * Sends CMD_LCD_INIT + CMD_LCD_FULLFRAME with the current snapshot.
 *
 * The ECHO probe was removed: this function is only called after we
 * received a device heartbeat, which already proves the link is live.
 * Skipping ECHO saves one RTT (~200ms worst case) on reconnect.
 *
 * Caller must NOT hold any lock — this function acquires locks internally.
 */
static int RestoreLcdState(void)
{
    DWORD t0 = GetTickCount();
    d1printf("RestoreLcdState: begin");

    /* Step 1: take a snapshot of the current state */
    LCD_STATE snap;
    memcpy(&snap, &gLcdState, sizeof(LCD_STATE));

    /* Step 2: send CMD_LCD_INIT with ACK (device needs to know dimensions) */
    {
        uint8_t pl[2];
        pl[0] = (uint8_t)snap.sizeX;
        pl[1] = (uint8_t)snap.sizeY;
        if (!LockedSendCommand(CMD_LCD_INIT, pl, 2, 1)) {
            d1printf("RestoreLcdState: INIT failed (%lums)", (unsigned long)(GetTickCount() - t0));
            return 0;
        }
    }
    DWORD t1 = GetTickCount();

    /* Step 3: send full frame with ALL dirty bits so custom chars are included */
    if (!SendFullFrame(&snap, DIRTY_ALL)) {
        d1printf("RestoreLcdState: FULLFRAME failed (%lums)", (unsigned long)(GetTickCount() - t0));
        return 0;
    }

    d1printf("RestoreLcdState: complete (init=%lums, total=%lums)",
             (unsigned long)(t1 - t0),
             (unsigned long)(GetTickCount() - t0));
    return 1;
}

/* ---------------------------------------------------------------
 *  Frame send thread
 * --------------------------------------------------------------- */

static DWORD WINAPI FrameSendThread(LPVOID param)
{
    (void)param;
    d1printf("FrameSendThread started");

    /* 用于计算两次成功发送之间的间隔 */
    DWORD lastSendTick = 0;

    for (;;) {
        /* ── 等待 dirty 事件或 stop 信号（最长 watchdog 超时） ── */
        DWORD wr = WaitForSingleObject(g_dirtyEvent, FRAME_SEND_INTERVAL_MS);

        /* stop 信号：退出 */
        if (WaitForSingleObject(g_stopEvent, 0) == WAIT_OBJECT_0)
            break;

        /* watchdog 超时且确实无 dirty：继续等 */
        if (wr == WAIT_TIMEOUT) {
            LONG d = InterlockedCompareExchange(&gLcdState.dirty, 0, 0);
            if (d == 0) continue;
            /* 有残余 dirty（理论上不应发生）——fall through 发帧 */
        }

        /* Debounce：等 LCD Smartie 写完全部行
         * 实测写入 < 0.5ms，10ms 有 20x 余量 */
        Sleep(FRAME_DEBOUNCE_MS);

        /* Sleep 期间可能又来了新的 dirty（下一轮写入），
         * 把事件消费掉，避免立刻再触发一次 */
        WaitForSingleObject(g_dirtyEvent, 0);

        /* ── 检查连接 ── */
        if (globalConnStatus != CONN_CONNECTED || !UdpIsOpen()) continue;

        /* ── 原子读清 dirty，发帧 ── */
        LONG dirtyBits = InterlockedExchange(&gLcdState.dirty, 0);
        if (dirtyBits == 0) continue;

        LCD_STATE snap;
        memcpy(&snap, &gLcdState, sizeof(LCD_STATE));

        DWORD ft0 = GetTickCount();
        SendFullFrame(&snap, dirtyBits);
        DWORD ft1 = GetTickCount();

        d2printf("FrameSend: dirty=0x%02X, send=%lums",
                 (unsigned)dirtyBits, (unsigned long)(ft1 - ft0));

        if (lastSendTick != 0) {
            DWORD interval = ft0 - lastSendTick;
            d2printf("FrameSend interval since last send: %lums", (unsigned long)interval);
        }
        lastSendTick = ft0; /* 记录此次发送前的时间戳 */
    }

    d1printf("FrameSendThread exiting");
    return 0;
}

/* ---------------------------------------------------------------
 *  Heartbeat thread (§12.4 PC side)
 * --------------------------------------------------------------- */

/*
 * Heartbeat thread — runs for the lifetime of the DLL.
 *
 * Every HB_INTERVAL_MS:
 *   1. Send CMD_HEARTBEAT (ROLE=PC)  — briefly hold g_sendLock.
 *   2. Receive device heartbeat      — NO lock.
 *   3. Update connection state / trigger restore if needed.
 */
static DWORD WINAPI HeartbeatThread(LPVOID param)
{
    (void)param;
    int missCount = 0;

    while (WaitForSingleObject(g_stopEvent, HB_INTERVAL_MS) == WAIT_TIMEOUT) {
        DWORD cycleStart = GetTickCount();
        uint8_t  role;
        uint8_t  hbSeq;
        uint16_t devUptime;

        /* --- send our heartbeat (brief lock) --- */
        EnterCriticalSection(&g_sendLock);
        if (UdpIsOpen()) {
            SendHeartbeat_Locked();
            d2printf("HB sent: seq=%d, miss=%d", (int)(g_hbSeq - 1), missCount);
        }
        LeaveCriticalSection(&g_sendLock);

        /* --- receive device heartbeat WITHOUT holding any lock ---
         * UDP recvfrom() is safe to call concurrently with sendto()
         * on the same socket. */
        int gotHb = UdpRecvHeartbeat((uint16_t)(HB_INTERVAL_MS / 2),
                                     &role, &hbSeq, &devUptime);

        /* --- update state --- */
        if (gotHb && role == HB_ROLE_DEVICE) {
            d2printf("HB recv: dev seq=%d uptime=%ds", (int)hbSeq, (int)devUptime);
            int needRestore = (missCount > 0) ||
                              (globalConnStatus == CONN_DISCONNECTED);
            missCount = 0;

            if (needRestore) {
                d1printf("HB: restoring LCD state (miss or reconnect)");
                DWORD rt0 = GetTickCount();
                int ok = RestoreLcdState();
                DWORD rt1 = GetTickCount();
                if (ok) {
                    globalConnStatus = CONN_CONNECTED;
                    d1printf("HB: restore OK (%lums)", (unsigned long)(rt1 - rt0));
                } else {
                    d1printf("HB: restore FAILED (%lums), will retry next cycle",
                             (unsigned long)(rt1 - rt0));
                }
            } else {
                globalConnStatus = CONN_CONNECTED;
            }
        } else {
            missCount++;
            d2printf("HB: no device heartbeat, miss=%d/%d",
                     missCount, HB_MISS_MAX);
            if (missCount >= HB_MISS_MAX) {
                if (globalConnStatus == CONN_CONNECTED) {
                    d1printf("HB: declaring DISCONNECTED");
                }
                globalConnStatus = CONN_DISCONNECTED;
            }
        }
        d2printf("HB cycle: %lums", (unsigned long)(GetTickCount() - cycleStart));
    }

    d1printf("HeartbeatThread exiting");
    return 0;
}

/* ---------------------------------------------------------------
 *  Internal init
 * --------------------------------------------------------------- */

/*
 * Core init logic — opens UDP, sends CMD_LCD_INIT, marks dirty.
 * Does NOT start threads (caller's responsibility).
 */
static int InitLcdInternal(LCDS_BYTE size_x, LCDS_BYTE size_y,
                           char *startup_parameters, LCDS_BOOL *ok)
{
    *ok = FALSE;

    d1printf("InitLcdInternal: size_x=%d size_y=%d param=\"%s\"",
             (int)size_x, (int)size_y,
             startup_parameters ? startup_parameters : "(null)");

    if (startup_parameters == NULL) {
        strcpy(result_str, "NULL startup_parameters");
        d1printf("InitLcdInternal: NULL startup_parameters!");
        return -1;
    }

    /* Safe copy — guard against oversized parameter string */
    strncpy(gLcdState.paramStr, startup_parameters, sizeof(gLcdState.paramStr) - 1);
    gLcdState.paramStr[sizeof(gLcdState.paramStr) - 1] = '\0';

    sscanf(gLcdState.paramStr, "%d.%d.%d.%d:%u",
           &IP_Array[0], &IP_Array[1], &IP_Array[2], &IP_Array[3], &portNum);
    d1printf("InitLcdInternal: parsed IP=%d.%d.%d.%d port=%u",
             IP_Array[0], IP_Array[1], IP_Array[2], IP_Array[3], portNum);

    u32_IP = UdpMakeIP(IP_Array[0], IP_Array[1], IP_Array[2], IP_Array[3]);

    if (!UdpInit(u32_IP, (uint16_t)portNum)) {
        strcpy(result_str, "Fail to initialize UDP LCD device.");
        d1printf("Fail to initialize UDP LCD device.");
        return -1;
    }

    /* Clamp dimensions to valid range */
    if (size_x == 0 || size_x > MAX_LCD_COLS) {
        d1printf("InitLcdInternal: WARNING size_x=%d clamped to %d",
                 (int)size_x, (size_x == 0) ? 20 : MAX_LCD_COLS);
        size_x = (size_x == 0) ? 20 : MAX_LCD_COLS;
    }
    if (size_y == 0 || size_y > MAX_LCD_ROWS) {
        d1printf("InitLcdInternal: WARNING size_y=%d clamped to %d",
                 (int)size_y, (size_y == 0) ? 4 : MAX_LCD_ROWS);
        size_y = (size_y == 0) ? 4 : MAX_LCD_ROWS;
    }

    gLcdState.sizeX = size_x;
    gLcdState.sizeY = size_y;
    gLcdState.cursorX = 1;
    gLcdState.cursorY = 1;
    gLcdState.contrast = 0;
    gLcdState.backlight = 1;
    gLcdState.brightness = 0;
    gLcdState.customCharMask = 0;
    memset(gLcdState.screenData, ' ', sizeof(gLcdState.screenData));
    memset(gLcdState.customChar, 0, sizeof(gLcdState.customChar));
    InterlockedExchange(&gLcdState.dirty, DIRTY_ALL);

    /* Send initial INIT command so the device knows dimensions immediately */
    uint8_t payload[2];
    payload[0] = (uint8_t)size_x;
    payload[1] = (uint8_t)size_y;
    UdpSendCommand(CMD_LCD_INIT, payload, 2, 0);

    globalConnStatus = CONN_CONNECTED;
    *ok = TRUE;
    result_str[0] = '\0';
    d1printf("InitLcdInternal OK: x=%d y=%d", size_x, size_y);
    return 1;
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_Init
 * --------------------------------------------------------------- */

DLL_EXPORT char *
DISPLAYDLL_Init(LCDS_BYTE size_x, LCDS_BYTE size_y,
                char *startup_parameters, LCDS_BOOL *ok)
{
    DWORD t0 = GetTickCount();
    d1printf(">>> DISPLAYDLL_Init: size_x=%d size_y=%d param=%p ok=%p",
             (int)size_x, (int)size_y,
             (void*)startup_parameters, (void*)ok);

    /* Guard against NULL/invalid ok pointer */
    LCDS_BOOL dummyOk;
    if (ok == NULL || IsBadWritePtr(ok, sizeof(LCDS_BOOL))) {
        d1printf("DISPLAYDLL_Init: WARNING ok=%p invalid, using dummy", (void*)ok);
        ok = &dummyOk;
    }

    /* Guard against invalid startup_parameters pointer */
    if (startup_parameters != NULL && IsBadReadPtr(startup_parameters, 1)) {
        d1printf("!!! DISPLAYDLL_Init: INVALID startup_parameters pointer %p",
                 (void*)startup_parameters);
        *ok = FALSE;
        strcpy(result_str, "Invalid startup_parameters pointer");
        return result_str;
    }

    /* Initialise lock once */
    if (!g_locksInit) {
        InitializeCriticalSection(&g_sendLock);
        g_locksInit = 1;
        g_startTick = GetTickCount();
    }

    DWORD t1 = GetTickCount();
    EnterCriticalSection(&g_sendLock);
    DWORD t2 = GetTickCount();
    InitLcdInternal(size_x, size_y, startup_parameters, ok);
    LeaveCriticalSection(&g_sendLock);
    DWORD t3 = GetTickCount();

    d1printf("DISPLAYDLL_Init timing: lock_wait=%lums, init=%lums",
             (unsigned long)(t2 - t1), (unsigned long)(t3 - t2));

    /* Start threads (once) */
    if (!g_threadsRunning) {
        g_stopEvent  = CreateEvent(NULL, TRUE,  FALSE, NULL);  /* manual-reset */
        g_dirtyEvent = CreateEvent(NULL, FALSE, FALSE, NULL);  /* ← 新增：auto-reset */

        if (g_stopEvent && g_dirtyEvent) {
            g_hbThread = CreateThread(NULL, 0, HeartbeatThread, NULL, 0, NULL);
            g_frameThread = CreateThread(NULL, 0, FrameSendThread, NULL, 0, NULL);
            if (g_hbThread && g_frameThread) {
                g_threadsRunning = 1;
                d1printf("Heartbeat + FrameSend threads started");
            }
        }
    }

    d1printf("DISPLAYDLL_Init total: %lums", (unsigned long)(GetTickCount() - t0));
    return result_str;
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_DriverName / Usage / DefaultParameters
 * --------------------------------------------------------------- */

DLL_EXPORT char * DISPLAYDLL_DriverName(void)
{
    return s_DriverName;
}

DLL_EXPORT char * DISPLAYDLL_Usage(void)
{
    return s_Usage;
}

DLL_EXPORT char * DISPLAYDLL_DefaultParameters(void)
{
    return s_DefaultParameters;
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_SetPosition — snapshot only
 * --------------------------------------------------------------- */

DLL_EXPORT void
DISPLAYDLL_SetPosition(LCDS_BYTE x, LCDS_BYTE y)
{
    d2printf("SetPosition: x=%d y=%d", (int)x, (int)y);

    if (x < 1 || x > MAX_LCD_COLS || y < 1 || y > MAX_LCD_ROWS) {
        d1printf("!!! SetPosition: OUT OF RANGE x=%d y=%d, clamping",
                 (int)x, (int)y);
    }

    if (x < 1) x = 1;
    if (y < 1) y = 1;
    if (x > MAX_LCD_COLS) x = (LCDS_BYTE)MAX_LCD_COLS;
    if (y > MAX_LCD_ROWS) y = (LCDS_BYTE)MAX_LCD_ROWS;

    gLcdState.cursorX = x;
    gLcdState.cursorY = y;
    d2printf("SetPosition: done, cursor now (%d,%d)", (int)x, (int)y);
    /* No dirty flag — cursor position is implicit in Write calls. */
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_Write — snapshot only
 * --------------------------------------------------------------- */

DLL_EXPORT void
DISPLAYDLL_Write(char *str)
{
    d2printf(">>> Write enter: str=%p", (void*)str);
    /* Guard against truly bad pointers (catch crashes before they happen) */
    if (str == NULL) {
        d1printf("!!! Write: NULL str pointer");
        return;
    }
    if (IsBadReadPtr(str, 1)) {
        d1printf("!!! Write: INVALID str pointer %p", (void*)str);
        return;
    }
    if (*str == '\0') {
        d2printf("    Write: empty string, skip");
        return;
    }

    d2printf(">>> Write: str=%p \"%.*s\"", (void*)str, 60, str);

    int sizeX = gLcdState.sizeX;
    int row   = gLcdState.cursorY - 1;
    int col   = gLcdState.cursorX - 1;

    d2printf("    Write: sizeX=%d cursor=(%d,%d) row=%d col=%d",
             sizeX, gLcdState.cursorX, gLcdState.cursorY, row, col);

    if (sizeX <= 0 || sizeX > MAX_LCD_COLS) {
        d1printf("!!! Write: BAD sizeX=%d, skipping", sizeX);
        return;
    }
    if (row < 0 || row >= MAX_LCD_ROWS) {
        d1printf("!!! Write: BAD row=%d (cursorY=%d), skipping",
                 row, gLcdState.cursorY);
        return;
    }
    if (col < 0 || col >= MAX_LCD_COLS) {
        d1printf("!!! Write: BAD col=%d (cursorX=%d), skipping",
                 col, gLcdState.cursorX);
        return;
    }

    /* Write up to sizeX characters starting from col */
    int maxWrite = MAX_LCD_COLS - col;  /* remaining columns in this row */
    if (sizeX < maxWrite) maxWrite = sizeX;

    for (int i = 0; i < maxWrite && *str != '\0'; i++) {
        unsigned char ch = (unsigned char)*str;
        /* Reverse-map CustomCharIndex encoding: 128-135 → 0-7.
         * LCD Smartie encodes custom chars using the values we returned
         * from DISPLAYDLL_CustomCharIndex (128+N).  We decode them back
         * to the original 0-7 indices for the protocol layer. */
        if (ch >= 128 && ch <= 135)
            ch = ch - 128;
        gLcdState.screenData[row][col + i] = (char)ch;
        str++;
    }

    InterlockedOr(&gLcdState.dirty, DIRTY_SCREEN);
    SetEvent(g_dirtyEvent); 
    d2printf("<<< Write done: row=%d col=%d maxWrite=%d", row, col, maxWrite);
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_SetBrightness / SetBacklight / SetContrast — snapshot only
 * --------------------------------------------------------------- */

DLL_EXPORT void
DISPLAYDLL_SetBrightness(LCDS_BYTE brightness)
{
    d2printf("SetBrightness: %d", (int)brightness);
    gLcdState.brightness = brightness;
    InterlockedOr(&gLcdState.dirty, DIRTY_BRIGHTNESS);
    SetEvent(g_dirtyEvent); 
}

DLL_EXPORT void
DISPLAYDLL_SetBacklight(LCDS_BOOL light_on)
{
    d2printf("SetBacklight: %d", (int)light_on);
    gLcdState.backlight = (unsigned char)light_on;
    InterlockedOr(&gLcdState.dirty, DIRTY_BACKLIGHT);
    SetEvent(g_dirtyEvent); 
}

DLL_EXPORT void
DISPLAYDLL_SetContrast(LCDS_BYTE contrast)
{
    d2printf("SetContrast: %d", (int)contrast);
    gLcdState.contrast = contrast;
    InterlockedOr(&gLcdState.dirty, DIRTY_CONTRAST);
    SetEvent(g_dirtyEvent); 
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_CustomChar / CustomCharIndex — snapshot only
 * --------------------------------------------------------------- */

DLL_EXPORT void
DISPLAYDLL_CustomChar(LCDS_BYTE chr, LCDS_BYTE *data)
{
    d2printf(">>> CustomChar: chr=%d data=%p", (int)chr, (void*)data);

    if (data == NULL) {
        d1printf("!!! CustomChar: NULL data pointer, chr=%d, skipping", (int)chr);
        return;
    }
    if (IsBadReadPtr(data, 8)) {
        d1printf("!!! CustomChar: INVALID data pointer %p, chr=%d, skipping",
                 (void*)data, (int)chr);
        return;
    }

    uint8_t idx = chr - 1;
    if (idx >= MAX_CUSTOM_CHARS) {
        d1printf("!!! CustomChar: BAD idx=%d (chr=%d), skipping",
                 (int)idx, (int)chr);
        return;
    }

    for (int i = 0; i < 8; i++)
        gLcdState.customChar[idx][i] = (char)data[i];
    gLcdState.customCharMask |= (uint8_t)(1 << idx);
    InterlockedOr(&gLcdState.dirty, DIRTY_CUSTOMCHAR);
    SetEvent(g_dirtyEvent); 
    d2printf("<<< CustomChar done: idx=%d mask=0x%02X", (int)idx, gLcdState.customCharMask);
}

DLL_EXPORT LCDS_BYTE
DISPLAYDLL_CustomCharIndex(LCDS_BYTE index)
{
    /*
     * LCD Smartie calls this with index = 1..8 during init.
     * The return value is used to encode custom characters 0-7 in the
     * string passed to DISPLAYDLL_Write.  The value MUST NOT be 0 (NUL)
     * because LCD Smartie passes the string as a C null-terminated string;
     * a 0 byte would either truncate the string or trigger an exception
     * ("There was an attempt to pass a null character to the display").
     *
     * We map custom chars 0-7 to byte values 128-135 (high ASCII,
     * unlikely to collide with printable characters).
     *
     * LCD Smartie's Write() will replace byte values 0-7 in its internal
     * string with these mapped values before calling DISPLAYDLL_Write.
     * Our DISPLAYDLL_Write must then reverse-map 128-135 back to 0-7
     * when writing to gLcdState.screenData.
     */
    LCDS_BYTE mapped;
    if (index >= 1 && index <= 8)
        mapped = (LCDS_BYTE)(128 + (index - 1));  /* 1→128, 2→129, ... 8→135 */
    else
        mapped = index;  /* shouldn't happen, pass through */

    d2printf("CustomCharIndex: index=%d -> %d", (int)index, (int)mapped);
    return mapped;
}

/* ---------------------------------------------------------------
 *  DISPLAYDLL_Done
 * --------------------------------------------------------------- */

DLL_EXPORT void
DISPLAYDLL_Done(void)
{
    DWORD t0 = GetTickCount();
    d1printf("DISPLAYDLL_Done");

    /* 1. Stop all threads */
    if (g_threadsRunning && g_stopEvent) {
        SetEvent(g_stopEvent);
        if (g_hbThread) {
            WaitForSingleObject(g_hbThread, 5000);
            CloseHandle(g_hbThread);
            g_hbThread = NULL;
        }
        if (g_frameThread) {
            WaitForSingleObject(g_frameThread, 5000);
            CloseHandle(g_frameThread);
            g_frameThread = NULL;
        }
        CloseHandle(g_stopEvent);
        g_stopEvent = NULL;
        if (g_dirtyEvent) {
            CloseHandle(g_dirtyEvent);   /* ← 新增 */
            g_dirtyEvent = NULL;
        }
        g_threadsRunning = 0;
        d1printf("Threads stopped (%lums)", (unsigned long)(GetTickCount() - t0));
    }

    /* 2. Send de-init (fire-and-forget: device may already be gone,
     *    and waiting for ACK would block LCD Smartie shutdown). */
    DWORD t1 = GetTickCount();
    EnterCriticalSection(&g_sendLock);
    UdpSendCommand(CMD_LCD_DE_INIT, NULL, 0, 0);
    UdpClose();
    globalConnStatus = CONN_DISCONNECTED;
    LeaveCriticalSection(&g_sendLock);

    d1printf("DISPLAYDLL_Done total: %lums (de-init+close=%lums)",
             (unsigned long)(GetTickCount() - t0),
             (unsigned long)(GetTickCount() - t1));


}

/* ---------------------------------------------------------------
 *  Stubs
 * --------------------------------------------------------------- */

DLL_EXPORT LCDS_WORD DISPLAYDLL_ReadKey(void) { return 0; }
DLL_EXPORT void DISPLAYDLL_PowerResume(void) {}
DLL_EXPORT void DISPLAYDLL_SetGPO(LCDS_BYTE gpo, LCDS_BOOL on)
{ (void)gpo; (void)on; }
DLL_EXPORT void DISPLAYDLL_SetFan(LCDS_BYTE t1, LCDS_BYTE t2)
{ (void)t1; (void)t2; }

/* ---------------------------------------------------------------
 *  DllMain
 * --------------------------------------------------------------- */

BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved)
{
    (void)hinstDLL; (void)lpvReserved;

    switch (fdwReason) {
    case DLL_PROCESS_ATTACH:
        d1printf("DLL_PROCESS_ATTACH");
        break;
    case DLL_PROCESS_DETACH:
        d1printf("DLL_PROCESS_DETACH");
        /* Safety: if host didn't call Done, clean up */
        if (g_threadsRunning) {
            DISPLAYDLL_Done();
        }
        if (g_locksInit) {
            DeleteCriticalSection(&g_sendLock);
            g_locksInit = 0;
        }
        break;
    case DLL_THREAD_ATTACH:  break;
    case DLL_THREAD_DETACH:  break;
    }
    return TRUE;
}
