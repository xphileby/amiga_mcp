// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Chris Collins <chris@hitorro.com>

/*
 * main.c - AmigaBridge daemon
 *
 * Central daemon that manages serial communication to host,
 * IPC with client applications, and provides a status window.
 *
 * Uses async serial I/O with signal-based Wait() loop.
 */

#include <exec/types.h>
#include <exec/memory.h>
#include <exec/execbase.h>
#include <devices/timer.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <proto/icon.h>
#include <proto/wb.h>
#include <workbench/workbench.h>
#include <workbench/startup.h>
#include <intuition/intuition.h>
#include <graphics/gfxbase.h>
#include <graphics/text.h>

#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#include "bridge_internal.h"

/* Late transport open: re-try every N timer ticks (200 ms each) = 5 s */
#define TRANSPORT_RETRY_TICKS 25

#ifndef __PPC__
extern struct ExecBase *SysBase;
struct IntuitionBase *IntuitionBase = NULL;
struct GfxBase *GfxBase = NULL;
struct Library *IconBase = NULL;
struct Library *WorkbenchBase = NULL;
#endif

/* Layout metrics derived at runtime from the inherited screen font. */
static int g_line_h   = 12;   /* per-line cell height (font height + leading) */
static int g_baseline = 8;    /* font baseline offset within the cell */
static int g_top      = 2;    /* top margin inside the GZZ area */

/* Last protocol command received from the host (for the status window). */
char g_last_cmd[80] = "";

/* ─── Wedge diagnostics ──────────────────────────────────────────────────
 *
 * The main loop sets a phase name each time it enters a distinct section.
 * A counter increments so we can tell "loop is progressing" vs "loop is
 * frozen inside the current phase".
 *
 * Also mirrored to SYS:BridgeLogs/live.log (truncate+write each tick) so
 * we can `ssh chris@amiga.local cat` it after a wedge — no bridge protocol
 * required. The file open/close per tick is intentional: on any freeze
 * the last successful Close is on disk and readable.
 */
static char       g_phase[32]     = "boot";
static ULONG      g_phase_counter = 0;

static void phase_set(const char *name)
{
    int i;
    for (i = 0; name[i] && i < (int)sizeof(g_phase) - 1; i++) g_phase[i] = name[i];
    g_phase[i] = '\0';
    g_phase_counter++;
}

/* Refresh the on-screen phase display every timer tick so a live viewer
 * (or a screenshot at wedge time) sees the current phase + counter. We
 * do NOT do file I/O here — Amiberry's DOS emulation wedges on the
 * repeated open/write/close pattern.  */
static void phase_log_tick(void)
{
    g_ui_dirty = TRUE;
}

/* UI state - global, accessed by other modules */
char g_ui_logs[UI_MAX_LOG_LINES][UI_MAX_LOG_LEN];
int g_ui_log_head = 0;
BOOL g_ui_dirty = TRUE;
BOOL g_serial_connected = FALSE;
BOOL g_host_connected = FALSE;

/* Serial line buffer */
static char line_buf[BRIDGE_MAX_LINE];
static int line_pos = 0;

/* Heartbeat timer */
static ULONG hb_tick = 0;
static ULONG hb_counter = 0;
#define HB_INTERVAL 250  /* ~5 seconds at 50Hz timer */

/* Window */
static struct Window *win = NULL;
static WORD g_win_x = 10, g_win_y = 20;     /* remembered across iconify */
static char g_title[96] = BRIDGE_VERSION_STR;

/* Iconify: title-bar gadget + Workbench AppIcon (start iconified) */
#define GID_ICONIFY 1
#ifdef __PPC__
#define ICONIFY_AVAILABLE 0   /* untested on OS4: keep the plain window there */
#else
#define ICONIFY_AVAILABLE (WorkbenchBase != NULL)
#endif
static struct Gadget g_icon_gad;
static struct MsgPort   *g_app_port = NULL;
static struct AppIcon   *g_app_icon = NULL;
static struct DiskObject *g_app_dobj = NULL;

/* Timer for periodic wake-up (snoop drain, heartbeat) */
static struct MsgPort *timerPort = NULL;
static struct timerequest *timerReq = NULL;
static BOOL timerOpen = FALSE;
static ULONG timerSig = 0;

/* Window dimensions */
#define WIN_WIDTH  330
#define WIN_HEIGHT 210   /* room for Cmd + Phase lines below the log */
#define WIN_LEFT   10
#define WIN_TOP    20

/* Text line positions (in GimmeZeroZero inner area) */
#define TEXT_LEFT    6
#define TEXT_TOP     10
#define TEXT_LINEH   12

static void open_libs(void)
{
    IntuitionBase = (struct IntuitionBase *)OpenLibrary(
        (CONST_STRPTR)"intuition.library", 36);
    GfxBase = (struct GfxBase *)OpenLibrary(
        (CONST_STRPTR)"graphics.library", 36);
#ifndef __PPC__
    /* optional: without them the bridge just never iconifies */
    IconBase = OpenLibrary((CONST_STRPTR)"icon.library", 36);
    WorkbenchBase = OpenLibrary((CONST_STRPTR)"workbench.library", 36);
#endif
}

static void close_libs(void)
{
#ifndef __PPC__
    if (WorkbenchBase) { CloseLibrary(WorkbenchBase); WorkbenchBase = NULL; }
    if (IconBase)      { CloseLibrary(IconBase);      IconBase = NULL; }
#endif
    if (GfxBase) {
        CloseLibrary((struct Library *)GfxBase);
        GfxBase = NULL;
    }
    if (IntuitionBase) {
        CloseLibrary((struct Library *)IntuitionBase);
        IntuitionBase = NULL;
    }
}

/* Lines shown: 3 status (Serial/Host/Clients) + log lines + 1 (Msgs). */
#define UI_NUM_LINES (3 + UI_MAX_LOG_LINES + 2)  /* status + logs + Msgs + Cmd */

/* Title-bar iconify button, placed just left of the depth gadget and sized
 * like it so it fits whatever system-gadget theme is active. The glyph (a
 * large box with a small filled box at its bottom left) is drawn with
 * Border line lists in JAM1, so the title bar shows through like it does
 * behind the system gadgets; pens come from the screen's DrawInfo. */
#define ICON_MAX_ROWS 32
static struct Border g_bd_outer, g_bd_fill, g_bd_small;
static WORD g_xy_outer[10], g_xy_small[10], g_xy_fill[ICON_MAX_ROWS * 4];

static void box_xy(WORD *xy, int l, int t, int r, int b)
{
    xy[0] = l; xy[1] = t;  xy[2] = r; xy[3] = t;  xy[4] = r; xy[5] = b;
    xy[6] = l; xy[7] = b;  xy[8] = l; xy[9] = t;
}

static void add_iconify_gadget(struct Window *w)
{
    struct Gadget *g, *depth = NULL;
    struct DrawInfo *dri;
    UBYTE shadow = 1, shine = 2;
    int gw, gh, l, r, t, b, sr, st, y, n;

    if (!ICONIFY_AVAILABLE) return;               /* nowhere to iconify to */
    for (g = w->FirstGadget; g; g = g->NextGadget)
        if ((g->GadgetType & 0x00F0) == GTYP_WDEPTH) depth = g;
    gh = depth ? depth->Height : w->BorderTop;
    gw = depth ? depth->Width  : w->BorderTop + 4;
    if ((dri = GetScreenDrawInfo(w->WScreen)) != NULL) {
        shadow = (UBYTE)dri->dri_Pens[SHADOWPEN];
        shine  = (UBYTE)dri->dri_Pens[SHINEPEN];
        FreeScreenDrawInfo(w->WScreen, dri);
    }

    l = gw / 5;  r = gw - gw / 5 - 1;  t = gh / 5;  b = gh - gh / 5 - 1;
    sr = l + (r - l) / 2;  st = b - (b - t) / 2;  /* small box: bottom left */
    if (b - st + 1 > ICON_MAX_ROWS) st = b - ICON_MAX_ROWS + 1;

    box_xy(g_xy_outer, l, t, r, b);
    box_xy(g_xy_small, l, st, sr, b);
    for (n = 0, y = st; y <= b; y++, n++) {       /* fill: one line per row */
        g_xy_fill[n * 4 + 0] = l;  g_xy_fill[n * 4 + 1] = y;
        g_xy_fill[n * 4 + 2] = sr; g_xy_fill[n * 4 + 3] = y;
    }
    memset(&g_bd_outer, 0, sizeof(g_bd_outer));
    memset(&g_bd_fill, 0, sizeof(g_bd_fill));
    memset(&g_bd_small, 0, sizeof(g_bd_small));
    g_bd_outer.FrontPen = shadow; g_bd_outer.DrawMode = JAM1;
    g_bd_outer.Count = 5;  g_bd_outer.XY = g_xy_outer;  g_bd_outer.NextBorder = &g_bd_fill;
    g_bd_fill.FrontPen = shine;   g_bd_fill.DrawMode = JAM1;
    g_bd_fill.Count = n * 2; g_bd_fill.XY = g_xy_fill;  g_bd_fill.NextBorder = &g_bd_small;
    g_bd_small.FrontPen = shadow; g_bd_small.DrawMode = JAM1;
    g_bd_small.Count = 5;  g_bd_small.XY = g_xy_small;

    memset(&g_icon_gad, 0, sizeof(g_icon_gad));
    g_icon_gad.LeftEdge = depth ? depth->LeftEdge - gw + 1 : -(2 * gw);
    g_icon_gad.TopEdge = 0;
    g_icon_gad.Width = gw;  g_icon_gad.Height = gh;
    g_icon_gad.Flags = GFLG_RELRIGHT | GFLG_GADGHCOMP;   /* GadgetRender = Border */
    g_icon_gad.Activation = GACT_RELVERIFY | GACT_TOPBORDER;
    g_icon_gad.GadgetType = GTYP_BOOLGADGET | GTYP_GZZGADGET;   /* border layer of a GZZ window */
    g_icon_gad.GadgetRender = &g_bd_outer;
    g_icon_gad.GadgetID = GID_ICONIFY;
    AddGList(w, &g_icon_gad, 0, 1, NULL);
    RefreshGList(&g_icon_gad, w, NULL, 1);
}

static void set_title(const char *t)
{
    strncpy(g_title, t, sizeof(g_title) - 1);
    g_title[sizeof(g_title) - 1] = '\0';
    if (win) SetWindowTitles(win, (STRPTR)g_title, (STRPTR)~0);
}

static struct Window *open_window(void);

/* Close the window and put an AppIcon on the Workbench (or the Opus desktop,
 * which patches workbench.library). FALSE = could not iconify (no Workbench
 * yet, no icon): the caller keeps or opens the window, so the bridge is never
 * invisible. */
static BOOL iconify(void)
{
    if (!ICONIFY_AVAILABLE || g_app_icon) return g_app_icon != NULL;
    if (!g_app_port && !(g_app_port = CreateMsgPort())) return FALSE;
    if (!g_app_dobj && IconBase) {
        g_app_dobj = GetDiskObject((STRPTR)"PROGDIR:amiga-bridge");
        if (!g_app_dobj) g_app_dobj = GetDefDiskObject(WBTOOL);
    }
    if (!g_app_dobj) return FALSE;
    g_app_dobj->do_CurrentX = NO_ICON_POSITION;
    g_app_dobj->do_CurrentY = NO_ICON_POSITION;
    g_app_icon = AddAppIconA(0, 0, (STRPTR)"AmigaBridge", g_app_port, 0,
                             g_app_dobj, NULL);
    if (!g_app_icon) return FALSE;
    if (win) {
        g_win_x = win->LeftEdge;  g_win_y = win->TopEdge;
        CloseWindow(win);
        win = NULL;
    }
    return TRUE;
}

static void uniconify(void)
{
    if (win) return;
    win = open_window();
    if (!win) return;                 /* keep the AppIcon, try again later */
    if (g_app_icon) { RemoveAppIcon(g_app_icon); g_app_icon = NULL; }
    g_ui_dirty = TRUE;
}

static struct Window *open_window(void)
{
    struct NewWindow nw;
    struct Window *w;
    int innerW, innerH, totalW, totalH;

    memset(&nw, 0, sizeof(nw));
    nw.LeftEdge = g_win_x;
    nw.TopEdge = g_win_y;
    nw.Width = WIN_WIDTH;
    nw.Height = 120;                 /* provisional - resized to fit the font */
    nw.DetailPen = 0;
    nw.BlockPen = 1;
    nw.Title = (UBYTE *)g_title;
    nw.Flags = WFLG_CLOSEGADGET | WFLG_DRAGBAR | WFLG_DEPTHGADGET |
               WFLG_ACTIVATE | WFLG_SMART_REFRESH |
               WFLG_GIMMEZEROZERO;
    nw.IDCMPFlags = IDCMP_CLOSEWINDOW | IDCMP_REFRESHWINDOW | IDCMP_GADGETUP;
    nw.Type = WBENCHSCREEN;
    nw.MinWidth = 80;   nw.MinHeight = 40;
    nw.MaxWidth = 2000; nw.MaxHeight = 2000;

    w = OpenWindow(&nw);
    if (!w) return NULL;

    /* Inherit the screen font and derive the whole layout from its real
     * metrics, then size the window to fit exactly - no hardcoded font/size. */
    g_line_h   = w->RPort->TxHeight + 2;     /* font height + leading */
    g_baseline = w->RPort->TxBaseline;
    g_top      = 2;

    /* Width: fit the wider of the status line and a representative command
     * line (command + params), so the "Cmd:" line shows its arguments. */
    {
        int wStatus = (int)TextLength(w->RPort,
                          (CONST_STRPTR)"Serial: Disconnected   TX:000000", 32);
        int wCmd    = (int)TextLength(w->RPort,
                          (CONST_STRPTR)"Cmd: WRITEFILE|MEDIA1:_mcp/longfilename.bin|0|abcd", 50);
        innerW = (wStatus > wCmd ? wStatus : wCmd) + TEXT_LEFT + 6;
    }
    innerH = g_top + UI_NUM_LINES * g_line_h + 2;
    totalW = innerW + w->BorderLeft + w->BorderRight;
    totalH = innerH + w->BorderTop + w->BorderBottom;
    ChangeWindowBox(w, w->LeftEdge, w->TopEdge, totalW, totalH);
    add_iconify_gadget(w);
    return w;
}

static void draw_text_line(struct RastPort *rp, int lineNum,
                           const char *text)
{
    int y = g_top + lineNum * g_line_h;          /* cell top (GZZ coords) */
    int availW = (int)win->GZZWidth - TEXT_LEFT - 2;
    int len = (int)strlen(text);
    struct TextExtent te;
    int fit;

    /* Clear the whole line cell so nothing leaks under or between lines. */
    SetAPen(rp, 0);
    RectFill(rp, 0, y, win->GZZWidth - 1, y + g_line_h - 1);

    if (availW < 1 || len == 0) return;

    /* Truncate to what fits the current width/font (handles proportional). */
    fit = (int)TextFit(rp, (CONST_STRPTR)text, (ULONG)len, &te, NULL, 1,
                       (UWORD)availW, (UWORD)g_line_h);

    SetAPen(rp, 1);
    Move(rp, TEXT_LEFT, y + g_baseline);
    Text(rp, (CONST_STRPTR)text, fit);
}

static void ui_redraw(void)
{
    struct RastPort *rp;
    char linebuf[48];
    int i;
    int logIdx;

    if (!win) return;

    rp = win->RPort;

    /* Line 0: Serial status */
    if (g_serial_connected) {
        draw_text_line(rp, 0, "Serial: Connected");
    } else {
        draw_text_line(rp, 0, "Serial: Disconnected");
    }

    /* Line 1: Host status */
    if (g_host_connected) {
        draw_text_line(rp, 1, "Host: Connected");
    } else {
        draw_text_line(rp, 1, "Host: Waiting...");
    }

    /* Line 2: Client count */
    sprintf(linebuf, "Clients: %ld", (long)client_count());
    draw_text_line(rp, 2, linebuf);

    /* Lines 3-7: Last 5 log messages */
    for (i = 0; i < UI_MAX_LOG_LINES; i++) {
        logIdx = (g_ui_log_head + i) % UI_MAX_LOG_LINES;
        if (g_ui_logs[logIdx][0] != '\0') {
            draw_text_line(rp, 3 + i, g_ui_logs[logIdx]);
        } else {
            draw_text_line(rp, 3 + i, "");
        }
    }

    /* Message counters */
    sprintf(linebuf, "Msgs: TX:%lu RX:%lu",
            (unsigned long)g_tx_count,
            (unsigned long)g_rx_count);
    draw_text_line(rp, 3 + UI_MAX_LOG_LINES, linebuf);

    /* Last command received from the host (every command, not just RunAsync) */
    {
        static char cmdline[96];
        sprintf(cmdline, "Cmd: %s", g_last_cmd[0] ? g_last_cmd : "-");
        draw_text_line(rp, 3 + UI_MAX_LOG_LINES + 1, cmdline);
    }

    /* Phase + counter — the counter proves the main loop is progressing.
     * If a screenshot shows the same counter across two grabs, we're
     * wedged and `phase` names the section we stalled in. */
    {
        static char phaseline[96];
        sprintf(phaseline, "Phase: %s (%lu)",
                g_phase, (unsigned long)g_phase_counter);
        draw_text_line(rp, 3 + UI_MAX_LOG_LINES + 2, phaseline);
    }

    g_ui_dirty = FALSE;
}

void ui_add_log(const char *msg)
{
    strncpy(g_ui_logs[g_ui_log_head], msg, UI_MAX_LOG_LEN - 1);
    g_ui_logs[g_ui_log_head][UI_MAX_LOG_LEN - 1] = '\0';
    g_ui_log_head = (g_ui_log_head + 1) % UI_MAX_LOG_LINES;
    g_ui_dirty = TRUE;
}

/* Record the last protocol command for the status window (all commands). */
void ui_set_last_cmd(const char *cmd)
{
    if (!cmd) return;
    strncpy(g_last_cmd, cmd, sizeof(g_last_cmd) - 1);
    g_last_cmd[sizeof(g_last_cmd) - 1] = '\0';
    g_ui_dirty = TRUE;
}

/*
 * Process a completed serial line.
 */
static void process_serial_line(void)
{
    if (line_pos == 0) return;
    line_buf[line_pos] = '\0';
    protocol_parse_line(line_buf);
    line_pos = 0;
}

/*
 * Handle a byte received from serial.
 */
static void handle_serial_byte(char ch)
{
    if (ch == '\n') {
        process_serial_line();
    } else if (ch == '\r') {
        /* Ignore CR */
    } else {
        if (line_pos < BRIDGE_MAX_LINE - 1) {
            line_buf[line_pos++] = ch;
        }
    }
}

/*
 * Send periodic heartbeat to host.
 */
static void send_heartbeat(void)
{
    ULONG chip, fast;
    sys_avail_mem(&chip, &fast);
    protocol_send_heartbeat(hb_tick++, chip, fast);
}

int main(int argc, char **argv)
{
    BOOL running = TRUE;
    ULONG serialSig, ipcSig, winSig, signals, received;
    int i;

    /* Transport selection from CLI args.
     *
     * On the classic m68k build serial is the historical default; TCP was
     * opt-in via the `TCP` arg.  On the PPC/OS4 build we flip the default
     * because TCP-over-bsdsocket is the whole point of the pivot: much
     * higher throughput + no serial-timing quirks.  Users can still force
     * serial with the explicit `SERIAL` arg (or `SERIAL <baud>`).
     *
     *   amiga-bridge                -> PPC: TCP :2345    m68k: serial 115200
     *   amiga-bridge TCP            -> TCP :2345
     *   amiga-bridge TCP <port>     -> TCP :<port>
     *   amiga-bridge SERIAL         -> serial 115200
     *   amiga-bridge SERIAL <baud>  -> serial <baud>
     */
#ifdef __PPC__
    int   sel_mode  = TRANSPORT_TCP;
    ULONG sel_param = 2345;
#else
    int   sel_mode  = TRANSPORT_SERIAL;
    ULONG sel_param = 115200;
#endif
    BOOL  transport_pending = FALSE;   /* open failed at start, retry on timer */
    int   transport_retry_ticks = 0;
    if (argc >= 2 && (strcmp(argv[1], "TCP") == 0 || strcmp(argv[1], "tcp") == 0)) {
        ULONG tcp_port = 2345;
        if (argc >= 3) {
            long p = atol(argv[2]);
            if (p > 0 && p < 65536) tcp_port = (ULONG)p;
        }
        sel_mode  = TRANSPORT_TCP;
        sel_param = tcp_port;
    } else if (argc >= 2 && (strcmp(argv[1], "SERIAL") == 0 || strcmp(argv[1], "serial") == 0)) {
        ULONG baud = 115200;
        if (argc >= 3) {
            long b = atol(argv[2]);
            if (b > 0) baud = (ULONG)b;
        }
        sel_mode  = TRANSPORT_SERIAL;
        sel_param = baud;
    }

    /* Initialize UI log buffer */
    for (i = 0; i < UI_MAX_LOG_LINES; i++) {
        g_ui_logs[i][0] = '\0';
    }

    /* Open libraries */
    open_libs();
    if (!IntuitionBase || !GfxBase) {
        if (IntuitionBase || GfxBase) close_libs();
        return 20;
    }

    /* Open the status window (it can be iconified to an AppIcon from its
     * title bar). Starting iconified (v1.27) made it unclear whether the
     * bridge had started at all. */
    win = open_window();
    if (!win) {
        close_libs();
        return 20;
    }

    printf(BRIDGE_VERSION_STR " (build %s) starting\n", g_bridge_build);
    ui_add_log("Starting " BRIDGE_VERSION_STR);
    {
        static char bld[80];
        sprintf(bld, "Build: %s", g_bridge_build);
        ui_add_log(bld);
    }

    /* If a previous daemon is already running, ask it to quit and take over,
     * so simply re-running the binary cleanly replaces the old instance
     * (enables remote restart without manual intervention). */
    {
        struct Task *oldtask = NULL;
        struct MsgPort *p;
        int tries;
        Forbid();
        p = FindPort((CONST_STRPTR)BRIDGE_PORT_NAME);
        if (p) oldtask = p->mp_SigTask;
        Permit();
        if (oldtask) {
            ui_add_log("Replacing running AmigaBridge instance...");
            Signal(oldtask, SIGBREAKF_CTRL_C);
            for (tries = 0; tries < 30; tries++) {   /* up to ~6s */
                Forbid();
                p = FindPort((CONST_STRPTR)BRIDGE_PORT_NAME);
                Permit();
                if (!p) break;
                Delay(10);   /* 0.2s */
            }
        }
    }

    /* Initialize IPC */
    if (ipc_init() != 0) {
        printf("  IPC: FAILED\n");
        ui_add_log("ERR: Cannot create IPC port");
        Delay(100);
        if (win) CloseWindow(win);
        close_libs();
        return 20;
    }
    printf("  IPC: OK (port '%s')\n", BRIDGE_PORT_NAME);
    ui_add_log("IPC port created");

    /* Open the selected transport (serial.device or TCP/bsdsocket) */
    if (transport_open(sel_mode, sel_param) != 0) {
        /* Typical cause in TCP mode: started from User-Startup before the
         * TCP/IP stack (Miami/Roadshow) is up, so bsdsocket.library is not
         * there yet. Do not give up: the timer tick below re-tries the open
         * every TRANSPORT_RETRY_TICKS until it succeeds. */
        printf("  Transport: not available yet, will retry\n");
        ui_add_log(sel_mode == TRANSPORT_TCP
                   ? "TCP: stack not ready - retrying every 5 s"
                   : "Transport not ready - retrying every 5 s");
        transport_pending = TRUE;
        g_serial_connected = FALSE;
    } else {
        printf("  Transport: OK\n");
        /* Enter the loop disconnected; the rising-edge block in the main loop
         * greets the peer (serial: fires iteration 1; tcp: fires on accept). */
        g_serial_connected = FALSE;
        transport_start_read();

        /* Reflect transport mode + param in the window title so at a glance
         * you can tell what the running bridge is doing. serial_open /
         * net_open have already ui_add_log'd the specifics (unit/baud or
         * per-interface IPs). */
        {
            static char title[96];
            if (sel_mode == TRANSPORT_TCP) {
                snprintf(title, sizeof(title),
                         "%s  -  TCP :%lu (bsdsocket)",
                         BRIDGE_VERSION_STR, (unsigned long)sel_param);
            } else {
                snprintf(title, sizeof(title),
                         "%s  -  Serial unit 0 @ %lu baud",
                         BRIDGE_VERSION_STR, (unsigned long)sel_param);
            }
            set_title(title);
        }
    }

    /* Crash handler NOT installed at startup - enable via CRASHINIT command */

    /* Init optional modules */
    proc_init();
    font_init();
    chiplog_init();
    pool_init();
    clip_init();
    arexx_init();
    sys_init_uptime();

    /* Set up periodic timer (200ms) for snoop drain and heartbeat */
    timerPort = CreateMsgPort();
    if (timerPort) {
        timerReq = (struct timerequest *)CreateIORequest(timerPort,
                    sizeof(struct timerequest));
        if (timerReq) {
            if (OpenDevice((CONST_STRPTR)TIMERNAME, UNIT_VBLANK,
                           (struct IORequest *)timerReq, 0) == 0) {
                timerOpen = TRUE;
                timerSig = 1UL << timerPort->mp_SigBit;
                /* Fire first timer */
                timerReq->tr_node.io_Command = TR_ADDREQUEST;
                timerReq->tr_time.tv_secs = 0;
                timerReq->tr_time.tv_micro = 200000; /* 200ms */
                SendIO((struct IORequest *)timerReq);
            }
        }
    }

    /* Initial UI draw */
    ui_redraw();

    /* Build signal mask */
    serialSig = transport_get_signal();   /* serial port sig OR tcp SIGIO */
    ipcSig = ipc_get_signal();

    /* Main loop */
    while (running) {
        ULONG arexxSig = arexx_get_signal();
        ULONG appSig = g_app_port ? 1UL << g_app_port->mp_SigBit : 0;
        winSig = win ? 1UL << win->UserPort->mp_SigBit : 0;
        signals = serialSig | ipcSig | winSig | appSig | timerSig | arexxSig | SIGBREAKF_CTRL_C;

        phase_set("wait");
        received = Wait(signals);

        /* Check CTRL-C */
        if (received & SIGBREAKF_CTRL_C) {
            phase_set("ctrl_c");
            ui_add_log("CTRL-C received");
            running = FALSE;
            break;
        }

        /* Check shutdown request from protocol handler */
        if (g_shutdown_requested) {
            phase_set("shutdown");
            ui_add_log("Shutdown requested");
            running = FALSE;
            break;
        }

        /* AppIcon: double-click opens the window again */
        if (appSig && (received & appSig)) {
            struct AppMessage *am;
            BOOL open_it = FALSE;
            phase_set("appicon");
            while ((am = (struct AppMessage *)GetMsg(g_app_port)) != NULL) {
                if (am->am_NumArgs == 0) open_it = TRUE;   /* not a drop */
                ReplyMsg((struct Message *)am);
            }
            if (open_it) uniconify();
        }

        /* Check window events */
        if (winSig && (received & winSig)) {
            struct IntuiMessage *imsg;
            BOOL do_iconify = FALSE;
            phase_set("window");
            while (win && (imsg = (struct IntuiMessage *)GetMsg(win->UserPort)) != NULL) {
                ULONG iclass = imsg->Class;
                UWORD gid = (iclass == IDCMP_GADGETUP)
                            ? ((struct Gadget *)imsg->IAddress)->GadgetID : 0;
                ReplyMsg((struct Message *)imsg);

                if (iclass == IDCMP_GADGETUP && gid == GID_ICONIFY) {
                    do_iconify = TRUE;
                } else if (iclass == IDCMP_CLOSEWINDOW) {
                    ui_add_log("Window close");
                    running = FALSE;
                } else if (iclass == IDCMP_REFRESHWINDOW) {
                    BeginRefresh(win);
                    EndRefresh(win, TRUE);
                    g_ui_dirty = TRUE;
                }
            }
            if (do_iconify && running) iconify();   /* closes win: after the loop */
        }

        /* Drain the transport (serial bytes, or TCP accept + recv).
         * Polled unconditionally each loop iteration — the loop wakes at
         * least every 200ms on the timer tick, so TCP accept/recv works even
         * when the bsdsocket stack's SIGIO does not fire. transport_check_read
         * is non-blocking and returns 0 when there is nothing pending. */
        {
            char ch;
            phase_set("transport");
            while (transport_check_read(&ch)) {
                phase_set("transport_dispatch");
                handle_serial_byte(ch);
                transport_start_read();
            }
        }

        /* Maintain link-connected state; greet a freshly connected peer */
        {
            BOOL now_conn = transport_is_open();
            if (now_conn && !g_serial_connected) {
                g_serial_connected = TRUE;
                protocol_send_raw("READY|1.0");
            } else if (!now_conn && g_serial_connected) {
                g_serial_connected = FALSE;
            }
        }

        /* Check IPC messages */
        if (received & ipcSig) {
            phase_set("ipc");
            ipc_process();
        }

        /* Poll debugger for TRAP hits — check on EVERY iteration,
         * not just timer ticks, so we catch the first BP hit before
         * the target runs past additional breakpoints. */
        if (g_serial_connected) {
            phase_set("dbg_poll");
            dbg_poll();
        }

        /* Check ARexx reply */
        if (arexxSig && (received & arexxSig)) {
            phase_set("arexx");
            arexx_poll();
        }

        /* Timer tick — periodic 200ms wake-up */
        if (timerOpen && (received & timerSig)) {
            phase_set("timer");
            /* Collect the timer message */
            GetMsg(timerPort);

            /* Late transport open: the TCP/IP stack was not up when we
             * started. Re-try every TRANSPORT_RETRY_TICKS (5 s at 200 ms). */
            if (transport_pending && ++transport_retry_ticks >= TRANSPORT_RETRY_TICKS) {
                transport_retry_ticks = 0;
                phase_set("transport_retry");
                if (transport_open(sel_mode, sel_param) == 0) {
                    static char title2[96];
                    transport_pending = FALSE;
                    transport_start_read();
                    serialSig = transport_get_signal();
                    ui_add_log("Transport up after retry");
                    if (sel_mode == TRANSPORT_TCP) {
                        snprintf(title2, sizeof(title2),
                                 "%s  -  TCP :%lu (bsdsocket)",
                                 BRIDGE_VERSION_STR, (unsigned long)sel_param);
                    } else {
                        snprintf(title2, sizeof(title2),
                                 "%s  -  Serial unit 0 @ %lu baud",
                                 BRIDGE_VERSION_STR, (unsigned long)sel_param);
                    }
                    set_title(title2);
                }
            }

            /* Drain snoop ring buffer */
            if (g_serial_connected && snoop_is_active()) {
                phase_set("snoop_drain");
                snoop_drain();
            }

            /* Poll chip logger for changes */
            if (g_serial_connected) {
                phase_set("chiplog");
                chiplog_poll();
            }

            /* Poll ARexx for timeout */
            phase_set("arexx_poll");
            arexx_poll();

            /* Poll tail file streaming */
            if (g_serial_connected) {
                phase_set("tail_poll");
                tail_poll();
            }

            /* Heartbeat (every ~5 seconds = 25 timer ticks) */
            hb_counter++;
            if (hb_counter >= 25 && g_serial_connected) {
                hb_counter = 0;
                phase_set("heartbeat");
                send_heartbeat();
            }

            /* Flush the wedge-diagnostics log once per timer tick. */
            phase_set("phase_log");
            phase_log_tick();

            /* Re-arm timer */
            phase_set("timer_rearm");
            timerReq->tr_node.io_Command = TR_ADDREQUEST;
            timerReq->tr_time.tv_secs = 0;
            timerReq->tr_time.tv_micro = 200000;
            SendIO((struct IORequest *)timerReq);
        }

        /* Redraw UI if dirty */
        if (g_ui_dirty) {
            phase_set("redraw");
            ui_redraw();
        }
    }

    /* Shutdown */
    ui_add_log("Shutting down...");
    ui_redraw();

    /* Notify connected clients */
    {
        int ci;
        for (ci = 0; ci < AB_MAX_CLIENTS; ci++) {
            struct ClientEntry *ce = client_find((ULONG)(ci + 1));
            if (ce && ce->replyPort) {
                ipc_send_to_client(ce->replyPort, ABMSG_SHUTDOWN,
                                   ce->clientId, 0, NULL, 0);
            }
        }
    }

    /* Clean up in reverse order */
    dbg_cleanup();
    arexx_cleanup();
    clip_cleanup();
    pool_cleanup();
    proc_cleanup();
    chiplog_cleanup();
    font_cleanup();
    input_cleanup();
    snoop_stop();
    crash_cleanup();

    /* Clean up timer */
    if (timerOpen) {
        AbortIO((struct IORequest *)timerReq);
        WaitIO((struct IORequest *)timerReq);
        CloseDevice((struct IORequest *)timerReq);
    }
    if (timerReq) DeleteIORequest((struct IORequest *)timerReq);
    if (timerPort) DeleteMsgPort(timerPort);

    transport_close();
    ipc_cleanup();

    if (win) {
        CloseWindow(win);
        win = NULL;
    }
    if (g_app_icon) RemoveAppIcon(g_app_icon);
    if (g_app_port) {
        struct Message *m;
        while ((m = GetMsg(g_app_port)) != NULL) ReplyMsg(m);
        DeleteMsgPort(g_app_port);
    }
    if (g_app_dobj) FreeDiskObject(g_app_dobj);

    close_libs();

    return 0;
}
