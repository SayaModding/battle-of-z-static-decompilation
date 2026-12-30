/* rsx_d3d12_display.inc -- display settings and the F9 settings menu.
 * Included once by rsx_d3d12_backend.c (uses its s_d3d, wait_for_gpu, s_ip_*).
 *
 * The game keeps rendering into its own display-size targets (render_targets[],
 * e.g. 1280x720). At present time an output pass scales that image into the
 * real swap chain, which is the size of the window's client area, keeping the
 * game's aspect ratio (black bars), and draws the settings menu over it at the
 * output's own resolution so the text is sharp.
 *
 * Display modes: Windowed (resizable window, client = chosen resolution),
 * Borderless (popup window over the whole monitor at the desktop resolution),
 * Full screen (the monitor is switched to the chosen resolution and a popup
 * window covers it; restored on Alt+Tab and on exit).
 *
 * F9 opens/closes the menu. Keyboard: arrows, Enter, Esc. Controller: d-pad or
 * left stick, Cross = choose/apply, Circle = close. While the menu is open the
 * game sees no input. Alt+Enter toggles Windowed <-> Borderless.
 * Settings are saved to display.ini next to the program (BOZ_DISPLAY_INI
 * overrides the path). An INTERP_FPS environment variable wins over the file. */

#define DM_PAD_UP     (1 << 4)
#define DM_PAD_RIGHT  (1 << 5)
#define DM_PAD_DOWN   (1 << 6)
#define DM_PAD_LEFT   (1 << 7)
#define DM_PAD_START  (1 << 3)
#define DM_PAD_CIRCLE (1 << 13)
#define DM_PAD_CROSS  (1 << 14)
extern volatile int ps3_pad_keyboard_block;              /* cellPad.c */
extern int (*ps3_pad_overlay_hook)(unsigned short buttons, unsigned char lx, unsigned char ly,
                                   unsigned short* clear, unsigned short* add);
extern int (*ps3_pad_script_hook)(unsigned buttons, int lx, int ly, int rx, int ry);   /* cellPad.c PAD_FILE */

#define DM_WINDOWED   0
#define DM_BORDERLESS 1
#define DM_FULLSCREEN 2

typedef struct { int mode, w, h, fps, aspect, rscale, aa, aniso, sharp, fpsfix; } DmCfg;   /* fpsfix: 1 Fixed, 0 Adaptive */

/* Quality. Render resolution (x100) is how big the game draws (s_rs100, read at
 * start: a change takes effect after a restart). Anti-aliasing: FXAA on the game
 * image. Texture filtering: anisotropic level (s_q_aniso). Sharpening: Off =
 * bilinear scaling, else Catmull-Rom scaling + contrast-limited sharpening. */
static const int   s_dm_rs_val[]    = { 100, 150, 200, 300, 400 };
static const char* const s_dm_rs_name[] = { "1x (720p)", "1.5x (1080p)", "2x (1440p)", "3x (2160p)", "4x (2880p)" };
#define DM_NRS 5
static const char* const s_dm_aa_name[] = { "Off", "FXAA" };
static const char* const s_dm_aa_key[]  = { "off", "fxaa" };
static const int   s_dm_an_val[]    = { 1, 2, 4, 8, 16 };
static const char* const s_dm_an_name[] = { "Standard", "2x anisotropic", "4x anisotropic", "8x anisotropic", "16x anisotropic" };
#define DM_NAN 5
static const char* const s_dm_sh_name[] = { "Off", "Low", "Medium", "High" };
static const char* const s_dm_sh_key[]  = { "off", "low", "medium", "high" };
static const float s_dm_sh_val[]   = { 0.f, 0.35f, 0.7f, 1.1f };
#define DM_NSH 4

/* Aspect ratio of the picture on screen. The game draws 16:9; Original keeps it,
 * Stretch fills the window, Zoom fills it without stretching (cuts the edges),
 * the fixed ratios fit a box of that shape (black bars) and stretch into it. */
enum { DM_AR_ORIGINAL, DM_AR_STRETCH, DM_AR_ZOOM, DM_AR_4_3, DM_AR_16_10, DM_AR_21_9, DM_AR_32_9, DM_NAR };
static const char* const s_dm_ar_name[DM_NAR] = { "16:9 (original)", "Stretch to fill", "Zoom to fill",
                                                  "4:3", "16:10", "21:9", "32:9" };
static const char* const s_dm_ar_key[DM_NAR]  = { "original", "stretch", "zoom", "4:3", "16:10", "21:9", "32:9" };
static const float s_dm_ar_val[DM_NAR] = { 0.f, 0.f, 0.f, 4.f / 3.f, 16.f / 10.f, 21.f / 9.f, 32.f / 9.f };

static volatile LONG s_rs_want;   /* render scale x100 asked for by Apply; 0 = nothing pending */
enum { DM_ROW_MODE, DM_ROW_RES, DM_ROW_ASPECT, DM_ROW_FPS, DM_ROW_FPSMODE, DM_ROW_RSCALE, DM_ROW_AA, DM_ROW_ANISO, DM_ROW_SHARP,
       DM_ROW_APPLY, DM_ROW_CLOSE, DM_ROW_SAVE100,
       DM_ROWS };

volatile unsigned char g_pad_overlay_rx = 128, g_pad_overlay_ry = 128;   /* set by cellPad.c before the hook */

static const int s_dm_fps_steps[] = { 30, 60, 90, 120, 180, 240 };
#define DM_NFPS ((int)(sizeof s_dm_fps_steps / sizeof s_dm_fps_steps[0]))

static struct {
    int ok;                                 /* output pass ready */
    ID3D12Resource*            sb[FRAME_COUNT];   /* swap chain buffers */
    ID3D12DescriptorHeap*      rtv;
    ID3D12DescriptorHeap*      srv;         /* [0..FRAME_COUNT) game images, [FRAME_COUNT] menu */
    u32                        srv_inc, rtv_inc;
    ID3D12RootSignature*       rs;
    ID3D12PipelineState*       pso_blit;    /* bilinear scaling */
    ID3D12PipelineState*       pso_sharp;   /* Catmull-Rom + sharpening */
    ID3D12PipelineState*       pso_fxaa;    /* FXAA into fx */
    ID3D12PipelineState*       pso_blend;   /* menu */
    ID3D12Resource*            fx;          /* FXAA result, game image size; SRV slot FRAME_COUNT+1, RTV slot FRAME_COUNT */
    int                        fx_srv;      /* fx in PIXEL_SHADER_RESOURCE */
    u32 gw, gh;                             /* game image size on the GPU (guest size x render scale) */
    ID3D12CommandAllocator*    alloc[FRAME_COUNT];
    ID3D12GraphicsCommandList* cl;
    u32 sw, sh;                             /* swap chain size */
    volatile LONG resize;

    /* menu image */
    ID3D12Resource* mtex; u32 mtw, mth; int mtex_srv;  /* mtex_srv: in PIXEL_SHADER_RESOURCE */
    ID3D12Resource* mup[FRAME_COUNT]; u64 mup_cap[FRAME_COUNT];
    HDC mdc; HBITMAP mbmp; u32* mbits; u32 mw, mh;
    int dirty; int drawn_scale100;

    /* settings */
    DmCfg cur, edit;
    volatile LONG apply_pending;
    int fs_active;                          /* we changed the monitor's mode */
    char dev[CCHDEVICENAME];                /* monitor of the full-screen mode */
    RECT win_rect; int have_win_rect;       /* last windowed window rect */
    int offscreen;                          /* PS3_WINDOW_OFFSCREEN test runs */
    char ini[MAX_PATH];
    int res_n; int res_w[64], res_h[64];

    /* menu */
    volatile LONG open;
    int sel;
    char note[96];                          /* status line ("Saved", errors) */
    volatile LONG pad_held;                 /* controller buttons, from the pad thread */
    volatile LONG pad_guard;                /* after closing: keep the pad until all is let go */
    volatile LONG pad_open_req;             /* Start+Select seen (pad thread) */
    volatile LONG pad_release_wait;         /* menu just opened: ignore the pad until all buttons are up */
    ULONGLONG ss_t, ss_inject_until;        /* lone Start/Select hold-back (pad thread) */
    u16 ss_held, ss_inject;
    int tab, confirm, have100;
    int menu_x, menu_y;                     /* where the menu was last drawn (client pixels) */
    int hit_n; int hit[40][7]; int hit_vx[64];
    u16 pad_prev; ULONGLONG pad_next;
    u16 pad_ignore;                         /* held when the menu opened: ignored until each is let go */
} s_dm;

/* ---- settings file ---------------------------------------------------- */

static void dm_ini_path(void)
{
    const char* e = getenv("BOZ_DISPLAY_INI");
    if (e && *e) { snprintf(s_dm.ini, sizeof s_dm.ini, "%s", e); return; }
    char exe[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (!n || n >= MAX_PATH) { snprintf(s_dm.ini, sizeof s_dm.ini, "display.ini"); return; }
    char* s = strrchr(exe, '\\'); if (s) s[1] = 0; else exe[0] = 0;
    snprintf(s_dm.ini, sizeof s_dm.ini, "%sdisplay.ini", exe);
}

static const char* dm_mode_name(int m)
{
    return m == DM_BORDERLESS ? "Borderless" : m == DM_FULLSCREEN ? "Full screen" : "Windowed";
}

static void dm_load(void)
{
    s_dm.cur.mode = DM_WINDOWED; s_dm.cur.w = (int)s_d3d.width; s_dm.cur.h = (int)s_d3d.height;
    s_dm.cur.fps = 30; s_dm.cur.rscale = 100; s_dm.cur.aa = 0; s_dm.cur.aniso = 1; s_dm.cur.sharp = 0;
    s_dm.cur.fpsfix = 1;   /* Fixed: keep the chosen rate (2026-11-14, user: "set it to 120 but it would target only 90") */
    FILE* f = fopen(s_dm.ini, "rb");
    if (f) {
        char line[128];
        while (fgets(line, sizeof line, f)) {
            char k[32], v[64];
            if (sscanf(line, " %31[^= ] = %63s", k, v) != 2) continue;
            if (!_stricmp(k, "mode")) {
                if (!_stricmp(v, "borderless")) s_dm.cur.mode = DM_BORDERLESS;
                else if (!_stricmp(v, "fullscreen")) s_dm.cur.mode = DM_FULLSCREEN;
                else s_dm.cur.mode = DM_WINDOWED;
            } else if (!_stricmp(k, "width"))  s_dm.cur.w = atoi(v);
            else if (!_stricmp(k, "height")) s_dm.cur.h = atoi(v);
            else if (!_stricmp(k, "fps"))    s_dm.cur.fps = atoi(v);
            else if (!_stricmp(k, "fps_mode")) s_dm.cur.fpsfix = _stricmp(v, "adaptive") ? 1 : 0;
            else if (!_stricmp(k, "aspect")) {
                for (int a = 0; a < DM_NAR; a++) if (!_stricmp(v, s_dm_ar_key[a])) s_dm.cur.aspect = a;
            } else if (!_stricmp(k, "render_scale")) s_dm.cur.rscale = (int)(atof(v) * 100.0 + 0.5);
            else if (!_stricmp(k, "antialiasing")) {
                for (int a = 0; a < 2; a++) if (!_stricmp(v, s_dm_aa_key[a])) s_dm.cur.aa = a;
            } else if (!_stricmp(k, "anisotropy")) s_dm.cur.aniso = atoi(v);
            else if (!_stricmp(k, "sharpening")) {
                for (int a = 0; a < DM_NSH; a++) if (!_stricmp(v, s_dm_sh_key[a])) s_dm.cur.sharp = a;
            }
        }
        fclose(f);
    }
    { int ok = 0; for (int i = 0; i < DM_NRS; i++) if (s_dm_rs_val[i] == s_dm.cur.rscale) ok = 1;
      if (!ok) s_dm.cur.rscale = 100; }
    { int ok = 0; for (int i = 0; i < DM_NAN; i++) if (s_dm_an_val[i] == s_dm.cur.aniso) ok = 1;
      if (!ok) s_dm.cur.aniso = 1; }
    { const char* e = getenv("BOZ_RENDER_SCALE");   /* tests: 1, 1.5, 2, 3, 4 */
      if (e && *e) { int v = (int)(atof(e) * 100.0 + 0.5);
          for (int i = 0; i < DM_NRS; i++) if (s_dm_rs_val[i] == v) s_dm.cur.rscale = v; } }
    if (s_dm.cur.w < 320 || s_dm.cur.h < 180 || s_dm.cur.w > 16384 || s_dm.cur.h > 16384) {
        s_dm.cur.w = (int)s_d3d.width; s_dm.cur.h = (int)s_d3d.height;
    }
    { int ok = 0; for (int i = 0; i < DM_NFPS; i++) if (s_dm_fps_steps[i] == s_dm.cur.fps) ok = 1;
      if (!ok) s_dm.cur.fps = 30; }
    const char* ie = getenv("INTERP_FPS");
    if (ie && *ie) s_dm.cur.fps = atoi(ie) >= 60 ? atoi(ie) : 30;
}

static int dm_save(void)
{
    FILE* f = fopen(s_dm.ini, "wb");
    if (!f) return 0;
    fprintf(f, "; Battle of Z Static Decompilation display settings (F9 in game changes them)\r\n");
    fprintf(f, "; mode = windowed | borderless | fullscreen\r\n");
    fprintf(f, "; aspect = original | stretch | zoom | 4:3 | 16:10 | 21:9 | 32:9\r\n");
    fprintf(f, "; render_scale = 1 | 1.5 | 2 | 3 | 4 \r\n");
    fprintf(f, "; antialiasing = off | fxaa;  anisotropy = 1 | 2 | 4 | 8 | 16;  sharpening = off | low | medium | high\r\n");
    fprintf(f, "mode=%s\r\nwidth=%d\r\nheight=%d\r\nfps=%d\r\naspect=%s\r\n",
            s_dm.cur.mode == DM_BORDERLESS ? "borderless" :
            s_dm.cur.mode == DM_FULLSCREEN ? "fullscreen" : "windowed",
            s_dm.cur.w, s_dm.cur.h, s_dm.cur.fps, s_dm_ar_key[s_dm.cur.aspect]);
    fprintf(f, "render_scale=%g\r\nantialiasing=%s\r\nanisotropy=%d\r\nsharpening=%s\r\n",
            s_dm.cur.rscale / 100.0, s_dm_aa_key[s_dm.cur.aa], s_dm.cur.aniso, s_dm_sh_key[s_dm.cur.sharp]);
    fprintf(f, "; fps_mode = fixed (keep the chosen frame rate) | adaptive (step down while the PC can't keep up)\r\n");
    fprintf(f, "fps_mode=%s\r\n", s_dm.cur.fpsfix ? "fixed" : "adaptive");
    fclose(f);
    return 1;
}

/* ---- monitor and resolutions ------------------------------------------ */

static HMONITOR dm_monitor(MONITORINFOEXA* mi)
{
    HMONITOR m = MonitorFromWindow(s_d3d.hwnd, MONITOR_DEFAULTTOPRIMARY);
    memset(mi, 0, sizeof *mi); mi->cbSize = sizeof *mi;
    GetMonitorInfoA(m, (MONITORINFO*)mi);
    return m;
}

static void dm_list_resolutions(void)
{
    MONITORINFOEXA mi; dm_monitor(&mi);
    const char* dev = s_dm.fs_active ? s_dm.dev : mi.szDevice;
    s_dm.res_n = 0;
    DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
    for (DWORD i = 0; EnumDisplaySettingsA(dev, i, &dm); i++) {
        if (dm.dmBitsPerPel != 32 || dm.dmPelsWidth < 800 || dm.dmPelsHeight < 600) continue;
        int w = (int)dm.dmPelsWidth, h = (int)dm.dmPelsHeight, dup = 0;
        for (int j = 0; j < s_dm.res_n; j++) if (s_dm.res_w[j] == w && s_dm.res_h[j] == h) dup = 1;
        if (dup || s_dm.res_n >= 63) continue;
        s_dm.res_w[s_dm.res_n] = w; s_dm.res_h[s_dm.res_n] = h; s_dm.res_n++;
    }
    /* the game's own size is always offered (windowed) */
    { int have = 0; for (int j = 0; j < s_dm.res_n; j++)
          if (s_dm.res_w[j] == (int)s_d3d.width && s_dm.res_h[j] == (int)s_d3d.height) have = 1;
      if (!have && s_dm.res_n < 64) { s_dm.res_w[s_dm.res_n] = (int)s_d3d.width;
                                      s_dm.res_h[s_dm.res_n] = (int)s_d3d.height; s_dm.res_n++; } }
    for (int a = 0; a < s_dm.res_n; a++)          /* sort by pixel count, then width */
        for (int b = a + 1; b < s_dm.res_n; b++) {
            long long pa = (long long)s_dm.res_w[a] * s_dm.res_h[a], pb = (long long)s_dm.res_w[b] * s_dm.res_h[b];
            if (pb < pa || (pb == pa && s_dm.res_w[b] < s_dm.res_w[a])) {
                int t = s_dm.res_w[a]; s_dm.res_w[a] = s_dm.res_w[b]; s_dm.res_w[b] = t;
                t = s_dm.res_h[a]; s_dm.res_h[a] = s_dm.res_h[b]; s_dm.res_h[b] = t;
            }
        }
}

static void dm_restore_display(void)
{
    if (!s_dm.fs_active) return;
    ChangeDisplaySettingsExA(s_dm.dev, NULL, NULL, 0, NULL);
    s_dm.fs_active = 0;
}

static void dm_atexit(void) { dm_restore_display(); }

/* ---- applying a mode (window thread, outside message handling) -------- */

static void dm_set_style(DWORD style)
{
    SetWindowLongPtrA(s_d3d.hwnd, GWL_STYLE, (LONG_PTR)style);
    SetWindowLongPtrA(s_d3d.hwnd, GWL_EXSTYLE, 0);
}

static void dm_apply(void)
{
    if (!s_d3d.hwnd) return;
    const DmCfg c = s_dm.cur;
    s_q_aniso = c.aniso;
    if (c.rscale != s_rs100) InterlockedExchange(&s_rs_want, c.rscale);   /* next frame (render_frame) */
    if (s_dm.offscreen) {   /* test runs: only the size changes, the window stays off screen */
        SetWindowPos(s_d3d.hwnd, NULL, -32000, -32000, c.w, c.h, SWP_NOZORDER | SWP_NOACTIVATE);
        s_ip_req = c.fps;
        InterlockedExchange(&s_dm.resize, 1);
        s_dm.dirty = 1;
        printf("[DISPLAY] (off-screen test) %s %dx%d, %d fps\n", dm_mode_name(c.mode), c.w, c.h, c.fps);
        return;
    }
    const LONG cur_style = (LONG)GetWindowLongPtrA(s_d3d.hwnd, GWL_STYLE);
    const int was_windowed = (cur_style & WS_CAPTION) != 0;
    if (was_windowed && c.mode != DM_WINDOWED && !IsIconic(s_d3d.hwnd) && !IsZoomed(s_d3d.hwnd)) {
        GetWindowRect(s_d3d.hwnd, &s_dm.win_rect); s_dm.have_win_rect = 1;
    }
    if (c.mode != DM_FULLSCREEN) dm_restore_display();
    if (c.mode != DM_WINDOWED && IsIconic(s_d3d.hwnd)) ShowWindow(s_d3d.hwnd, SW_RESTORE);   /* back from Alt+Tab */

    MONITORINFOEXA mi; dm_monitor(&mi);
    if (c.mode == DM_FULLSCREEN) {
        DEVMODEA dm; memset(&dm, 0, sizeof dm); dm.dmSize = sizeof dm;
        dm.dmPelsWidth = (DWORD)c.w; dm.dmPelsHeight = (DWORD)c.h; dm.dmBitsPerPel = 32;
        dm.dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL;
        const char* dev = s_dm.fs_active ? s_dm.dev : mi.szDevice;
        LONG r = ChangeDisplaySettingsExA(dev, &dm, NULL, CDS_FULLSCREEN, NULL);
        if (r != DISP_CHANGE_SUCCESSFUL) {
            printf("[DISPLAY] full screen %dx%d failed (%ld): borderless instead\n", c.w, c.h, r);
            snprintf(s_dm.note, sizeof s_dm.note, "%dx%d not supported: borderless used", c.w, c.h);
            s_dm.cur.mode = DM_BORDERLESS;
        } else {
            if (!s_dm.fs_active) snprintf(s_dm.dev, sizeof s_dm.dev, "%s", dev);
            s_dm.fs_active = 1;
            dm_monitor(&mi);                      /* the monitor rect changed with the mode */
        }
    }
    if (s_dm.cur.mode != DM_WINDOWED) {
        dm_set_style(WS_POPUP | WS_VISIBLE);
        const RECT r = mi.rcMonitor;
        SetWindowPos(s_d3d.hwnd, HWND_TOP, r.left, r.top, r.right - r.left, r.bottom - r.top,
                     SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {
        dm_set_style(WS_OVERLAPPEDWINDOW | WS_VISIBLE);
        if (IsZoomed(s_d3d.hwnd)) ShowWindow(s_d3d.hwnd, SW_RESTORE);
        RECT wr = {0, 0, c.w, c.h};
        AdjustWindowRect(&wr, WS_OVERLAPPEDWINDOW, FALSE);
        int ww = wr.right - wr.left, wh = wr.bottom - wr.top;
        const RECT wa = mi.rcWork;
        int x, y;
        if (s_dm.have_win_rect && !was_windowed) {  /* back from full screen: where it was */
            x = s_dm.win_rect.left; y = s_dm.win_rect.top;
        } else {
            RECT now; GetWindowRect(s_d3d.hwnd, &now);
            x = now.left + ((now.right - now.left) - ww) / 2; y = now.top + ((now.bottom - now.top) - wh) / 2;
        }
        if (ww > wa.right - wa.left || wh > wa.bottom - wa.top) {   /* bigger than the desktop: center it */
            x = wa.left + ((wa.right - wa.left) - ww) / 2; y = wa.top;
        }
        if (x < wa.left) x = wa.left;
        if (y < wa.top) y = wa.top;
        if (x + ww > wa.right && ww <= wa.right - wa.left) x = wa.right - ww;
        if (y + wh > wa.bottom && wh <= wa.bottom - wa.top) y = wa.bottom - wh;
        SetWindowPos(s_d3d.hwnd, HWND_NOTOPMOST, x, y, ww, wh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    }
    /* Always hand the chosen rate over. This used to compare with the rate being shown right now, which sits
     * below the chosen one while the PC can't keep up: choosing exactly that rate was then ignored and the
     * display climbed back to the old choice. */
    s_ip_req = s_dm.cur.fps;
    InterlockedExchange(&s_dm.resize, 1);
    s_dm.dirty = 1;
    printf("[DISPLAY] %s %dx%d, %d fps\n", dm_mode_name(s_dm.cur.mode), s_dm.cur.w, s_dm.cur.h, s_dm.cur.fps);
    fflush(stdout);
}

/* ---- menu input ------------------------------------------------------- */

/* Tabs and their rows. s_dm.sel is an index into the current tab's list. */
#define DM_NTABS 3
#define DM_TAB_SAVE 2
static const char* const s_dm_tab_name[DM_NTABS] = { "Display", "Picture", "Save" };
static const int s_dm_tab_rows[DM_NTABS][8] = {
    { DM_ROW_MODE, DM_ROW_RES, DM_ROW_ASPECT, DM_ROW_FPS, DM_ROW_FPSMODE, DM_ROW_APPLY, DM_ROW_CLOSE, -1 },
    { DM_ROW_RSCALE, DM_ROW_AA, DM_ROW_ANISO, DM_ROW_SHARP, DM_ROW_APPLY, DM_ROW_CLOSE, -1 },
    { DM_ROW_SAVE100, DM_ROW_CLOSE, -1 },
};
static int dm_nrows(void) { int n = 0; while (n < 8 && s_dm_tab_rows[s_dm.tab][n] >= 0) n++; return n; }
static int dm_row(int i) { return i < 0 || i >= dm_nrows() ? -1 : s_dm_tab_rows[s_dm.tab][i]; }
static int dm_is_setting(int id) { return id >= 0 && id <= DM_ROW_SHARP; }

static int dm_res_index(int w, int h)
{
    int best = 0; long long bd = -1;
    for (int i = 0; i < s_dm.res_n; i++) {
        long long d = llabs((long long)s_dm.res_w[i] * s_dm.res_h[i] - (long long)w * h)
                    + llabs((long long)(s_dm.res_w[i] - w)) ;
        if (s_dm.res_w[i] == w && s_dm.res_h[i] == h) return i;
        if (bd < 0 || d < bd) { bd = d; best = i; }
    }
    return best;
}

/* ---- 100% save --------------------------------------------------------- */

static int dm_dir_exists(const char* p)
{
    const DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

/* The everything-unlocked save shipped with the release:
 * <release>\Optional - 100% Save\NPUB31322_GAMEDATA_00 (the program is in <release>\game).
 * BOZ_100_SAVE_DIR overrides. */
static int dm_find_100(char* out, size_t n)
{
    const char* e = getenv("BOZ_100_SAVE_DIR");
    if (e && *e) { snprintf(out, n, "%s", e); return dm_dir_exists(out); }
    char exe[MAX_PATH]; DWORD k = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (!k || k >= MAX_PATH) return 0;
    char* s = strrchr(exe, '\\'); if (s) *s = 0;
    snprintf(out, n, "%s\\..\\Optional - 100%% Save\\NPUB31322_GAMEDATA_00", exe);
    if (dm_dir_exists(out)) return 1;
    snprintf(out, n, "%s\\Optional - 100%% Save\\NPUB31322_GAMEDATA_00", exe);
    if (dm_dir_exists(out)) return 1;
    /* a development build (boz\build): the release package folder in the repo */
    for (int up = 0; up < 4; up++) {
        char* t = strrchr(exe, '\\'); if (!t) break; *t = 0;
        snprintf(out, n, "%s\\package\\publish\\Battle of Z PC\\Optional - 100%% Save\\NPUB31322_GAMEDATA_00", exe);
        if (dm_dir_exists(out)) return 1;
    }
    return 0;
}

static void dm_mkdirs(const char* path)
{
    char t[MAX_PATH]; snprintf(t, sizeof t, "%s", path);
    for (char* p = t + 3; *p; p++)
        if (*p == '\\' || *p == '/') { char c = *p; *p = 0; CreateDirectoryA(t, NULL); *p = c; }
    CreateDirectoryA(t, NULL);
}

/* Copies the 100% save over the one this run uses (PS3_GAMEDATA_ROOT, else .\gamedata,
 * as cellSaveData does), after moving the current one to <root>\save_backup_<time>. */
static int dm_install_100(void)
{
    char src[MAX_PATH];
    if (!dm_find_100(src, sizeof src)) {
        snprintf(s_dm.note, sizeof s_dm.note, "The 100%% save files were not found next to the game");
        return 0;
    }
    char root[MAX_PATH];
    { const char* e = getenv("PS3_GAMEDATA_ROOT");
      if (!GetFullPathNameA((e && *e) ? e : "gamedata", MAX_PATH, root, NULL)) return 0; }
    char dir[MAX_PATH], dst[MAX_PATH];
    snprintf(dir, sizeof dir, "%s\\dev_hdd0\\home\\00000001\\savedata", root);
    snprintf(dst, sizeof dst, "%s\\NPUB31322_GAMEDATA_00", dir);
    dm_mkdirs(dir);
    if (dm_dir_exists(dst)) {
        SYSTEMTIME t; GetLocalTime(&t);
        char bk[MAX_PATH], bkd[MAX_PATH];
        snprintf(bk, sizeof bk, "%s\\save_backup_%04u%02u%02u_%02u%02u%02u", root,
                 t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
        CreateDirectoryA(bk, NULL);
        snprintf(bkd, sizeof bkd, "%s\\NPUB31322_GAMEDATA_00", bk);
        if (!MoveFileExA(dst, bkd, 0)) {
            snprintf(s_dm.note, sizeof s_dm.note, "Couldn't back up the current save (error %lu)", GetLastError());
            return 0;
        }
        printf("[DISPLAY] current save moved to %s\n", bkd);
    }
    CreateDirectoryA(dst, NULL);
    char pat[MAX_PATH]; snprintf(pat, sizeof pat, "%s\\*", src);
    WIN32_FIND_DATAA fd; HANDLE h = FindFirstFileA(pat, &fd);
    int n = 0, bad = 0;
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
            char a[MAX_PATH], b[MAX_PATH];
            snprintf(a, sizeof a, "%s\\%s", src, fd.cFileName);
            snprintf(b, sizeof b, "%s\\%s", dst, fd.cFileName);
            if (CopyFileA(a, b, FALSE)) n++; else bad++;
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }
    if (!n || bad) {
        snprintf(s_dm.note, sizeof s_dm.note, "Copying the 100%% save failed (%d copied, %d failed)", n, bad);
        return 0;
    }
    printf("[DISPLAY] 100%% save installed into %s (%d files)\n", dst, n);
    return 1;
}

/* Start the game again the same way (same command line, environment, console and
 * log files), then leave: the new save is read at boot. */
static void dm_restart(void)
{
    STARTUPINFOA si; memset(&si, 0, sizeof si); si.cb = sizeof si;
    GetStartupInfoA(&si);
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof pi);
    static char cmd[32768]; snprintf(cmd, sizeof cmd, "%s", GetCommandLineA());
    fflush(stdout); fflush(stderr);
    if (CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi)) {
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
        printf("[DISPLAY] restarting to load the new save\n"); fflush(stdout);
        dm_restore_display();
        ExitProcess(0);
    }
    snprintf(s_dm.note, sizeof s_dm.note, "Installed. Close the game and start it again to load it");
    s_dm.dirty = 1;
}

/* ---- open / change / activate ------------------------------------------ */

static void dm_open(int on)
{
    if (on) {
        dm_list_resolutions();
        s_dm.edit = s_dm.cur;
        if (s_dm.edit.mode == DM_BORDERLESS) {
            MONITORINFOEXA mi; dm_monitor(&mi);
            s_dm.edit.w = mi.rcMonitor.right - mi.rcMonitor.left;
            s_dm.edit.h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        }
        s_dm.sel = 0; s_dm.note[0] = 0; s_dm.confirm = 0;
        { char p[MAX_PATH]; s_dm.have100 = dm_find_100(p, sizeof p); }
        /* Buttons held while it opens (the Start + Select that opened it) don't count: the
         * pad thread clears this once it has SEEN all buttons up -- a stale "nothing held"
         * from before used to end the wait at once, and the still-held Start closed the menu. */
        s_dm.pad_prev = 0;
        InterlockedExchange(&s_dm.pad_held, 0);
        InterlockedExchange(&s_dm.pad_release_wait, 1);
        ps3_pad_keyboard_block = 1;
    } else {
        ps3_pad_keyboard_block = 2;        /* until the keys are let go */
        InterlockedExchange(&s_dm.pad_guard, 1);
    }
    InterlockedExchange(&s_dm.open, on);
    s_dm.dirty = 1;
}

static void dm_set_tab(int t)
{
    s_dm.tab = (t + DM_NTABS) % DM_NTABS;
    s_dm.sel = 0; s_dm.confirm = 0;
    if (strncmp(s_dm.note, "Not enough", 10)) s_dm.note[0] = 0;
    s_dm.dirty = 1;
}

static void dm_set_sel(int i)
{
    const int n = dm_nrows();
    i = (i + n) % n;
    if (i != s_dm.sel) { s_dm.sel = i; s_dm.confirm = 0; s_dm.dirty = 1; }
}

static void dm_change(int dir)
{
    DmCfg* e = &s_dm.edit;
    switch (dm_row(s_dm.sel)) {
    case DM_ROW_MODE:
        e->mode = (e->mode + 3 + dir) % 3;
        { MONITORINFOEXA mi; dm_monitor(&mi);
          const int mw = mi.rcMonitor.right - mi.rcMonitor.left, mh = mi.rcMonitor.bottom - mi.rcMonitor.top;
          if (e->mode == DM_BORDERLESS) { e->w = mw; e->h = mh; }
          else if (e->mode == DM_WINDOWED && e->w >= mw && e->h >= mh) {
              /* a window as big as the screen hides its own title bar: one size down */
              const int gw = (int)s_d3d.width, gh = (int)s_d3d.height;
              if (gw * 3 / 2 < mw && gh * 3 / 2 < mh) { e->w = gw * 3 / 2; e->h = gh * 3 / 2; }
              else { e->w = gw; e->h = gh; }
          } }
        break;
    case DM_ROW_RES:
        if (e->mode == DM_BORDERLESS || !s_dm.res_n) break;
        { int i = dm_res_index(e->w, e->h) + dir;
          if (i < 0) i = s_dm.res_n - 1;
          if (i >= s_dm.res_n) i = 0;
          e->w = s_dm.res_w[i]; e->h = s_dm.res_h[i]; }
        break;
    case DM_ROW_ASPECT:
        e->aspect = (e->aspect + DM_NAR + dir) % DM_NAR;
        break;
    case DM_ROW_RSCALE:
        { int i = 0; for (int k = 0; k < DM_NRS; k++) if (s_dm_rs_val[k] == e->rscale) i = k;
          e->rscale = s_dm_rs_val[(i + DM_NRS + dir) % DM_NRS]; }
        break;
    case DM_ROW_AA:
        e->aa = (e->aa + 2 + dir) % 2;
        break;
    case DM_ROW_ANISO:
        { int i = 0; for (int k = 0; k < DM_NAN; k++) if (s_dm_an_val[k] == e->aniso) i = k;
          e->aniso = s_dm_an_val[(i + DM_NAN + dir) % DM_NAN]; }
        break;
    case DM_ROW_SHARP:
        e->sharp = (e->sharp + DM_NSH + dir) % DM_NSH;
        break;
    case DM_ROW_FPS:
        { int i = 0; for (int k = 0; k < DM_NFPS; k++) if (s_dm_fps_steps[k] == e->fps) i = k;
          i = (i + DM_NFPS + dir) % DM_NFPS; e->fps = s_dm_fps_steps[i]; }
        break;
    case DM_ROW_FPSMODE:
        e->fpsfix = !e->fpsfix;
        break;
    default:
        return;
    }
    s_dm.note[0] = 0;
    s_dm.dirty = 1;
}

static void dm_activate(void)
{
    const int id = dm_row(s_dm.sel);
    if (id == DM_ROW_CLOSE) { dm_open(0); return; }
    if (id == DM_ROW_APPLY) {
        s_dm.cur = s_dm.edit;
        InterlockedExchange(&s_dm.apply_pending, 1);
        snprintf(s_dm.note, sizeof s_dm.note, "Applied");
        s_dm.dirty = 1;
        return;
    }
    if (id == DM_ROW_SAVE100) {
        if (!s_dm.have100) {
            snprintf(s_dm.note, sizeof s_dm.note, "The 100%% save files were not found next to the game");
        } else if (!s_dm.confirm) {
            s_dm.confirm = 1;
            snprintf(s_dm.note, sizeof s_dm.note, "Choose it again to install: your save is backed up first");
        } else {
            s_dm.confirm = 0;
            if (dm_install_100()) dm_restart();
        }
        s_dm.dirty = 1;
        return;
    }
    dm_change(+1);
}

static void dm_key(int vk)
{
    switch (vk) {
    case VK_UP:    dm_set_sel(s_dm.sel - 1); break;
    case VK_DOWN:  dm_set_sel(s_dm.sel + 1); break;
    case VK_LEFT:  dm_change(-1); break;
    case VK_RIGHT: dm_change(+1); break;
    case VK_TAB: case VK_NEXT: case 'E': dm_set_tab(s_dm.tab + ((GetKeyState(VK_SHIFT) & 0x8000) ? -1 : 1)); break;
    case VK_PRIOR: case 'Q': dm_set_tab(s_dm.tab - 1); break;
    case VK_RETURN: case VK_SPACE: case 'Z': dm_activate(); break;
    case VK_ESCAPE: case VK_BACK: case 'X': dm_open(0); break;
    }
}

/* ---- controller -------------------------------------------------------- */

#define DM_PAD_SELECT (1 << 0)
#define DM_PAD_L1     (1 << 10)
#define DM_PAD_R1     (1 << 11)
#define DM_SS_WAIT_MS 150   /* how long a lone Start/Select is held back, waiting for the other */

/* cellPad (pad thread), every sweep, with all pads' buttons OR-ed. Returns 1 = the menu
 * takes all input (game sees neutral pads); else *clear / *add adjust what the game sees.
 * Start+Select together opens the menu. So that a lone Start or Select doesn't reach the
 * game first, each is held back up to DM_SS_WAIT_MS; if the other doesn't come, it is
 * passed on (still held), or replayed briefly if it was already let go. */
static int dm_pad_hook(unsigned short buttons, unsigned char lx, unsigned char ly,
                       unsigned short* clear, unsigned short* add)
{
    const ULONGLONG now = GetTickCount64();
    const u16 SS = DM_PAD_START | DM_PAD_SELECT;
    if (!s_dm.open) {
        if (s_dm.pad_guard) {
            /* Until the buttons that closed the menu are let go -- but never for long: a stick
             * that rests off-centre, a second device with a stuck axis or button, or a held
             * direction kept this guard up for good, and the game then saw no input at all
             * (no pause menu, nothing) for the rest of the session. */
            static ULONGLONG g_t0;
            if (!g_t0) g_t0 = now;
            if (!buttons || now - g_t0 >= 700) { InterlockedExchange(&s_dm.pad_guard, 0); g_t0 = 0; }
            else return 1;
            if (buttons) return 1;   /* timed out with something still held: skip this one sweep */
        }
        const u16 ss = (u16)(buttons & SS);
        if (ss == SS) {                              /* the combo */
            s_dm.ss_held = 0; s_dm.ss_t = 0; s_dm.ss_inject = 0;
            InterlockedExchange(&s_dm.pad_open_req, 1);
            InterlockedExchange(&s_dm.pad_guard, 1);
            return 1;
        }
        if (s_dm.ss_inject && now < s_dm.ss_inject_until) { *add = s_dm.ss_inject; return 0; }
        s_dm.ss_inject = 0;
        if (ss) {
            if (!s_dm.ss_t) { s_dm.ss_t = now; s_dm.ss_held = ss; }
            if (now - s_dm.ss_t < DM_SS_WAIT_MS && s_dm.ss_held != 0xFFFF) { *clear = SS; return 0; }
            s_dm.ss_held = 0xFFFF;                   /* waited long enough: the game gets it */
            return 0;
        }
        if (s_dm.ss_t && s_dm.ss_held != 0xFFFF && s_dm.ss_held) {
            /* a quick tap we held back: give it to the game now, for a few polls */
            s_dm.ss_inject = s_dm.ss_held; s_dm.ss_inject_until = now + 100;
            *add = s_dm.ss_inject;
        }
        s_dm.ss_t = 0; s_dm.ss_held = 0;
        return 0;
    }
    u16 b = buttons;
    if (lx < 48)  b |= DM_PAD_LEFT;   if (lx > 208) b |= DM_PAD_RIGHT;
    if (ly < 48)  b |= DM_PAD_UP;     if (ly > 208) b |= DM_PAD_DOWN;
    /* What is held when the menu opens (Start + Select, a drifting stick, a resting trigger, another device's
     * stuck button) is ignored until THAT button is let go; everything else works at once. Before, the menu waited
     * for every button and stick to read released, and one that never did left the pad dead in the menu (user,
     * 2026-11-23: "opens, can't navigate" on an Xbox pad). */
    if (s_dm.pad_release_wait) { s_dm.pad_ignore = b; InterlockedExchange(&s_dm.pad_release_wait, 0); }
    s_dm.pad_ignore &= b;
    { static u16 lb = 0xFFFF, li = 0xFFFF; static int cap = 120;   /* play.log: what the menu sees from the pads */
      if ((b != lb || s_dm.pad_ignore != li) && cap > 0) { cap--; lb = b; li = s_dm.pad_ignore;
          printf("[DISPLAY] menu pad 0x%04X (ignored 0x%04X) stick %u,%u%c", b, s_dm.pad_ignore, lx, ly, 10); fflush(stdout); } }
    InterlockedExchange(&s_dm.pad_held, (LONG)(b & ~s_dm.pad_ignore));
    return 1;
}

static void dm_pad_step(void)   /* window thread, once per output frame */
{
    if (s_dm.pad_release_wait) return;   /* still waiting for the opening buttons to be let go */
    const u16 held = (u16)s_dm.pad_held;
    const u16 dirs = DM_PAD_UP | DM_PAD_DOWN | DM_PAD_LEFT | DM_PAD_RIGHT;
    u16 press = (u16)(held & ~s_dm.pad_prev);
    const ULONGLONG now = GetTickCount64();
    if (press & dirs) s_dm.pad_next = now + 380;
    else if ((held & dirs) && now >= s_dm.pad_next) { press |= (u16)(held & dirs); s_dm.pad_next = now + 110; }
    s_dm.pad_prev = held;
    if (press & DM_PAD_UP)    dm_key(VK_UP);
    if (press & DM_PAD_DOWN)  dm_key(VK_DOWN);
    if (press & DM_PAD_LEFT)  dm_key(VK_LEFT);
    if (press & DM_PAD_RIGHT) dm_key(VK_RIGHT);
    if (press & DM_PAD_L1)    dm_set_tab(s_dm.tab - 1);
    if (press & DM_PAD_R1)    dm_set_tab(s_dm.tab + 1);
    if (press & DM_PAD_CROSS) dm_key(VK_RETURN);
    if (press & (DM_PAD_CIRCLE | DM_PAD_START | DM_PAD_SELECT)) dm_key(VK_ESCAPE);
}

/* ---- mouse ------------------------------------------------------------- */

/* Hit boxes recorded by dm_draw_menu, in menu pixels. kind 0 = tab, 1 = row. For a
 * setting row, vx is where its value area starts: a click left of the value's middle
 * steps back, right of it steps on. */
static int dm_hit(int x, int y, int* kind, int* idx, int* back)
{
    x -= s_dm.menu_x; y -= s_dm.menu_y;
    for (int i = 0; i < s_dm.hit_n; i++) {
        const int* h = s_dm.hit[i];
        if (x >= h[0] && y >= h[1] && x < h[0] + h[2] && y < h[1] + h[3]) {
            *kind = h[4]; *idx = h[5];
            *back = (h[4] == 1 && h[6] > 0 && x >= h[6] && x < h[6] + (h[0] + h[2] - h[6]) / 2);
            return 1;
        }
    }
    return 0;
}

static int dm_mouse(UINT msg, WPARAM wp, LPARAM lp)
{
    POINT p = { (short)LOWORD(lp), (short)HIWORD(lp) };
    if (msg == WM_MOUSEWHEEL) ScreenToClient(s_d3d.hwnd, &p);
    int kind = -1, idx = -1, back = 0;
    const int on = dm_hit(p.x, p.y, &kind, &idx, &back);
    switch (msg) {
    case WM_MOUSEMOVE:
        if (on && kind == 1) dm_set_sel(idx);
        return 1;
    case WM_LBUTTONDOWN:
        if (!on) return 1;
        if (kind == 0) { dm_set_tab(idx); return 1; }
        dm_set_sel(idx);
        if (dm_is_setting(dm_row(idx))) {
            if (s_dm.hit_vx[idx] > 0 && p.x - s_dm.menu_x >= s_dm.hit_vx[idx]) dm_change(back ? -1 : +1);
        } else dm_activate();
        return 1;
    case WM_RBUTTONDOWN:
        if (on && kind == 1 && dm_is_setting(dm_row(idx))) { dm_set_sel(idx); dm_change(-1); }
        return 1;
    case WM_MOUSEWHEEL:
        if (on && kind == 1 && dm_is_setting(dm_row(idx))) {
            dm_set_sel(idx); dm_change(GET_WHEEL_DELTA_WPARAM(wp) > 0 ? +1 : -1);
        } else if (on && kind == 0) dm_set_tab(s_dm.tab + (GET_WHEEL_DELTA_WPARAM(wp) > 0 ? -1 : 1));
        return 1;
    }
    return 0;
}

/* wndproc: returns 1 when the message was used. */
static int dm_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    (void)hwnd;
    switch (msg) {
    case WM_SIZE:
        InterlockedExchange(&s_dm.resize, 1);
        return 0;
    case WM_ACTIVATEAPP:
        if (s_dm.cur.mode == DM_FULLSCREEN && !s_dm.offscreen) {
            if (!wp && s_dm.fs_active) {           /* Alt+Tab away: give the desktop back */
                dm_restore_display();
                ShowWindow(s_d3d.hwnd, SW_MINIMIZE);
            } else if (wp && !s_dm.fs_active) {
                InterlockedExchange(&s_dm.apply_pending, 1);
            }
        }
        return 0;
    case WM_SETCURSOR:
        if (LOWORD(lp) == HTCLIENT && s_dm.cur.mode != DM_WINDOWED && !s_dm.open) {
            SetCursor(NULL);
            return 1;
        }
        return 0;
    case WM_MOUSEMOVE: case WM_LBUTTONDOWN: case WM_RBUTTONDOWN: case WM_MOUSEWHEEL:
        return s_dm.open ? dm_mouse(msg, wp, lp) : 0;
    case WM_SYSKEYDOWN:
        if (wp == VK_RETURN && (lp & (1 << 29)) && !(lp & (1 << 30))) {   /* Alt+Enter */
            s_dm.cur.mode = s_dm.cur.mode == DM_WINDOWED ? DM_BORDERLESS : DM_WINDOWED;
            if (s_dm.cur.mode == DM_WINDOWED && (s_dm.cur.w < 640 || s_dm.cur.h < 360)) {
                s_dm.cur.w = (int)s_d3d.width; s_dm.cur.h = (int)s_d3d.height;
            }
            InterlockedExchange(&s_dm.apply_pending, 1);
            dm_save();
            return 1;
        }
        if (wp == VK_F10) return 1;                /* F10 would open the (absent) menu bar */
        return 0;
    case WM_KEYDOWN:
        if (wp == VK_F9) {
            if (!(lp & (1 << 30))) dm_open(!s_dm.open);
            return 1;
        }
        if (s_dm.open) { dm_key((int)wp); return 1; }
        return 0;
    case WM_KEYUP: case WM_CHAR:
        return s_dm.open ? 1 : 0;
    }
    return 0;
}

/* ---- menu image (GDI into a DIB, then uploaded) ----------------------- */

#define DM_BASE_W 600
#define DM_BASE_H 494   /* +1 row (Frame rate mode, 2026-11-14) */

static HFONT dm_font(int px, int weight)
{
    return CreateFontA(-px, 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS,
                       CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
}

static int s_dmg;                           /* this menu draw uses the game's pieces + font (dmg_* below) */
static void dmg_text(HDC dc, const char* s, int x, int y, int w, int h, UINT fmt, COLORREF col);
static void dmg_fill(int x, int y, int w, int h, COLORREF c);
static void dmg_toggle(int x, int y, int w, int h, int on);

static void dm_text(HDC dc, const char* s, int x, int y, int w, int h, UINT fmt, COLORREF col)
{
    if (s_dmg) { dmg_text(dc, s, x, y, w, h, fmt, col); return; }
    RECT r = { x, y, x + w, y + h };
    SetTextColor(dc, col);
    DrawTextA(dc, s, -1, &r, fmt | DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
}

static void dm_fill(HDC dc, int x, int y, int w, int h, COLORREF c)
{
    if (s_dmg) { dmg_fill(x, y, w, h, c); return; }
    HBRUSH b = CreateSolidBrush(c); RECT r = { x, y, x + w, y + h };
    FillRect(dc, &r, b); DeleteObject(b);
}

/* a pill switch: green with the knob right = on, grey with the knob left = off */
static void dm_toggle(HDC dc, int x, int y, int w, int h, int on)
{
    if (s_dmg) { dmg_toggle(x, y, w, h, on); return; }
    HBRUSH tb = CreateSolidBrush(on ? RGB(27, 217, 106) : RGB(62, 66, 84));
    HPEN np = CreatePen(PS_NULL, 0, 0);
    HGDIOBJ ob = SelectObject(dc, tb), op = SelectObject(dc, np);
    RoundRect(dc, x, y, x + w + 1, y + h + 1, h, h);
    const int m = h / 6, d = h - 2 * m, kx = on ? x + w - m - d : x + m;
    HBRUSH kb = CreateSolidBrush(on ? RGB(14, 16, 24) : RGB(175, 180, 195));
    SelectObject(dc, kb);
    Ellipse(dc, kx, y + m, kx + d + 1, y + m + d + 1);
    SelectObject(dc, ob); SelectObject(dc, op);
    DeleteObject(tb); DeleteObject(kb); DeleteObject(np);
}

static void dm_add_hit(int x, int y, int w, int h, int kind, int idx, int vx)
{
    if (s_dm.hit_n >= 40) return;
    int* t = s_dm.hit[s_dm.hit_n++];
    t[0] = x; t[1] = y; t[2] = w; t[3] = h; t[4] = kind; t[5] = idx; t[6] = vx;
}

/* Draws the menu at scale sc into s_dm.mbits (BGRA, premultiplied). */
static int dm_draw_menu(float sc)
{
    const u32 W = (u32)(DM_BASE_W * sc + 0.5f), H = (u32)(DM_BASE_H * sc + 0.5f);
    if (W != s_dm.mw || H != s_dm.mh || !s_dm.mdc) {
        if (s_dm.mbmp) DeleteObject(s_dm.mbmp);
        if (!s_dm.mdc) s_dm.mdc = CreateCompatibleDC(NULL);
        BITMAPINFO bi; memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = (LONG)W;
        bi.bmiHeader.biHeight = -(LONG)H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        void* bits = NULL;
        s_dm.mbmp = CreateDIBSection(s_dm.mdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!s_dm.mbmp) { s_dm.mw = s_dm.mh = 0; return 0; }
        SelectObject(s_dm.mdc, s_dm.mbmp);
        s_dm.mbits = (u32*)bits; s_dm.mw = W; s_dm.mh = H;
    }
    HDC dc = s_dm.mdc;
    GdiFlush();
    const COLORREF KEY = RGB(255, 0, 255);
    const COLORREF BG = RGB(18, 20, 30), ROW = RGB(30, 34, 50), SEL = RGB(58, 46, 22);
    const COLORREF ACC = RGB(255, 168, 40), TXT = RGB(235, 238, 245), DIM = RGB(130, 136, 155);
    const COLORREF TAB = RGB(26, 29, 42), TABON = RGB(46, 40, 26);
    { extern int dmg_begin(float sc); s_dmg = dmg_begin(sc); }   /* game look: window frame drawn, canvas premultiplied */
    if (!s_dmg) dm_fill(dc, 0, 0, (int)W, (int)H, KEY);
    if (!s_dmg) { HBRUSH b = CreateSolidBrush(BG); HPEN p = CreatePen(PS_SOLID, (int)(2 * sc + 0.5f), ACC);
      HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
      const int rr = (int)(18 * sc);
      RoundRect(dc, 1, 1, (int)W - 1, (int)H - 1, rr, rr);
      SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(b); DeleteObject(p); }
    SetBkMode(dc, TRANSPARENT);
    s_dm.hit_n = 0;

    HFONT ft = dm_font((int)(26 * sc), FW_BOLD), fr = dm_font((int)(20 * sc), FW_SEMIBOLD),
          fs = dm_font((int)(15 * sc), FW_NORMAL), fa = dm_font((int)(22 * sc), FW_BOLD);
    const int pad = (int)(24 * sc), x0 = pad, w0 = (int)W - 2 * pad;
    { extern void dmg_fonts(HFONT ft, HFONT fr, HFONT fs, HFONT fa, float sc); dmg_fonts(ft, fr, fs, fa, sc); }
    HGDIOBJ of = SelectObject(dc, ft);
    if (s_dmg) { extern void dmg_header(float sc, int pad, int w0); dmg_header(sc, pad, w0);
                 dm_text(dc, "Settings", pad + (int)(38 * sc), (int)(18 * sc), w0, (int)(36 * sc), DT_LEFT, TXT); }
    else dm_text(dc, "Settings", pad, (int)(12 * sc), w0, (int)(36 * sc), DT_LEFT, ACC);
    SelectObject(dc, fs);
    dm_text(dc, "F9  /  Start + Select", pad, (int)((s_dmg ? 18 : 12) * sc), w0, (int)(36 * sc), DT_RIGHT, DIM);   /* game look: inside the frame's border */

    /* tabs */
    {   const int ty = (int)((s_dmg ? 62 : 54) * sc), th = (int)(34 * sc), tw = w0 / DM_NTABS;
        SelectObject(dc, fr);
        for (int t = 0; t < DM_NTABS; t++) {
            const int on = t == s_dm.tab, tx = x0 + t * tw;
            dm_fill(dc, tx + 1, ty, tw - 2, th, on ? TABON : TAB);
            if (on) dm_fill(dc, tx + 1, ty + th - (int)(3 * sc), tw - 2, (int)(3 * sc + 0.5f), ACC);
            dm_text(dc, s_dm_tab_name[t], tx, ty, tw, th, DT_CENTER, on ? ACC : DIM);
            dm_add_hit(tx, ty, tw, th, 0, t, 0);
        } }

    const DmCfg* e = &s_dm.edit;
    const int rowh = (int)(38 * sc), gap = (int)(6 * sc);
    int y = (int)((s_dmg ? 106 : 100) * sc);
    const int n = dm_nrows();
    for (int i = 0; i < n; i++) {
        const int id = dm_row(i), sel = s_dm.sel == i;
        if (id == DM_ROW_APPLY || (id == DM_ROW_CLOSE && s_dm.tab != 2)) { if (id == DM_ROW_APPLY) y += gap * 2; }
        if (id == DM_ROW_CLOSE && s_dm.tab == DM_TAB_SAVE) y += gap * 2;
        dm_fill(dc, x0, y, w0, rowh, sel ? SEL : ROW);
        if (sel) dm_fill(dc, x0, y, (int)(4 * sc + 0.5f), rowh, ACC);
        SelectObject(dc, fr);
        if (dm_is_setting(id)) {
            static const char* lab[] = { "Display mode", "Resolution", "Aspect ratio", "Frame rate", "Frame rate mode",
                                         "Render resolution", "Anti-aliasing", "Texture filtering", "Sharpening" };
            char v[64] = "";
            switch (id) {
            case DM_ROW_MODE:   snprintf(v, sizeof v, "%s", dm_mode_name(e->mode)); break;
            case DM_ROW_RES:    if (e->mode == DM_BORDERLESS) snprintf(v, sizeof v, "%d x %d (desktop)", e->w, e->h);
                                else snprintf(v, sizeof v, "%d x %d", e->w, e->h); break;
            case DM_ROW_ASPECT: snprintf(v, sizeof v, "%s", s_dm_ar_name[e->aspect]); break;
            case DM_ROW_FPS:    snprintf(v, sizeof v, e->fps == 30 ? "%d fps (original)" : "%d fps", e->fps); break;
            case DM_ROW_FPSMODE: snprintf(v, sizeof v, "%s", e->fpsfix ? "Fixed" : "Adaptive"); break;
            case DM_ROW_RSCALE: { int k = 0; for (int q = 0; q < DM_NRS; q++) if (s_dm_rs_val[q] == e->rscale) k = q;
                                  snprintf(v, sizeof v, "%s", s_dm_rs_name[k]); } break;
            case DM_ROW_AA:     snprintf(v, sizeof v, "%s", s_dm_aa_name[e->aa]); break;
            case DM_ROW_ANISO:  { int k = 0; for (int q = 0; q < DM_NAN; q++) if (s_dm_an_val[q] == e->aniso) k = q;
                                  snprintf(v, sizeof v, "%s", s_dm_an_name[k]); } break;
            case DM_ROW_SHARP:  snprintf(v, sizeof v, "%s", s_dm_sh_name[e->sharp]); break;
            }
            const int greyed = (id == DM_ROW_RES && e->mode == DM_BORDERLESS);
            dm_text(dc, lab[id], x0 + (int)(16 * sc), y, w0 / 2, rowh, DT_LEFT, TXT);
            /* value area: "<" at its left end, ">" at its right end, value centred between */
            const int vx = x0 + (int)(w0 * 0.44f), vw = x0 + w0 - vx;
            const COLORREF ac = greyed ? ROW : sel ? ACC : DIM;
            SelectObject(dc, fa);
            dm_text(dc, "<", vx, y, (int)(24 * sc), rowh, DT_CENTER, ac);
            dm_text(dc, ">", vx + vw - (int)(30 * sc), y, (int)(24 * sc), rowh, DT_CENTER, ac);
            SelectObject(dc, fr);
            dm_text(dc, v, vx + (int)(22 * sc), y, vw - (int)(52 * sc), rowh, DT_CENTER,
                    greyed ? DIM : sel ? ACC : TXT);
            dm_add_hit(x0, y, w0, rowh, 1, i, greyed ? 0 : vx);
            s_dm.hit_vx[i] = greyed ? 0 : vx;
        } else {
            const char* l = id == DM_ROW_APPLY ? "Apply" : id == DM_ROW_CLOSE ? "Close" :
                            s_dm.confirm ? "Confirm: install the 100% save and restart" : "Install the 100% save";
            dm_text(dc, l, x0, y, w0, rowh, DT_CENTER,
                    (id == DM_ROW_SAVE100 && !s_dm.have100) ? DIM : sel ? ACC : TXT);
            dm_add_hit(x0, y, w0, rowh, 1, i, 0);
            s_dm.hit_vx[i] = 0;
        }
        y += rowh + gap;
        if (id == DM_ROW_SAVE100) {          /* what it does, under the button */
            SelectObject(dc, fs);
            static const char* info[] = {
                "Unlocks every character, costume, stage and mission.",
                "Your current save is moved to a backup folder first",
                "(gamedata\\save_backup_<date>), then the game restarts to load it.",
            };
            for (int k = 0; k < 3; k++) {
                dm_text(dc, info[k], x0 + (int)(8 * sc), y, w0 - (int)(16 * sc), (int)(22 * sc), DT_LEFT, DIM);
                y += (int)(22 * sc);
            }
            if (!s_dm.have100) {
                dm_text(dc, "The 100% save files were not found next to the game.", x0 + (int)(8 * sc), y,
                        w0 - (int)(16 * sc), (int)(22 * sc), DT_LEFT, ACC);
                y += (int)(22 * sc);
            }
            y += gap;
        }
    }
    SelectObject(dc, fs);
    {   const int changed = memcmp(&s_dm.edit, &s_dm.cur, sizeof(DmCfg)) != 0;
        const char* line = s_dm.note[0] ? s_dm.note : (changed && s_dm.tab < DM_TAB_SAVE) ? "Not applied yet: choose Apply" : "";
        dm_text(dc, line, pad, y, w0, (int)(22 * sc), DT_CENTER, s_dm.note[0] ? ACC : DIM); }
    if (s_dmg) { extern void dmg_hints(float sc, int W, int H); dmg_hints(sc, (int)W, (int)H); }
    else {
    dm_text(dc, "Mouse: click a tab, or < > on a setting (or scroll it)",
            pad, (int)H - (int)(50 * sc), w0, (int)(20 * sc), DT_CENTER, DIM);
    dm_text(dc, "Keys: arrows, Tab, Enter, Esc     Pad: d-pad, L1 / R1, Cross, Circle",
            pad, (int)H - (int)(30 * sc), w0, (int)(20 * sc), DT_CENTER, DIM);
    }
    SelectObject(dc, of);
    DeleteObject(ft); DeleteObject(fr); DeleteObject(fs); DeleteObject(fa);
    GdiFlush();

    if (s_dmg) { extern void dmg_end(void); dmg_end(); return 1; }   /* the canvas is premultiplied already */
    /* key colour -> transparent; everything else opaque at the panel's alpha */
    const u32 a = 242;
    for (u32 i = 0; i < W * H; i++) {
        u32 p = s_dm.mbits[i] & 0xFFFFFFu;
        if (p == 0xFF00FFu) { s_dm.mbits[i] = 0; continue; }
        u32 b = p & 255, g = (p >> 8) & 255, r = (p >> 16) & 255;
        s_dm.mbits[i] = (a << 24) | ((r * a / 255) << 16) | ((g * a / 255) << 8) | (b * a / 255);
    }
    return 1;
}

/* ---- toast: a one-line message over the game for a moment. Drawn like the menu (GDI into the menu DIB, uploaded into the menu texture), so it only shows
 * while the menu is closed; the menu is redrawn when it opens again. Any thread may call rsx_osd_toast. */
static SRWLOCK s_toast_lock = SRWLOCK_INIT;
static char s_toast_text[192];
static volatile LONG s_toast_ver;
static volatile ULONGLONG s_toast_until;
static LONG s_toast_drawn_ver = -1;
static int s_toast_drawn_sc;

void rsx_osd_toast(const char* text, unsigned ms)
{
    AcquireSRWLockExclusive(&s_toast_lock);
    snprintf(s_toast_text, sizeof s_toast_text, "%s", text ? text : "");
    s_toast_until = GetTickCount64() + ms;
    ReleaseSRWLockExclusive(&s_toast_lock);
    InterlockedIncrement(&s_toast_ver);
}

/* ---- the game's own menu font for on-screen text: osd_font.bin, exported from data/font/multibyte_a by
 * a separate tool; optional. "BOZF" u32 ver, u16 baseline, u16 cap height,
 * u32 n, n x {u32 code, u16 w, h, i16 xoff, yoff (from the line top), u16 adv, pad, u32 alpha offset}, alpha bytes.
 * Loaded by rsx_osd_font_load (at start); without it the toast falls back to a Windows font. */
#pragma pack(push, 1)
typedef struct { u32 code; u16 w, h; short xo, yo; u16 adv, pad; u32 off; } osd_glyph;
#pragma pack(pop)
static u8* s_of_file; static const osd_glyph* s_of_g; static u32 s_of_n; static const u8* s_of_a;
static int s_of_base = 34, s_of_cap = 19;
static int s_of_premul;                     /* of_draw blends "over" into a premultiplied canvas (Outfits panel) */

/* premultiplied "over" of straight colour (r,g,b) with alpha a (0..255) onto canvas pixel *d (0xAARRGGBB) */
static void pk_over(u32* d, int r, int g, int b, int a)
{
    if (a <= 0) return;
    const u32 inv = 255u - (u32)a, D = *d;
    const u32 da = D >> 24, dr = (D >> 16) & 255, dg = (D >> 8) & 255, db = D & 255;
    const u32 oa = (u32)a + da * inv / 255u;
    const u32 orr = (u32)(r * a) / 255u + dr * inv / 255u, og = (u32)(g * a) / 255u + dg * inv / 255u;
    const u32 ob = (u32)(b * a) / 255u + db * inv / 255u;
    *d = ((oa > 255 ? 255 : oa) << 24) | ((orr > 255 ? 255 : orr) << 16) | ((og > 255 ? 255 : og) << 8) | (ob > 255 ? 255 : ob);
}

void rsx_osd_font_load(const char* path)
{
    FILE* f = path ? fopen(path, "rb") : NULL;
    if (!f) { printf("[DISPLAY] osd font: %s not found (Windows font used)\n", path ? path : "-"); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8* b = (u8*)malloc(n > 0 ? (size_t)n : 1);
    if (!b || n < 16 || fread(b, 1, (size_t)n, f) != (size_t)n || memcmp(b, "BOZF", 4)) { fclose(f); free(b); return; }
    fclose(f);
    u32 cnt; memcpy(&cnt, b + 12, 4);
    if (16 + (size_t)cnt * sizeof(osd_glyph) > (size_t)n) { free(b); return; }
    u16 base, cap; memcpy(&base, b + 8, 2); memcpy(&cap, b + 10, 2);
    s_of_base = base; s_of_cap = cap ? cap : 19;
    s_of_g = (const osd_glyph*)(b + 16); s_of_n = cnt; s_of_a = b + 16 + cnt * sizeof(osd_glyph); s_of_file = b;
    printf("[DISPLAY] osd font: %u glyphs (game menu font)\n", cnt);
}

static const osd_glyph* of_find(u32 c)
{
    for (u32 i = 0; i < s_of_n; i++) if (s_of_g[i].code == c) return &s_of_g[i];
    return NULL;
}

/* next code point of a UTF-8 string (Latin-1 bytes pass through) */
static u32 of_next(const char** p)
{
    const u8* s = (const u8*)*p; u32 c = *s++;
    if (c >= 0xE0 && (s[0] & 0xC0) == 0x80 && (s[1] & 0xC0) == 0x80) { c = ((c & 15) << 12) | ((s[0] & 63) << 6) | (s[1] & 63); s += 2; }
    else if (c >= 0xC0 && (s[0] & 0xC0) == 0x80) { c = ((c & 31) << 6) | (s[0] & 63); s += 1; }
    *p = (const char*)s; return c;
}

/* width in pixels of s with capitals `cap` pixels tall */
static int of_width(const char* s, float cap)
{
    const float k = cap / (float)s_of_cap; float w = 0;
    while (*s) { const osd_glyph* g = of_find(of_next(&s)); w += g ? g->adv * k : cap * 0.5f; }
    return (int)(w + 0.5f);
}

/* draw s into the toast bitmap (s_dm.mbits, 0x00RRGGBB) at x, baseline y, capitals `cap` px tall, colour col;
 * nothing right of maxx */
static void of_draw(int x, int ybase, const char* s, float cap, COLORREF col, int maxx)
{
    const float k = cap / (float)s_of_cap;
    const int W = (int)s_dm.mw, H = (int)s_dm.mh;
    const int cr = GetRValue(col), cg = GetGValue(col), cb = GetBValue(col);
    float pen = (float)x;
    while (*s) {
        const osd_glyph* g = of_find(of_next(&s));
        if (!g) { pen += cap * 0.5f; continue; }
        const float gx = pen + g->xo * k, gy = (float)ybase - (s_of_base - g->yo) * k;
        const int x0 = (int)gx, y0 = (int)gy, x1 = (int)(gx + g->w * k + 1.f), y1 = (int)(gy + g->h * k + 1.f);
        const u8* A = s_of_a + g->off;
        for (int py = y0 < 0 ? 0 : y0; py < y1 && py < H; py++)
            for (int px = x0 < 0 ? 0 : x0; px < x1 && px < W && px < maxx; px++) {
                /* bilinear alpha at the pixel centre */
                const float u = ((float)px + 0.5f - gx) / k - 0.5f, v = ((float)py + 0.5f - gy) / k - 0.5f;
                const int iu = (int)floorf(u), iv = (int)floorf(v); const float fu = u - iu, fv = v - iv;
                float a = 0;
                for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
                    const int sx = iu + dx, sy = iv + dy;
                    if (sx < 0 || sy < 0 || sx >= g->w || sy >= g->h) continue;
                    a += A[sy * g->w + sx] * (dx ? fu : 1.f - fu) * (dy ? fv : 1.f - fv);
                }
                if (a <= 0.5f) continue;
                const int ai = a > 255.f ? 255 : (int)a;
                u32* d = &s_dm.mbits[py * W + px];
                if (s_of_premul) { pk_over(d, cr, cg, cb, ai); continue; }   /* Outfits panel: premultiplied canvas */
                const int r = (int)((*d >> 16) & 255), gg = (int)((*d >> 8) & 255), bb = (int)(*d & 255);
                *d = ((u32)(r + (cr - r) * ai / 255) << 16) | ((u32)(gg + (cg - gg) * ai / 255) << 8) |
                     (u32)(bb + (cb - bb) * ai / 255);
            }
        pen += g->adv * k;
    }
}

static int dm_draw_toast(float sc)
{
    char text[192];
    AcquireSRWLockShared(&s_toast_lock); memcpy(text, s_toast_text, sizeof text); ReleaseSRWLockShared(&s_toast_lock);
    const u32 W = (u32)(440 * sc + 0.5f), H = (u32)(44 * sc + 0.5f);
    if (W != s_dm.mw || H != s_dm.mh || !s_dm.mdc) {
        if (s_dm.mbmp) DeleteObject(s_dm.mbmp);
        if (!s_dm.mdc) s_dm.mdc = CreateCompatibleDC(NULL);
        BITMAPINFO bi; memset(&bi, 0, sizeof bi);
        bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = (LONG)W;
        bi.bmiHeader.biHeight = -(LONG)H; bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32;
        void* bits = NULL;
        s_dm.mbmp = CreateDIBSection(s_dm.mdc, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
        if (!s_dm.mbmp) { s_dm.mw = s_dm.mh = 0; return 0; }
        SelectObject(s_dm.mdc, s_dm.mbmp);
        s_dm.mbits = (u32*)bits; s_dm.mw = W; s_dm.mh = H;
    }
    HDC dc = s_dm.mdc;
    GdiFlush();
    /* the game's own select-screen panels: dark navy, thin teal frame, bright cyan corner brackets and accent bar,
     * cyan labels, cream-yellow values, grey button pills (colours sampled from the character grid / info panel) */
    const COLORREF NAVY_L = RGB(14, 34, 56), NAVY_R = RGB(6, 14, 24), FRAME = RGB(11, 130, 145);
    const COLORREF CYAN = RGB(13, 208, 220), LABEL = RGB(67, 210, 227), VALUE = RGB(255, 251, 187);
    const COLORREF WHITE = RGB(240, 244, 248), PILL = RGB(50, 54, 62), PILL_EDGE = RGB(128, 132, 140);
    const int iw = (int)W, ih = (int)H, t2 = sc < 1.25f ? 2 : 3;
    for (int x = 0; x < iw; x += 2) {                                   /* left-to-right navy gradient */
        const float f = (float)x / (float)(iw > 1 ? iw - 1 : 1);
        const COLORREF c = RGB((int)(GetRValue(NAVY_L) + (GetRValue(NAVY_R) - GetRValue(NAVY_L)) * f),
                               (int)(GetGValue(NAVY_L) + (GetGValue(NAVY_R) - GetGValue(NAVY_L)) * f),
                               (int)(GetBValue(NAVY_L) + (GetBValue(NAVY_R) - GetBValue(NAVY_L)) * f));
        dm_fill(dc, x, 0, 2, ih, c);
    }
    dm_fill(dc, 0, 0, iw, 1, FRAME); dm_fill(dc, 0, ih - 1, iw, 1, FRAME);
    dm_fill(dc, 0, 0, 1, ih, FRAME); dm_fill(dc, iw - 1, 0, 1, ih, FRAME);
    { const int L = (int)(12 * sc);                                      /* corner brackets */
      dm_fill(dc, 0, 0, L, t2, CYAN); dm_fill(dc, 0, 0, t2, L, CYAN);
      dm_fill(dc, iw - L, 0, L, t2, CYAN); dm_fill(dc, iw - t2, 0, t2, L, CYAN);
      dm_fill(dc, 0, ih - t2, L, t2, CYAN); dm_fill(dc, 0, ih - L, t2, L, CYAN);
      dm_fill(dc, iw - L, ih - t2, L, t2, CYAN); dm_fill(dc, iw - t2, ih - L, t2, L, CYAN); }
    dm_fill(dc, (int)(18 * sc), ih - t2, (int)(iw * 0.45f), t2, CYAN);  /* accent bar along the bottom */
    SetBkMode(dc, TRANSPARENT);

    /* text: "LABEL \t VALUE \t BUTTON \t HINT" (any part may be missing; no tab = one centred line) */
    char* part[4] = { text, NULL, NULL, NULL };
    for (int i = 1; i < 4; i++) { char* t = part[i - 1] ? strchr(part[i - 1], '\t') : NULL; if (t) { *t = 0; part[i] = t + 1; } }
    HFONT fl = CreateFontA(-(int)(17 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Bahnschrift SemiBold");
    HFONT fv = CreateFontA(-(int)(22 * sc), 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Bahnschrift SemiBold");
    HFONT fb = CreateFontA(-(int)(13 * sc), 0, 0, 0, FW_BOLD, 0, 0, 0, DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
                           ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");
    HGDIOBJ of = SelectObject(dc, fl);
    const int pad = (int)(16 * sc), gap = (int)(12 * sc);
    if (s_of_n) {
        /* the game's menu font (osd_font.bin); shapes with GDI first, then the glyphs over them */
        const float capL = 12.5f * sc, capV = 15.f * sc, capB = 10.5f * sc;
        const int yb = ih / 2 + (int)(capL * 0.5f + 0.5f), ybV = ih / 2 + (int)(capV * 0.5f + 0.5f);
        const int ybB = ih / 2 + (int)(capB * 0.5f + 0.5f);
        int right = iw - pad, hx = -1, bx = -1, lx = pad, vx = -1;
        if (!part[1]) {
            const int w = of_width(part[0], capV);
            GdiFlush();
            of_draw((iw - w) / 2, ybV, part[0], capV, WHITE, iw - pad);
        } else {
            if (part[3] && *part[3]) { const int w = of_width(part[3], capL); hx = right - w; right = hx - (int)(6 * sc); }
            if (part[2] && *part[2]) {
                const int bw = of_width(part[2], capB), pw = bw + (int)(12 * sc), ph = (int)(19 * sc), py = (ih - ph) / 2;
                HBRUSH b = CreateSolidBrush(PILL); HPEN p = CreatePen(PS_SOLID, 1, PILL_EDGE);
                HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
                RoundRect(dc, right - pw, py, right, py + ph, (int)(6 * sc), (int)(6 * sc));
                SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(b); DeleteObject(p);
                bx = right - pw + (pw - bw) / 2; right -= pw + gap;
            }
            vx = lx + of_width(part[0], capL) + gap;
            dm_fill(dc, vx - gap / 2 - 1, ih / 4, 1, ih / 2, FRAME);           /* divider */
            GdiFlush();
            of_draw(lx, yb, part[0], capL, LABEL, iw);
            if (right > vx) of_draw(vx, ybV, part[1], capV, VALUE, right);
            if (bx >= 0) of_draw(bx, ybB, part[2], capB, WHITE, iw);
            if (hx >= 0) of_draw(hx, yb, part[3], capL, WHITE, iw);
        }
    } else if (!part[1]) {
        SelectObject(dc, fv);
        dm_text(dc, part[0], pad, 0, iw - 2 * pad, ih, DT_CENTER | DT_END_ELLIPSIS, WHITE);
    } else {
        SIZE sz;
        /* right side first: [BUTTON] HINT */
        int right = iw - pad;
        if (part[3] && *part[3]) {
            SelectObject(dc, fl); GetTextExtentPoint32A(dc, part[3], (int)strlen(part[3]), &sz);
            dm_text(dc, part[3], right - sz.cx, 0, sz.cx + 2, ih, DT_LEFT, WHITE);
            right -= sz.cx + (int)(6 * sc);
        }
        if (part[2] && *part[2]) {
            SelectObject(dc, fb); GetTextExtentPoint32A(dc, part[2], (int)strlen(part[2]), &sz);
            const int pw = sz.cx + (int)(12 * sc), ph = (int)(19 * sc), py = (ih - ph) / 2;
            HBRUSH b = CreateSolidBrush(PILL); HPEN p = CreatePen(PS_SOLID, 1, PILL_EDGE);
            HGDIOBJ ob = SelectObject(dc, b), op = SelectObject(dc, p);
            RoundRect(dc, right - pw, py, right, py + ph, (int)(6 * sc), (int)(6 * sc));
            SelectObject(dc, ob); SelectObject(dc, op); DeleteObject(b); DeleteObject(p);
            dm_text(dc, part[2], right - pw, py, pw, ph, DT_CENTER, WHITE);
            right -= pw + gap;
        }
        /* left side: LABEL  VALUE */
        int x = pad;
        SelectObject(dc, fl); GetTextExtentPoint32A(dc, part[0], (int)strlen(part[0]), &sz);
        dm_text(dc, part[0], x, 0, sz.cx + 2, ih, DT_LEFT, LABEL);
        x += sz.cx + gap;
        dm_fill(dc, x - gap / 2 - 1, ih / 4, 1, ih / 2, FRAME);          /* divider */
        SelectObject(dc, fv);
        if (right > x) dm_text(dc, part[1], x, 0, right - x, ih, DT_LEFT | DT_END_ELLIPSIS, VALUE);
    }
    SelectObject(dc, of); DeleteObject(fl); DeleteObject(fv); DeleteObject(fb);
    GdiFlush();
    /* panel slightly see-through like the game's (navy pixels), frame, text and accents opaque */
    for (u32 i = 0; i < W * H; i++) {
        u32 p = s_dm.mbits[i] & 0xFFFFFFu;
        if (p == 0xFF00FFu) { s_dm.mbits[i] = 0; continue; }
        u32 b = p & 255, g = (p >> 8) & 255, r = (p >> 16) & 255;
        const u32 a = (r + g + b) > 150 ? 255u : 215u;
        s_dm.mbits[i] = (a << 24) | ((r * a / 255) << 16) | ((g * a / 255) << 8) | (b * a / 255);
    }
    return 1;
}

/* ---- menu pieces: osd_ui.bin ("BOZU" u32 ver, u32 n, n x {char name[48], u16 w, h, u32 offset}, RGBA
 * straight alpha), exported from the player's own data. Optional: without it the menu is plain shapes + text. */
#pragma pack(push, 1)
typedef struct { char name[48]; u16 w, h; u32 off; } osd_ui_rec;
#pragma pack(pop)
static u8* s_ui_file; static size_t s_ui_size; static const osd_ui_rec* s_ui_r; static u32 s_ui_n;

void rsx_osd_ui_load(const char* path)
{
    FILE* f = path ? fopen(path, "rb") : NULL;
    if (!f) { printf("[DISPLAY] osd ui: %s not found (panel drawn without the game's pieces)\n", path ? path : "-"); return; }
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    u8* b = (u8*)malloc(n > 0 ? (size_t)n : 1);
    if (!b || n < 12 || fread(b, 1, (size_t)n, f) != (size_t)n || memcmp(b, "BOZU", 4)) { fclose(f); free(b); return; }
    fclose(f);
    u32 cnt; memcpy(&cnt, b + 8, 4);
    if (12 + (size_t)cnt * sizeof(osd_ui_rec) > (size_t)n) { free(b); return; }
    const osd_ui_rec* r = (const osd_ui_rec*)(b + 12);
    for (u32 i = 0; i < cnt; i++)
        if ((size_t)r[i].off + (size_t)r[i].w * r[i].h * 4 > (size_t)n) { free(b); return; }
    s_ui_file = b; s_ui_size = (size_t)n; s_ui_r = r; s_ui_n = cnt;
    printf("[DISPLAY] osd ui: %u pieces of the game's menus\n", cnt);
}

static const osd_ui_rec* ui_find(const char* name)
{
    for (u32 i = 0; i < s_ui_n; i++) if (!strncmp(s_ui_r[i].name, name, 47)) return &s_ui_r[i];
    return NULL;
}

/* bilinear blit of piece r into the premultiplied canvas: dest box (x, y, w, h), optional mirror, alpha mul 0..1 */
static void ui_blit(const osd_ui_rec* r, float x, float y, float w, float h, int flipx, float mul)
{
    if (!r || w < 1 || h < 1) return;
    const int W = (int)s_dm.mw, H = (int)s_dm.mh;
    const u8* src = s_ui_file + r->off;
    const int sw = r->w, sh = r->h;
    const float kx = (float)sw / w, ky = (float)sh / h;
    for (int py = (int)y < 0 ? 0 : (int)y; py < (int)(y + h + 1) && py < H; py++)
        for (int px = (int)x < 0 ? 0 : (int)x; px < (int)(x + w + 1) && px < W; px++) {
            float u = ((float)px + 0.5f - x) * kx - 0.5f, v = ((float)py + 0.5f - y) * ky - 0.5f;
            if (u < -0.5f || v < -0.5f || u > sw - 0.5f || v > sh - 0.5f) continue;
            if (flipx) u = (float)(sw - 1) - u;
            const int iu = (int)floorf(u), iv = (int)floorf(v); const float fu = u - iu, fv = v - iv;
            float c[4] = {0, 0, 0, 0};       /* premultiplied accumulation */
            for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
                int sx = iu + dx, sy = iv + dy;
                if (sx < 0) sx = 0; if (sy < 0) sy = 0; if (sx >= sw) sx = sw - 1; if (sy >= sh) sy = sh - 1;
                const u8* p = src + ((size_t)sy * sw + sx) * 4;
                const float wgt = (dx ? fu : 1.f - fu) * (dy ? fv : 1.f - fv), a = p[3] / 255.f;
                c[0] += p[0] * a * wgt; c[1] += p[1] * a * wgt; c[2] += p[2] * a * wgt; c[3] += p[3] * wgt;
            }
            const float a = c[3] * mul;
            if (a < 0.5f) continue;
            const float ia = 255.f / c[3];
            pk_over(&s_dm.mbits[py * W + px], (int)(c[0] * ia + 0.5f), (int)(c[1] * ia + 0.5f), (int)(c[2] * ia + 0.5f),
                    a > 255.f ? 255 : (int)a);
        }
}

static void pk_fill(int x, int y, int w, int h, int r, int g, int b, int a)
{
    const int W = (int)s_dm.mw, H = (int)s_dm.mh;
    for (int py = y < 0 ? 0 : y; py < y + h && py < H; py++)
        for (int px = x < 0 ? 0 : x; px < x + w && px < W; px++) pk_over(&s_dm.mbits[py * W + px], r, g, b, a);
}

/* ---- F9 menu in the game's look (QoL 2026-11-23). Pieces from osd_ui.bin (tools/osd_ui.py v2): "win" (the
 * dialog window, nine-sliced with tiled edges/body so the scanlines stay crisp), "btn_y" / "btn_b" (the dialog's
 * yellow / blue buttons: the atlas holds their LEFT half, the right cap is the left one mirrored), "hline",
 * "icon_q", "arrow" / "arrow_b", "btn_cross" / "btn_circle". Text: the game's menu font (osd_font.bin). The font
 * and pieces are loaded here too when nothing loaded them yet. */
static HFONT s_dmg_font[4]; static float s_dmg_cap[4];
static int s_dmg_hl[4] = { -1, -1, 0, 0 };   /* the last yellow (chosen) button: text on it is drawn white */
static int s_dmg_bl[4] = { -1, -1, 0, 0 };   /* the last blue button */
static const COLORREF DMG_SEL = RGB(58, 46, 22), DMG_ROW = RGB(30, 34, 50), DMG_ACC = RGB(255, 168, 40),
                      DMG_TAB = RGB(26, 29, 42), DMG_TABON = RGB(46, 40, 26), DMG_DIM = RGB(130, 136, 155),
                      DMG_TXT = RGB(235, 238, 245);

static void dmg_load_assets(void)
{
    static int tried; if (tried) return; tried = 1;
    char base[MAX_PATH] = "";
    const char* e = getenv("BOZ_MOD_MERGED");
    if (e && *e) snprintf(base, sizeof base, "%s", e);
    else { char p[MAX_PATH]; DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
           if (n && n < MAX_PATH) { for (int up = 0; up < 3; up++) { char* sl = strrchr(p, '\\'); if (sl) *sl = 0; }
                                    snprintf(base, sizeof base, "%s\\mods_merged", p); } }
    if (!base[0]) return;
    char fp[MAX_PATH + 32];
    if (!s_of_n) { snprintf(fp, sizeof fp, "%s\\osd_font.bin", base); rsx_osd_font_load(fp); }
    if (!ui_find("win")) { snprintf(fp, sizeof fp, "%s\\osd_ui.bin", base); if (!s_ui_n) rsx_osd_ui_load(fp);
        else if (GetFileAttributesA(fp) != INVALID_FILE_ATTRIBUTES) { /* an older file is loaded: the newer has "win" */
            u8* keep = s_ui_file; const osd_ui_rec* kr = s_ui_r; u32 kn = s_ui_n; size_t ks = s_ui_size;
            s_ui_n = 0; rsx_osd_ui_load(fp);
            if (!ui_find("win")) { s_ui_file = keep; s_ui_r = kr; s_ui_n = kn; s_ui_size = ks; } } }
}

/* source-rect blit (nearest when `nearest`, else bilinear inside the rect), optional mirror */
static void dmg_blit(const osd_ui_rec* r, float sx, float sy, float sw, float sh, float x, float y, float w, float h,
                     int flipx, int nearest)
{
    if (!r || w < 1 || h < 1) return;
    const int W = (int)s_dm.mw, H = (int)s_dm.mh, RW = r->w, RH = r->h;
    const u8* src = s_ui_file + r->off;
    for (int py = (int)y < 0 ? 0 : (int)y; py < (int)(y + h) && py < H; py++)
        for (int px = (int)x < 0 ? 0 : (int)x; px < (int)(x + w) && px < W; px++) {
            float fx = ((float)px + 0.5f - x) / w, fy = ((float)py + 0.5f - y) / h;
            if (flipx) fx = 1.f - fx;
            float u = sx + fx * sw - 0.5f, v = sy + fy * sh - 0.5f;
            int r0, g0, b0, a0;
            if (nearest) {
                int iu = (int)(u + 0.5f), iv = (int)(v + 0.5f);
                if (iu < 0) iu = 0; if (iv < 0) iv = 0; if (iu >= RW) iu = RW - 1; if (iv >= RH) iv = RH - 1;
                const u8* q = src + ((size_t)iv * RW + iu) * 4; r0 = q[0]; g0 = q[1]; b0 = q[2]; a0 = q[3];
            } else {
                const float lo_u = sx, hi_u = sx + sw - 1, lo_v = sy, hi_v = sy + sh - 1;
                const int iu = (int)floorf(u), iv = (int)floorf(v); const float fu = u - iu, fv = v - iv;
                float c[4] = { 0, 0, 0, 0 };
                for (int dy = 0; dy < 2; dy++) for (int dx = 0; dx < 2; dx++) {
                    float su = (float)(iu + dx), sv = (float)(iv + dy);
                    if (su < lo_u) su = lo_u; if (su > hi_u) su = hi_u; if (sv < lo_v) sv = lo_v; if (sv > hi_v) sv = hi_v;
                    const u8* q = src + ((size_t)sv * RW + (size_t)su) * 4;
                    const float wg = (dx ? fu : 1.f - fu) * (dy ? fv : 1.f - fv), a = q[3] / 255.f;
                    c[0] += q[0] * a * wg; c[1] += q[1] * a * wg; c[2] += q[2] * a * wg; c[3] += q[3] * wg;
                }
                if (c[3] < 0.5f) continue;
                const float ia = 255.f / c[3];
                r0 = (int)(c[0] * ia + 0.5f); g0 = (int)(c[1] * ia + 0.5f); b0 = (int)(c[2] * ia + 0.5f); a0 = (int)c[3];
            }
            if (a0 <= 0) continue;
            pk_over(&s_dm.mbits[py * W + px], r0 > 255 ? 255 : r0, g0 > 255 ? 255 : g0, b0 > 255 ? 255 : b0, a0 > 255 ? 255 : a0);
        }
}

/* a dialog button stretched to w x h (left cap, middle, mirrored left cap) */
static void dmg_button(const char* piece, int x, int y, int w, int h)
{
    const osd_ui_rec* r = ui_find(piece); if (!r) return;
    const float e = 12.f, k = (float)h / r->h, E = e * k;
    dmg_blit(r, 0, 0, e, (float)r->h, (float)x, (float)y, E, (float)h, 0, 0);
    dmg_blit(r, 0, 0, e, (float)r->h, (float)(x + w) - E, (float)y, E, (float)h, 1, 0);
    dmg_blit(r, e, 0, (float)r->w - e - 2.f, (float)r->h, (float)x + E, (float)y, (float)w - 2 * E, (float)h, 0, 0);
}

int dmg_begin(float sc)
{
    static int classic = -1; if (classic < 0) { const char* e = getenv("BOZ_MENU_CLASSIC"); classic = e && *e == '1'; }
    if (classic) return 0;
    dmg_load_assets();
    const osd_ui_rec* win = ui_find("win");
    if (!s_of_n || !win || !ui_find("btn_y") || !ui_find("btn_b")) return 0;
    const int W = (int)s_dm.mw, H = (int)s_dm.mh;
    memset(s_dm.mbits, 0, (size_t)W * H * 4);
    s_of_premul = 1;
    s_dmg_hl[0] = s_dmg_bl[0] = -1;
    /* the window: corners scaled, edges and body tiled (6 source px: the scanlines repeat every 3) */
    const float I = 44.f, k = sc; const int D = (int)(I * k);
    const int SW = win->w, SH = win->h; const u8* src = s_ui_file + win->off;
    for (int py = 0; py < H; py++) {
        float sy;
        if (py < D) sy = py / k; else if (py >= H - D) sy = SH - (H - py) / k;
        else sy = I + fmodf((py - D) / k, 6.f);
        int iv = (int)sy; if (iv < 0) iv = 0; if (iv >= SH) iv = SH - 1;
        for (int px = 0; px < W; px++) {
            float sx;
            if (px < D) sx = px / k; else if (px >= W - D) sx = SW - (W - px) / k;
            else sx = I + fmodf((px - D) / k, 6.f);
            int iu = (int)sx; if (iu < 0) iu = 0; if (iu >= SW) iu = SW - 1;
            const u8* q = src + ((size_t)iv * SW + iu) * 4;
            if (q[3]) pk_over(&s_dm.mbits[py * W + px], q[0], q[1], q[2], q[3]);
        }
    }
    return 1;
}

void dmg_fonts(HFONT ft, HFONT fr, HFONT fs, HFONT fa, float sc)
{
    s_dmg_font[0] = ft; s_dmg_cap[0] = 19.f * sc;     /* title */
    s_dmg_font[1] = fr; s_dmg_cap[1] = 13.5f * sc;    /* rows, tabs */
    s_dmg_font[2] = fs; s_dmg_cap[2] = 10.5f * sc;    /* small lines */
    s_dmg_font[3] = fa; s_dmg_cap[3] = 14.f * sc;     /* < > */
}

void dmg_header(float sc, int pad, int w0)
{
    const osd_ui_rec* q = ui_find("icon_q");
    if (q) dmg_blit(q, 0, 0, (float)q->w, (float)q->h, (float)pad, 21.f * sc, 30.f * sc, 30.f * sc, 0, 0);
    const osd_ui_rec* l = ui_find("hline");
    if (l) dmg_blit(l, 0, 0, (float)l->w, (float)l->h, (float)pad, 55.f * sc, (float)w0, 5.f * sc, 0, 0);
}

void dmg_hints(float sc, int W, int H)
{
    const char* t1 = "Select"; const char* t2 = "Back"; const char* t3 = "L1 / R1  Tabs      F9  Close";
    const float cap = 10.5f * sc, ic = 20.f * sc, g = 6.f * sc, sp = 26.f * sc;
    const int w = (int)(ic + g + of_width(t1, cap) + sp + ic + g + of_width(t2, cap) + sp + of_width(t3, cap));
    float x = (float)(W - w) / 2.f; const float y = H - 48.f * sc, base   /* bottom H-28: above the frame's border (11-19 px in) */ = y + ic / 2.f + cap / 2.f;
    const COLORREF c = RGB(215, 228, 238);
    const osd_ui_rec* bx = ui_find("btn_cross"); const osd_ui_rec* bo = ui_find("btn_circle");
    if (bx) dmg_blit(bx, 0, 0, (float)bx->w, (float)bx->h, x, y, ic, ic, 0, 0);
    x += ic + g; of_draw((int)x, (int)base, t1, cap, c, W); x += of_width(t1, cap) + sp;
    if (bo) dmg_blit(bo, 0, 0, (float)bo->w, (float)bo->h, x, y, ic, ic, 0, 0);
    x += ic + g; of_draw((int)x, (int)base, t2, cap, c, W); x += of_width(t2, cap) + sp;
    of_draw((int)x, (int)base, t3, cap, c, W);
}

void dmg_end(void) { s_of_premul = 0; s_dmg = 0; }

static void dmg_fill(int x, int y, int w, int h, COLORREF c)
{
    if (c == DMG_SEL || c == DMG_TABON) {           /* the chosen row / tab: the yellow dialog button */
        dmg_button("btn_y", x, y, w, h); s_dmg_hl[0] = x; s_dmg_hl[1] = y; s_dmg_hl[2] = w; s_dmg_hl[3] = h; return;
    }
    if (c == DMG_TAB) { dmg_button("btn_b", x, y, w, h); s_dmg_bl[0] = x; s_dmg_bl[1] = y; s_dmg_bl[2] = w; s_dmg_bl[3] = h; return; }
    if (c == DMG_ACC && (w <= 8 || h <= 8)) return;   /* old accent bars: the yellow button marks the choice now */
    if (c == DMG_ROW) { pk_fill(x, y, w, h, 8, 46, 58, 175); return; }
    pk_fill(x, y, w, h, GetRValue(c), GetGValue(c), GetBValue(c), 255);
}

static int dmg_in(const int* r, int x, int y) { return r[0] >= 0 && x >= r[0] && y >= r[1] && x < r[0] + r[2] && y < r[1] + r[3]; }

static void dmg_text(HDC dc, const char* s, int x, int y, int w, int h, UINT fmt, COLORREF col)
{
    if (!s || !*s) return;
    float cap = s_dmg_cap[1];
    const HGDIOBJ cur = GetCurrentObject(dc, OBJ_FONT);
    for (int i = 0; i < 4; i++) if (cur == s_dmg_font[i]) cap = s_dmg_cap[i];
    const int cx = x + w / 2, cy = y + h / 2;
    const int on_hl = dmg_in(s_dmg_hl, cx, cy), on_bl = dmg_in(s_dmg_bl, cx, cy);
    if (cur == s_dmg_font[3] && (!strcmp(s, "<") || !strcmp(s, ">"))) {   /* the dialog's arrows */
        const osd_ui_rec* a = ui_find(col == DMG_ACC && !on_hl ? "arrow" : "arrow_b");
        if (a) { const float aw = 14.f * cap / 14.f, ah = aw * a->h / a->w;
                 dmg_blit(a, 0, 0, (float)a->w, (float)a->h, cx - aw / 2, cy - ah / 2, aw, ah, s[0] == '<', 0); }
        return;
    }
    COLORREF c = col;
    if (on_hl) c = RGB(255, 255, 255);                  /* white on the yellow button, as the game's dialogs */
    else if (col == DMG_ACC) c = RGB(255, 214, 64);     /* the game's yellow */
    else if (col == DMG_DIM) c = on_bl ? RGB(222, 234, 244) : RGB(150, 172, 186);
    else if (col == DMG_TXT) c = RGB(236, 242, 248);
    const int tw = of_width(s, cap);
    int tx = x;
    if (fmt & DT_CENTER) tx = x + (w - tw) / 2; else if (fmt & DT_RIGHT) tx = x + w - tw;
    of_draw(tx, (int)(cy + cap / 2.f), s, cap, c, x + w);
}

/* a pill switch with soft edges: green with the knob right = on, grey with the knob left = off */
static void dmg_toggle(int x, int y, int w, int h, int on)
{
    const int W = (int)s_dm.mw, H = (int)s_dm.mh;
    const float r = h / 2.f, cy = y + r, ax = x + r, bx = x + w - r;
    const float m = h / 6.f, kr = r - m, kx = on ? bx : ax;
    for (int py = y - 1; py <= y + h + 1; py++) for (int px = x - 1; px <= x + w + 1; px++) {
        if (px < 0 || py < 0 || px >= W || py >= H) continue;
        const float fx = px + 0.5f, fy = py + 0.5f;
        const float qx = fx < ax ? ax : fx > bx ? bx : fx;
        const float d = sqrtf((fx - qx) * (fx - qx) + (fy - cy) * (fy - cy));
        float a = r + 0.5f - d; if (a <= 0) continue; if (a > 1) a = 1;
        u32* p = &s_dm.mbits[py * W + px];
        if (on) pk_over(p, 27, 217, 106, (int)(a * 255)); else pk_over(p, 62, 70, 88, (int)(a * 255));
        const float dk = sqrtf((fx - kx) * (fx - kx) + (fy - cy) * (fy - cy));
        float ka = kr + 0.5f - dk; if (ka <= 0) continue; if (ka > 1) ka = 1;
        if (on) pk_over(p, 14, 16, 24, (int)(ka * 255)); else pk_over(p, 186, 192, 206, (int)(ka * 255));
    }
}

#define PK_MAX 24
/* ---- D3D12 objects for the output pass -------------------------------- */

static int dm_get_buffers(void)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;
    s_dm.rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.rtv, &h);
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (FAILED(s_d3d.swap_chain->lpVtbl->GetBuffer(s_d3d.swap_chain, i, &IID_ID3D12Resource,
                                                       (void**)&s_dm.sb[i]))) return 0;
        s_d3d.device->lpVtbl->CreateRenderTargetView(s_d3d.device, s_dm.sb[i], NULL, h);
        h.ptr += s_dm.rtv_inc;
    }
    return 1;
}

/* Called by init_d3d12 instead of taking the swap chain's buffers: makes the
 * game's own display-size images (render_targets[]) and the output pass. */
static int dm_init_d3d(u32 width, u32 height)
{
    ID3D12Device* dev = s_d3d.device;
    HRESULT hr;
    s_dm.offscreen = getenv("PS3_WINDOW_OFFSCREEN") != NULL;
    s_dm.sw = width; s_dm.sh = height;
    dm_ini_path();
    dm_load();
    s_rs100 = s_dm.cur.rscale;              /* fixed for this run */
    if (s_rs100 != 100) {                    /* fragment shaders read WPOS in guest pixels */
        extern const char* g_rsx_wpos_expr;
        static char wexpr[96];
        snprintf(wexpr, sizeof wexpr, "float4(input.position.xy * %.9g, input.position.zw)", 100.0 / s_rs100);
        g_rsx_wpos_expr = wexpr;
    }
    s_q_aniso = s_dm.cur.aniso;
    s_dm.gw = (width * (u32)s_rs100 + 50) / 100; s_dm.gh = (height * (u32)s_rs100 + 50) / 100;

    /* game images, created in PRESENT (= COMMON), as the frame code expects */
    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = s_dm.gw; td.Height = s_dm.gh;
    td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_PRESENT, &cv, &IID_ID3D12Resource, (void**)&s_d3d.render_targets[i]);
        if (FAILED(hr) && s_rs100 != 100) {      /* too big for this card: fall back to 1x */
            printf("[DISPLAY] render scale x%.2f failed 0x%08lX: using 1x\n", s_rs100 / 100.0, hr);
            for (u32 k = 0; k < i; k++) { s_d3d.render_targets[k]->lpVtbl->Release(s_d3d.render_targets[k]);
                                          s_d3d.render_targets[k] = NULL; }
            { extern const char* g_rsx_wpos_expr; g_rsx_wpos_expr = NULL; }
            s_rs100 = 100; s_dm.cur.rscale = 100;
            s_dm.gw = width; s_dm.gh = height; td.Width = width; td.Height = height;
            i = (u32)-1; continue;
        }
        if (FAILED(hr)) { printf("[DISPLAY] game image %u failed 0x%08lX\n", i, hr); return -1; }
    }
    /* FXAA result (same size), starts as a shader resource */
    hr = dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
            D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv, &IID_ID3D12Resource, (void**)&s_dm.fx);
    if (FAILED(hr)) { printf("[DISPLAY] FXAA image failed 0x%08lX\n", hr); return -1; }

    D3D12_DESCRIPTOR_HEAP_DESC rd = {0};
    rd.NumDescriptors = FRAME_COUNT + 1; rd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (FAILED(dev->lpVtbl->CreateDescriptorHeap(dev, &rd, &IID_ID3D12DescriptorHeap, (void**)&s_dm.rtv))) return -1;
    s_dm.rtv_inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    if (!dm_get_buffers()) return -1;
    { D3D12_CPU_DESCRIPTOR_HANDLE h; s_dm.rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.rtv, &h);
      h.ptr += (SIZE_T)FRAME_COUNT * s_dm.rtv_inc;
      dev->lpVtbl->CreateRenderTargetView(dev, s_dm.fx, NULL, h); }

    D3D12_DESCRIPTOR_HEAP_DESC sd = {0};
    sd.NumDescriptors = FRAME_COUNT + 2; sd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    sd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(dev->lpVtbl->CreateDescriptorHeap(dev, &sd, &IID_ID3D12DescriptorHeap, (void**)&s_dm.srv))) return -1;
    s_dm.srv_inc = dev->lpVtbl->GetDescriptorHandleIncrementSize(dev, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    { D3D12_CPU_DESCRIPTOR_HANDLE h; s_dm.srv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.srv, &h);
      for (u32 i = 0; i < FRAME_COUNT; i++) {
          D3D12_SHADER_RESOURCE_VIEW_DESC v = {0};
          v.Format = DXGI_FORMAT_R8G8B8A8_UNORM; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
          v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.Texture2D.MipLevels = 1;
          dev->lpVtbl->CreateShaderResourceView(dev, s_d3d.render_targets[i], &v, h);
          h.ptr += s_dm.srv_inc;
      }
      h.ptr += s_dm.srv_inc;                 /* [FRAME_COUNT] = menu, made later */
      { D3D12_SHADER_RESOURCE_VIEW_DESC v = {0};
        v.Format = DXGI_FORMAT_R8G8B8A8_UNORM; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.Texture2D.MipLevels = 1;
        dev->lpVtbl->CreateShaderResourceView(dev, s_dm.fx, &v, h); } }

    /* root signature: 12 root constants (dst rect, uv rect, source size, sharpness), 1 SRV, linear clamp sampler */
    {
        D3D12_DESCRIPTOR_RANGE rg = {0};
        rg.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV; rg.NumDescriptors = 1;
        D3D12_ROOT_PARAMETER rp[2]; memset(rp, 0, sizeof rp);
        rp[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        rp[0].Constants.Num32BitValues = 12; rp[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        rp[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        rp[1].DescriptorTable.NumDescriptorRanges = 1; rp[1].DescriptorTable.pDescriptorRanges = &rg;
        rp[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_STATIC_SAMPLER_DESC ss = {0};
        ss.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        ss.AddressU = ss.AddressV = ss.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        ss.MaxLOD = D3D12_FLOAT32_MAX; ss.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        D3D12_ROOT_SIGNATURE_DESC d = {0};
        d.NumParameters = 2; d.pParameters = rp; d.NumStaticSamplers = 1; d.pStaticSamplers = &ss;
        ID3DBlob *sig = NULL, *err = NULL;
        hr = D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &sig, &err);
        if (err) err->lpVtbl->Release(err);
        if (FAILED(hr)) return -1;
        hr = dev->lpVtbl->CreateRootSignature(dev, 0, sig->lpVtbl->GetBufferPointer(sig),
                sig->lpVtbl->GetBufferSize(sig), &IID_ID3D12RootSignature, (void**)&s_dm.rs);
        sig->lpVtbl->Release(sig);
        if (FAILED(hr)) return -1;
    }
    {
        static const char vs[] =
            "cbuffer c : register(b0) { float4 dst; float4 uv; float4 src; };\n"
            "struct O { float4 p : SV_POSITION; float2 t : TEXCOORD; };\n"
            "O main(uint id : SV_VertexID) { O o; float2 k = float2(id & 1, id >> 1);\n"
            "  o.p = float4(lerp(dst.x, dst.z, k.x), lerp(dst.y, dst.w, k.y), 0, 1);\n"
            "  o.t = float2(lerp(uv.x, uv.z, k.x), lerp(uv.y, uv.w, k.y)); return o; }\n";
        /* common header: src.xy = source size in pixels, src.z = sharpening strength */
#define DM_PS_HEAD \
            "cbuffer c : register(b0) { float4 dst; float4 uv; float4 src; };\n" \
            "Texture2D t0 : register(t0); SamplerState s0 : register(s0);\n" \
            "float3 S(float2 u) { return t0.SampleLevel(s0, u, 0).rgb; }\n" \
            "float L(float3 c) { return dot(c, float3(0.299, 0.587, 0.114)); }\n"
        static const char ps_blit[] = DM_PS_HEAD
            "float4 main(float4 p : SV_POSITION, float2 t : TEXCOORD) : SV_TARGET { return float4(S(t), 1); }\n";
        /* Catmull-Rom (9 bilinear taps), then sharpening limited to the local
         * min/max so edges don't ring. */
        static const char ps_sharp[] = DM_PS_HEAD
            "float4 main(float4 p : SV_POSITION, float2 t : TEXCOORD) : SV_TARGET {\n"
            "  float2 ts = src.xy, rt = 1.0 / ts;\n"
            "  float2 sp = t * ts, t1 = floor(sp - 0.5) + 0.5, f = sp - t1;\n"
            "  float2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));\n"
            "  float2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);\n"
            "  float2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));\n"
            "  float2 w3 = f * f * (-0.5 + 0.5 * f);\n"
            "  float2 w12 = w1 + w2, o12 = w2 / w12;\n"
            "  float2 a = (t1 - 1) * rt, b = (t1 + o12) * rt, d = (t1 + 2) * rt;\n"
            "  float3 c = S(float2(a.x, a.y)) * w0.x * w0.y + S(float2(b.x, a.y)) * w12.x * w0.y + S(float2(d.x, a.y)) * w3.x * w0.y\n"
            "           + S(float2(a.x, b.y)) * w0.x * w12.y + S(float2(b.x, b.y)) * w12.x * w12.y + S(float2(d.x, b.y)) * w3.x * w12.y\n"
            "           + S(float2(a.x, d.y)) * w0.x * w3.y + S(float2(b.x, d.y)) * w12.x * w3.y + S(float2(d.x, d.y)) * w3.x * w3.y;\n"
            "  float3 n = S(t + float2(0, -rt.y)), s = S(t + float2(0, rt.y)), e = S(t + float2(rt.x, 0)), w = S(t + float2(-rt.x, 0));\n"
            "  float3 m = S(t);\n"
            "  float3 mn = min(m, min(min(n, s), min(e, w))), mx = max(m, max(max(n, s), max(e, w)));\n"
            "  c = clamp(c, mn, mx);\n"
            "  float3 r = c + src.z * (c - 0.25 * (n + s + e + w));\n"
            "  return float4(clamp(r, mn, mx), 1); }\n";
        /* FXAA (luma edge search, after Timothy Lottes' FXAA 3.11 quality path),
         * run at the game image's own size. */
        static const char ps_fxaa[] = DM_PS_HEAD
            "float4 main(float4 p : SV_POSITION, float2 t : TEXCOORD) : SV_TARGET {\n"
            "  float2 r = 1.0 / src.xy;\n"
            "  float3 cM = S(t); float lM = L(cM);\n"
            "  float lN = L(S(t + float2(0, -r.y))), lS = L(S(t + float2(0, r.y)));\n"
            "  float lE = L(S(t + float2(r.x, 0))), lW = L(S(t + float2(-r.x, 0)));\n"
            "  float lo = min(lM, min(min(lN, lS), min(lE, lW))), hi = max(lM, max(max(lN, lS), max(lE, lW)));\n"
            "  float range = hi - lo;\n"
            "  if (range < max(0.0312, hi * 0.125)) return float4(cM, 1);\n"
            "  float lNW = L(S(t + float2(-r.x, -r.y))), lNE = L(S(t + float2(r.x, -r.y)));\n"
            "  float lSW = L(S(t + float2(-r.x, r.y))), lSE = L(S(t + float2(r.x, r.y)));\n"
            "  float eH = abs(lNW + lNE - 2 * lN) + 2 * abs(lW + lE - 2 * lM) + abs(lSW + lSE - 2 * lS);\n"
            "  float eV = abs(lNW + lSW - 2 * lW) + 2 * abs(lN + lS - 2 * lM) + abs(lNE + lSE - 2 * lE);\n"
            "  bool hz = eH >= eV;\n"
            "  float l1 = hz ? lN : lW, l2 = hz ? lS : lE;\n"
            "  float g1 = abs(l1 - lM), g2 = abs(l2 - lM); bool st1 = g1 >= g2;\n"
            "  float gs = 0.25 * max(g1, g2);\n"
            "  float stp = hz ? r.y : r.x; if (st1) stp = -stp;\n"
            "  float la = 0.5 * ((st1 ? l1 : l2) + lM);\n"
            "  float2 cu = t; if (hz) cu.y += stp * 0.5; else cu.x += stp * 0.5;\n"
            "  float2 of = hz ? float2(r.x, 0) : float2(0, r.y);\n"
            "  float2 u1 = cu - of, u2 = cu + of;\n"
            "  float e1 = L(S(u1)) - la, e2 = L(S(u2)) - la;\n"
            "  bool d1 = abs(e1) >= gs, d2 = abs(e2) >= gs;\n"
            "  const float Q[10] = { 1, 1, 1, 1, 1.5, 2, 2, 2, 4, 8 };\n"
            "  [unroll] for (int i = 0; i < 10; i++) {\n"
            "    if (!d1) { u1 -= of * Q[i]; e1 = L(S(u1)) - la; d1 = abs(e1) >= gs; }\n"
            "    if (!d2) { u2 += of * Q[i]; e2 = L(S(u2)) - la; d2 = abs(e2) >= gs; }\n"
            "  }\n"
            "  float ds1 = hz ? t.x - u1.x : t.y - u1.y, ds2 = hz ? u2.x - t.x : u2.y - t.y;\n"
            "  bool near1 = ds1 < ds2; float dm = min(ds1, ds2), len = ds1 + ds2;\n"
            "  float po = -dm / len + 0.5;\n"
            "  bool mSmall = lM < la;\n"
            "  bool ok = ((near1 ? e1 : e2) < 0.0) != mSmall;\n"
            "  float fo = ok ? po : 0.0;\n"
            "  float lav = (2.0 * (lN + lS + lE + lW) + lNW + lNE + lSW + lSE) / 12.0;\n"
            "  float sb1 = saturate(abs(lav - lM) / range), sb2 = (-2.0 * sb1 + 3.0) * sb1 * sb1;\n"
            "  fo = max(fo, sb2 * sb2 * 0.75);\n"
            "  float2 fu = t; if (hz) fu.y += fo * stp; else fu.x += fo * stp;\n"
            "  return float4(S(fu), 1); }\n";
        static const char ps_menu[] = DM_PS_HEAD
            "float4 main(float4 p : SV_POSITION, float2 t : TEXCOORD) : SV_TARGET { return t0.SampleLevel(s0, t, 0); }\n";
#undef DM_PS_HEAD
        ID3DBlob *vb = NULL, *e = NULL;
        hr = D3DCompile(vs, sizeof vs - 1, "dm_vs", NULL, NULL, "main", "vs_5_0", 0, 0, &vb, &e);
        if (e) { e->lpVtbl->Release(e); e = NULL; }
        if (FAILED(hr)) return -1;
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd; memset(&pd, 0, sizeof pd);
        pd.pRootSignature = s_dm.rs;
        pd.VS.pShaderBytecode = vb->lpVtbl->GetBufferPointer(vb); pd.VS.BytecodeLength = vb->lpVtbl->GetBufferSize(vb);
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID; pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        pd.SampleMask = 0xFFFFFFFFu;
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        pd.NumRenderTargets = 1; pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        pd.SampleDesc.Count = 1;
        const struct { const char* src; size_t len; const char* name; ID3D12PipelineState** out; int blend; } ps[] = {
            { ps_blit,  sizeof ps_blit - 1,  "dm_blit",  &s_dm.pso_blit,  0 },
            { ps_sharp, sizeof ps_sharp - 1, "dm_sharp", &s_dm.pso_sharp, 0 },
            { ps_fxaa,  sizeof ps_fxaa - 1,  "dm_fxaa",  &s_dm.pso_fxaa,  0 },
            { ps_menu,  sizeof ps_menu - 1,  "dm_menu",  &s_dm.pso_blend, 1 },
        };
        for (int i = 0; i < 4 && SUCCEEDED(hr); i++) {
            ID3DBlob* pb = NULL;
            hr = D3DCompile(ps[i].src, ps[i].len, ps[i].name, NULL, NULL, "main", "ps_5_0", 0, 0, &pb, &e);
            if (e) {
                if (FAILED(hr)) printf("[DISPLAY] %s: %s\n", ps[i].name, (const char*)e->lpVtbl->GetBufferPointer(e));
                e->lpVtbl->Release(e); e = NULL;
            }
            if (FAILED(hr)) break;
            pd.PS.pShaderBytecode = pb->lpVtbl->GetBufferPointer(pb); pd.PS.BytecodeLength = pb->lpVtbl->GetBufferSize(pb);
            D3D12_RENDER_TARGET_BLEND_DESC* b = &pd.BlendState.RenderTarget[0];
            b->BlendEnable = ps[i].blend ? TRUE : FALSE;
            b->SrcBlend = D3D12_BLEND_ONE; b->DestBlend = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOp = D3D12_BLEND_OP_ADD;
            b->SrcBlendAlpha = D3D12_BLEND_ONE; b->DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA; b->BlendOpAlpha = D3D12_BLEND_OP_ADD;
            hr = dev->lpVtbl->CreateGraphicsPipelineState(dev, &pd, &IID_ID3D12PipelineState, (void**)ps[i].out);
            pb->lpVtbl->Release(pb);
        }
        vb->lpVtbl->Release(vb);
        if (FAILED(hr)) { printf("[DISPLAY] output shaders failed 0x%08lX\n", hr); return -1; }
    }
    for (u32 i = 0; i < FRAME_COUNT; i++)
        if (FAILED(dev->lpVtbl->CreateCommandAllocator(dev, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void**)&s_dm.alloc[i]))) return -1;
    if (FAILED(dev->lpVtbl->CreateCommandList(dev, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, s_dm.alloc[0], NULL,
            &IID_ID3D12GraphicsCommandList, (void**)&s_dm.cl))) return -1;
    s_dm.cl->lpVtbl->Close(s_dm.cl);

    if (!getenv("INTERP_FPS") && s_dm.cur.fps != 30) s_ip_req = s_dm.cur.fps;
    if (!s_dm.offscreen &&
        (s_dm.cur.mode != DM_WINDOWED || s_dm.cur.w != (int)width || s_dm.cur.h != (int)height))
        InterlockedExchange(&s_dm.apply_pending, 1);
    ps3_pad_overlay_hook = dm_pad_hook;
    atexit(dm_atexit);
    s_dm.ok = 1;
    printf("[DISPLAY] output pass ready; settings %s: %s %dx%d %d fps; render %ux%u (x%.2f), AA %s, aniso %d, sharpen %s\n",
           s_dm.ini, dm_mode_name(s_dm.cur.mode), s_dm.cur.w, s_dm.cur.h, s_dm.cur.fps,
           s_dm.gw, s_dm.gh, s_rs100 / 100.0, s_dm_aa_key[s_dm.cur.aa], s_dm.cur.aniso, s_dm_sh_key[s_dm.cur.sharp]);
    return 0;
}

static void dm_resize_if_needed(void)
{
    if (!InterlockedExchange(&s_dm.resize, 0)) return;
    RECT cr; GetClientRect(s_d3d.hwnd, &cr);
    u32 w = (u32)(cr.right - cr.left), h = (u32)(cr.bottom - cr.top);
    if (!w || !h || (w == s_dm.sw && h == s_dm.sh)) return;
    wait_for_gpu();
    for (u32 i = 0; i < FRAME_COUNT; i++) if (s_dm.sb[i]) { s_dm.sb[i]->lpVtbl->Release(s_dm.sb[i]); s_dm.sb[i] = NULL; }
    HRESULT hr = s_d3d.swap_chain->lpVtbl->ResizeBuffers(s_d3d.swap_chain, FRAME_COUNT, w, h,
                                                         DXGI_FORMAT_R8G8B8A8_UNORM, 0);
    if (FAILED(hr)) printf("[DISPLAY] ResizeBuffers %ux%u failed 0x%08lX\n", w, h, hr);
    else { s_dm.sw = w; s_dm.sh = h; }
    dm_get_buffers();
    s_dm.dirty = 1;
}

/* Upload the menu image if it changed. Records into s_dm.cl. */
static void dm_upload_bits(u32 fi);
static void dm_upload_menu(u32 fi, float sc)
{
    if (!s_dm.dirty && s_dm.drawn_scale100 == (int)(sc * 100)) return;
    if (!dm_draw_menu(sc)) return;
    s_dm.dirty = 0; s_dm.drawn_scale100 = (int)(sc * 100);
    s_toast_drawn_ver = -1;                 /* the texture now holds the menu */
    dm_upload_bits(fi);
}

/* the toast in the menu texture, if one is due and the menu is closed; 1 = draw it this frame */
static int dm_upload_toast(u32 fi, float sc)
{
    if (GetTickCount64() >= s_toast_until) return 0;
    const LONG v = s_toast_ver;
    if (v != s_toast_drawn_ver || s_toast_drawn_sc != (int)(sc * 100)) {
        if (!dm_draw_toast(sc)) return 0;
        s_toast_drawn_ver = v; s_toast_drawn_sc = (int)(sc * 100);
        s_dm.dirty = 1;                     /* the menu must be redrawn when it opens */
        dm_upload_bits(fi);
    }
    return s_dm.mtex && s_dm.mtex_srv && s_dm.mtw == s_dm.mw && s_dm.mth == s_dm.mh;
}

/* Upload s_dm.mbits (menu or toast) into the menu texture. Records into s_dm.cl. */
static void dm_upload_bits(u32 fi)
{
    ID3D12Device* dev = s_d3d.device;
    if (!s_dm.mtex || s_dm.mtw != s_dm.mw || s_dm.mth != s_dm.mh) {
        if (s_dm.mtex) { wait_for_gpu(); s_dm.mtex->lpVtbl->Release(s_dm.mtex); s_dm.mtex = NULL; }
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC td = {0};
        td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = s_dm.mw; td.Height = s_dm.mh;
        td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
        if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void**)&s_dm.mtex))) { s_dm.mtex = NULL; return; }
        s_dm.mtw = s_dm.mw; s_dm.mth = s_dm.mh; s_dm.mtex_srv = 0;
        D3D12_SHADER_RESOURCE_VIEW_DESC v = {0};
        v.Format = DXGI_FORMAT_B8G8R8A8_UNORM; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.Texture2D.MipLevels = 1;
        D3D12_CPU_DESCRIPTOR_HANDLE h; s_dm.srv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.srv, &h);
        h.ptr += (SIZE_T)FRAME_COUNT * s_dm.srv_inc;
        dev->lpVtbl->CreateShaderResourceView(dev, s_dm.mtex, &v, h);
    }
    const u32 pitch = (s_dm.mw * 4 + 255) & ~255u;
    const u64 need = (u64)pitch * s_dm.mh;
    if (!s_dm.mup[fi] || s_dm.mup_cap[fi] < need) {
        if (s_dm.mup[fi]) { wait_for_gpu(); s_dm.mup[fi]->lpVtbl->Release(s_dm.mup[fi]); s_dm.mup[fi] = NULL; }
        D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC bd = {0};
        bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER; bd.Width = need; bd.Height = 1; bd.DepthOrArraySize = 1;
        bd.MipLevels = 1; bd.SampleDesc.Count = 1; bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &bd,
                D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void**)&s_dm.mup[fi]))) { s_dm.mup[fi] = NULL; return; }
        s_dm.mup_cap[fi] = need;
    }
    u8* p = NULL; D3D12_RANGE nr = {0, 0};
    if (FAILED(s_dm.mup[fi]->lpVtbl->Map(s_dm.mup[fi], 0, &nr, (void**)&p))) return;
    for (u32 y = 0; y < s_dm.mh; y++) memcpy(p + (size_t)y * pitch, s_dm.mbits + (size_t)y * s_dm.mw, (size_t)s_dm.mw * 4);
    s_dm.mup[fi]->lpVtbl->Unmap(s_dm.mup[fi], 0, NULL);

    ID3D12GraphicsCommandList* cl = s_dm.cl;
    D3D12_RESOURCE_BARRIER b = {0};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = s_dm.mtex;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    if (s_dm.mtex_srv) {
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_DEST;
        cl->lpVtbl->ResourceBarrier(cl, 1, &b);
    }
    D3D12_TEXTURE_COPY_LOCATION dl = {0}, sl = {0};
    dl.pResource = s_dm.mtex; dl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    sl.pResource = s_dm.mup[fi]; sl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    sl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sl.PlacedFootprint.Footprint.Width = s_dm.mw; sl.PlacedFootprint.Footprint.Height = s_dm.mh;
    sl.PlacedFootprint.Footprint.Depth = 1; sl.PlacedFootprint.Footprint.RowPitch = pitch;
    cl->lpVtbl->CopyTextureRegion(cl, &dl, 0, 0, 0, &sl, NULL);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    cl->lpVtbl->ResourceBarrier(cl, 1, &b);
    s_dm.mtex_srv = 1;
}

static void dm_quad(ID3D12GraphicsCommandList* cl, u32 slot, float x0, float y0, float x1, float y1,
                    float u0, float v0, float u1, float v1, float srcw, float srch, float sharp)
{
    /* pixels -> NDC */
    const float c[12] = { x0 / s_dm.sw * 2.f - 1.f, 1.f - y0 / s_dm.sh * 2.f,
                         x1 / s_dm.sw * 2.f - 1.f, 1.f - y1 / s_dm.sh * 2.f, u0, v0, u1, v1,
                          srcw, srch, sharp, 0.f };
    cl->lpVtbl->SetGraphicsRoot32BitConstants(cl, 0, 12, c, 0);
    D3D12_GPU_DESCRIPTOR_HANDLE g; s_dm.srv->lpVtbl->GetGPUDescriptorHandleForHeapStart(s_dm.srv, &g);
    g.ptr += (UINT64)slot * s_dm.srv_inc;
    cl->lpVtbl->SetGraphicsRootDescriptorTable(cl, 1, g);
    cl->lpVtbl->DrawInstanced(cl, 4, 1, 0, 0);
}

/* Live render-scale change. Called by render_frame at the start of a real
 * (non-replay) frame, before anything is recorded: the GPU is idle, so the game
 * images, the FXAA image and the shared depth buffer are rebuilt at the new size
 * and their views rewritten. Offscreen RTs and per-surface depth buffers carry
 * the size they were made at and are rebuilt by off_rt_get / zeta_get the next
 * time they are drawn into. Fragment programs are recompiled (WPOS changes). */
static void dm_rs_switch(void)
{
    const int want = (int)InterlockedExchange(&s_rs_want, 0);
    if (!want || want == s_rs100) return;
    ID3D12Device* dev = s_d3d.device;
    wait_for_gpu();
    const int old = s_rs100;
    s_rs100 = want;
    const u32 gw = S_PW, gh = S_PH;

    D3D12_HEAP_PROPERTIES hp = {0}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    D3D12_RESOURCE_DESC td = {0};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; td.Width = gw; td.Height = gh;
    td.DepthOrArraySize = 1; td.MipLevels = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1; td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {0}; cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    ID3D12Resource* nrt[FRAME_COUNT] = {0}; ID3D12Resource* nfx = NULL; ID3D12Resource* ndb = NULL;
    int ok = 1;
    for (u32 i = 0; i < FRAME_COUNT && ok; i++)
        ok = SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_PRESENT, &cv, &IID_ID3D12Resource, (void**)&nrt[i]));
    if (ok) ok = SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &td,
                D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &cv, &IID_ID3D12Resource, (void**)&nfx));
    if (ok) {
        D3D12_RESOURCE_DESC dd = {0};
        dd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D; dd.Width = SC(2048); dd.Height = SC(2048);
        dd.DepthOrArraySize = 1; dd.MipLevels = 1; dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT;
        dd.SampleDesc.Count = 1; dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
        D3D12_CLEAR_VALUE dc = {0}; dc.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dc.DepthStencil.Depth = 1.0f;
        ok = SUCCEEDED(dev->lpVtbl->CreateCommittedResource(dev, &hp, D3D12_HEAP_FLAG_NONE, &dd,
                D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc, &IID_ID3D12Resource, (void**)&ndb));
    }
    if (!ok) {   /* out of graphics memory: stay where we were */
        for (u32 i = 0; i < FRAME_COUNT; i++) if (nrt[i]) nrt[i]->lpVtbl->Release(nrt[i]);
        if (nfx) nfx->lpVtbl->Release(nfx);
        if (ndb) ndb->lpVtbl->Release(ndb);
        s_rs100 = old;
        s_dm.cur.rscale = old; s_dm.edit.rscale = old;
        snprintf(s_dm.note, sizeof s_dm.note, "Not enough graphics memory for that render resolution");
        s_dm.dirty = 1;
        printf("[DISPLAY] render scale x%.2f failed (out of memory?); staying at x%.2f\n", want / 100.0, old / 100.0);
        return;
    }
    for (u32 i = 0; i < FRAME_COUNT; i++) { s_d3d.render_targets[i]->lpVtbl->Release(s_d3d.render_targets[i]);
                                            s_d3d.render_targets[i] = nrt[i]; }
    s_dm.fx->lpVtbl->Release(s_dm.fx); s_dm.fx = nfx;
    s_d3d.depth_buffer->lpVtbl->Release(s_d3d.depth_buffer); s_d3d.depth_buffer = ndb;
    s_dm.gw = gw; s_dm.gh = gh;

    { D3D12_CPU_DESCRIPTOR_HANDLE h; s_d3d.rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.rtv_heap, &h);
      for (u32 i = 0; i < FRAME_COUNT; i++) { dev->lpVtbl->CreateRenderTargetView(dev, s_d3d.render_targets[i], NULL, h);
                                              h.ptr += s_d3d.rtv_descriptor_size; } }
    { D3D12_CPU_DESCRIPTOR_HANDLE h; s_dm.rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.rtv, &h);
      h.ptr += (SIZE_T)FRAME_COUNT * s_dm.rtv_inc;
      dev->lpVtbl->CreateRenderTargetView(dev, s_dm.fx, NULL, h); }
    { D3D12_SHADER_RESOURCE_VIEW_DESC v = {0};
      v.Format = DXGI_FORMAT_R8G8B8A8_UNORM; v.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
      v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.Texture2D.MipLevels = 1;
      D3D12_CPU_DESCRIPTOR_HANDLE h; s_dm.srv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.srv, &h);
      for (u32 i = 0; i < FRAME_COUNT; i++) { dev->lpVtbl->CreateShaderResourceView(dev, s_d3d.render_targets[i], &v, h);
                                              h.ptr += s_dm.srv_inc; }
      h.ptr += s_dm.srv_inc;
      dev->lpVtbl->CreateShaderResourceView(dev, s_dm.fx, &v, h); }
    { D3D12_DEPTH_STENCIL_VIEW_DESC dv = {0};
      dv.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
      D3D12_CPU_DESCRIPTOR_HANDLE h; s_d3d.dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_d3d.dsv_heap, &h);
      dev->lpVtbl->CreateDepthStencilView(dev, s_d3d.depth_buffer, &dv, h); }

    /* Every offscreen RT is rebuilt here, at once, while the GPU is idle and before this frame
     * records anything. Rebuilding them one by one as draws reached them released a resource
     * that earlier draws of the same frame already pointed at -> GPU crash (device removed:
     * the picture froze, the game went on). */
    off_rt_rescale_all();
    /* screen-size helpers are made again on demand at the new size */
    if (s_screen_copy) { s_screen_copy->lpVtbl->Release(s_screen_copy); s_screen_copy = NULL; }
    for (int i = 0; i < s_subvp_n; i++)
        if (s_subvp[i].res) { s_subvp[i].res->lpVtbl->Release(s_subvp[i].res); s_subvp[i].res = NULL; }
    if (s_d3d.readback_buf) { s_d3d.readback_buf->lpVtbl->Release(s_d3d.readback_buf); s_d3d.readback_buf = NULL; }

    /* WPOS reads in guest pixels: new expression, fragment programs recompiled
     * (old pipelines are left alive: replay records may still point at them). */
    { extern const char* g_rsx_wpos_expr;
      static char wexpr[2][96]; static int wi = 0;
      if (s_rs100 == 100) g_rsx_wpos_expr = NULL;
      else { wi ^= 1;
             snprintf(wexpr[wi], sizeof wexpr[wi], "float4(input.position.xy * %.9g, input.position.zw)", 100.0 / s_rs100);
             g_rsx_wpos_expr = wexpr[wi]; } }
    s_d3d.vp_fp_n = 0;
    printf("[DISPLAY] render resolution now %ux%u (x%.2f)\n", gw, gh, s_rs100 / 100.0);
    fflush(stdout);
}

/* render_frame, right before Present: game image fi -> swap chain, plus the menu. */
static void dm_test_poll(u32 fi);
static void dm_output_pass(u32 fi)
{
    if (!s_dm.ok) return;
    if (InterlockedExchange(&s_dm.apply_pending, 0)) { dm_apply(); dm_save(); }
    if (InterlockedExchange(&s_dm.pad_open_req, 0) && !s_dm.open) dm_open(1);   /* Start+Select */
    if (s_dm.open) dm_pad_step();
    dm_resize_if_needed();
    const u32 sbi = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
    if (sbi >= FRAME_COUNT || !s_dm.sb[sbi]) return;

    ID3D12GraphicsCommandList* cl = s_dm.cl;
    s_dm.alloc[fi]->lpVtbl->Reset(s_dm.alloc[fi]);
    cl->lpVtbl->Reset(cl, s_dm.alloc[fi], NULL);

    /* place the game image by the aspect ratio setting */
    const float gw = (float)s_dm.gw, gh = (float)s_dm.gh;
    const float sw = (float)s_dm.sw, sh = (float)s_dm.sh;
    const int ar = s_dm.cur.aspect;
    float dw = sw, dh = sh, u0 = 0.f, v0 = 0.f, u1 = 1.f, v1 = 1.f;
    if (ar == DM_AR_ZOOM) {                       /* fill, cut what sticks out */
        const float s = sw / gw > sh / gh ? sw / gw : sh / gh;
        const float fu = sw / (gw * s), fv = sh / (gh * s);
        u0 = 0.5f - fu * 0.5f; u1 = 0.5f + fu * 0.5f; v0 = 0.5f - fv * 0.5f; v1 = 0.5f + fv * 0.5f;
    } else if (ar != DM_AR_STRETCH) {             /* fit a box of the ratio */
        const float r = ar == DM_AR_ORIGINAL ? gw / gh : s_dm_ar_val[ar];
        if (sw / sh > r) { dh = sh; dw = sh * r; } else { dw = sw; dh = sw / r; }
        dw = (float)(int)(dw + 0.5f); dh = (float)(int)(dh + 0.5f);
    }
    const float dx = (float)(int)((sw - dw) * 0.5f), dy = (float)(int)((sh - dh) * 0.5f);

    float msc = sw / 1280.f < sh / 720.f ? sw / 1280.f : sh / 720.f;
    if (msc < 0.6f) msc = 0.6f;
    int toast = 0;
    if (s_dm.open) dm_upload_menu(fi, msc);
    else toast = dm_upload_toast(fi, msc);

    D3D12_RESOURCE_BARRIER b[2]; memset(b, 0, sizeof b);
    u32 src_slot = fi;
    cl->lpVtbl->SetDescriptorHeaps(cl, 1, &s_dm.srv);
    cl->lpVtbl->SetGraphicsRootSignature(cl, s_dm.rs);
    cl->lpVtbl->IASetPrimitiveTopology(cl, D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    if (s_dm.cur.aa == 1 && s_dm.fx) {            /* FXAA: game image -> fx at the same size */
        b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[0].Transition.pResource = s_d3d.render_targets[fi];
        b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b[1] = b[0]; b[1].Transition.pResource = s_dm.fx;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        cl->lpVtbl->ResourceBarrier(cl, 2, b);
        D3D12_CPU_DESCRIPTOR_HANDLE fr; s_dm.rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.rtv, &fr);
        fr.ptr += (SIZE_T)FRAME_COUNT * s_dm.rtv_inc;
        cl->lpVtbl->OMSetRenderTargets(cl, 1, &fr, FALSE, NULL);
        D3D12_VIEWPORT fvp = {0, 0, gw, gh, 0, 1};
        D3D12_RECT fsc = {0, 0, (LONG)s_dm.gw, (LONG)s_dm.gh};
        cl->lpVtbl->RSSetViewports(cl, 1, &fvp); cl->lpVtbl->RSSetScissorRects(cl, 1, &fsc);
        cl->lpVtbl->SetPipelineState(cl, s_dm.pso_fxaa);
        { const float ow = (float)s_dm.sw, oh = (float)s_dm.sh;   /* dm_quad maps pixels by the swap size */
          s_dm.sw = s_dm.gw; s_dm.sh = s_dm.gh;
          dm_quad(cl, fi, 0, 0, gw, gh, 0.f, 0.f, 1.f, 1.f, gw, gh, 0.f);
          s_dm.sw = (u32)ow; s_dm.sh = (u32)oh; }
        b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
        cl->lpVtbl->ResourceBarrier(cl, 2, b);
        memset(b, 0, sizeof b);
        src_slot = FRAME_COUNT + 1;
    }
    b[0].Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b[0].Transition.pResource = s_d3d.render_targets[fi];
    b[0].Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[1] = b[0]; b[1].Transition.pResource = s_dm.sb[sbi];
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    cl->lpVtbl->ResourceBarrier(cl, 2, b);

    D3D12_CPU_DESCRIPTOR_HANDLE rtv; s_dm.rtv->lpVtbl->GetCPUDescriptorHandleForHeapStart(s_dm.rtv, &rtv);
    rtv.ptr += (SIZE_T)sbi * s_dm.rtv_inc;
    cl->lpVtbl->OMSetRenderTargets(cl, 1, &rtv, FALSE, NULL);
    if (dw < sw - 0.5f || dh < sh - 0.5f) {
        const float black[4] = {0, 0, 0, 1};
        cl->lpVtbl->ClearRenderTargetView(cl, rtv, black, 0, NULL);
    }
    D3D12_VIEWPORT vp = {0, 0, sw, sh, 0, 1};
    D3D12_RECT sc = {0, 0, (LONG)s_dm.sw, (LONG)s_dm.sh};
    cl->lpVtbl->RSSetViewports(cl, 1, &vp); cl->lpVtbl->RSSetScissorRects(cl, 1, &sc);
    {   const int sh_lvl = s_dm.cur.sharp;
        cl->lpVtbl->SetPipelineState(cl, sh_lvl ? s_dm.pso_sharp : s_dm.pso_blit);
        dm_quad(cl, src_slot, dx, dy, dx + dw, dy + dh, u0, v0, u1, v1, gw, gh, s_dm_sh_val[sh_lvl]); }
    if (s_dm.open && s_dm.mtex && s_dm.mtex_srv) {
        cl->lpVtbl->SetPipelineState(cl, s_dm.pso_blend);
        const float mx = (float)(int)((sw - (float)s_dm.mtw) * 0.5f), my = (float)(int)((sh - (float)s_dm.mth) * 0.5f);
        s_dm.menu_x = (int)mx; s_dm.menu_y = (int)my;
        dm_quad(cl, FRAME_COUNT, mx, my, mx + (float)s_dm.mtw, my + (float)s_dm.mth, 0.f, 0.f, 1.f, 1.f,
                (float)s_dm.mtw, (float)s_dm.mth, 0.f);
    } else if (toast) {                           /* toast: bottom left, just above the game's own hint line */
        cl->lpVtbl->SetPipelineState(cl, s_dm.pso_blend);
        const float tx = (float)(int)(dx + dw * 0.17f), ty = (float)(int)(dy + dh * 0.885f - (float)s_dm.mth);
        dm_quad(cl, FRAME_COUNT, tx, ty, tx + (float)s_dm.mtw, ty + (float)s_dm.mth, 0.f, 0.f, 1.f, 1.f,
                (float)s_dm.mtw, (float)s_dm.mth, 0.f);
    }

    b[0].Transition.StateBefore = D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE;
    b[0].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    b[1].Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b[1].Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
    cl->lpVtbl->ResourceBarrier(cl, 2, b);
    cl->lpVtbl->Close(cl);
    ID3D12CommandList* l[] = { (ID3D12CommandList*)cl };
    s_d3d.cmd_queue->lpVtbl->ExecuteCommandLists(s_d3d.cmd_queue, 1, l);
    dm_test_poll(fi);
}

/* DM_TEST_DIR=<dir> (automated tests): a file "key_<n>" there is a key press
 * (virtual-key code n, e.g. key_120 = F9), "shot" writes <dir>/out_<k>.bmp of
 * the final picture (game image + menu at window size), "burst" the next 24 presented frames in a
 * row (out_<k>.bmp each). Checked every 10 frames. */
static void dm_test_poll(u32 fi)
{
    static const char* dir = (const char*)1; static unsigned tick = 0, shots = 0, burst = 0;
    if (dir == (const char*)1) dir = getenv("DM_TEST_DIR");
    if (!dir) return;
    char p[MAX_PATH];
    /* "burst": the next 24 presented frames in a row, out_<k>.bmp each (one-frame flicker) */
    if (burst) {
        burst--;
        const u32 sbi = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
        char o[MAX_PATH]; snprintf(o, sizeof o, "%s/out_%u.bmp", dir, shots++);
        cap_readback_write(s_dm.sb[sbi], s_dm.sw, s_dm.sh, DXGI_FORMAT_R8G8B8A8_UNORM,
                           D3D12_RESOURCE_STATE_PRESENT, fi, o);
        if (!burst) { printf("[DISPLAY] test burst done (last %s)\n", o); fflush(stdout); }
        return;
    }
    if (++tick % 10) return;
    snprintf(p, sizeof p, "%s/burst", dir);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(p); burst = 24;
        printf("[DISPLAY] test burst of %u frames from shot %u\n", burst, shots); fflush(stdout);
        return;
    }
    WIN32_FIND_DATAA fd; snprintf(p, sizeof p, "%s/key_*", dir);
    HANDLE h = FindFirstFileA(p, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        int vk = atoi(fd.cFileName + 4);
        FindClose(h);
        snprintf(p, sizeof p, "%s/%s", dir, fd.cFileName); DeleteFileA(p);
        printf("[DISPLAY] test key %d\n", vk); fflush(stdout);
        dm_wndproc(s_d3d.hwnd, WM_KEYDOWN, (WPARAM)vk, 0);
        return;
    }
    /* "rs_<percent>" / "fps_<n>": change the render resolution / display rate as Apply in the
     * settings menu does (tests of the live switch). */
    { static const char* pre[2] = { "rs_", "fps_" };
      for (int k = 0; k < 2; k++) {
          snprintf(p, sizeof p, "%s/%s*", dir, pre[k]);
          HANDLE hs = FindFirstFileA(p, &fd);
          if (hs == INVALID_HANDLE_VALUE) continue;
          const int v = atoi(fd.cFileName + strlen(pre[k]));
          FindClose(hs);
          snprintf(p, sizeof p, "%s/%s", dir, fd.cFileName); DeleteFileA(p);
          if (k == 0) s_dm.cur.rscale = v; else s_dm.cur.fps = v;
          s_dm.edit = s_dm.cur;
          printf("[DISPLAY] test: %s%d%c", pre[k], v, 10); fflush(stdout);
          dm_apply();
          return;
      } }
    snprintf(p, sizeof p, "%s/ftrdump", dir);    /* GCM_FTR=1: write the FIFO word trace */
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
        extern void cellGcm_fifo_trace_dump_all(const char* path);
        char o[MAX_PATH]; DeleteFileA(p); snprintf(o, sizeof o, "%s/fifo_all.bin", dir);
        cellGcm_fifo_trace_dump_all(o);
        printf("[DISPLAY] test: FIFO trace written%c", 10); fflush(stdout); return;
    }
    /* "dumpon" / "dumpoff": CELLMARK-dump every frame shown (in-between frames too) until off */
    snprintf(p, sizeof p, "%s/dumpon", dir);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(p); s_d3d.dump_skip_left = 0; s_d3d.dump_frames_left = 1 << 30;
        printf("[DISPLAY] test: dumping every frame\n"); fflush(stdout); return;
    }
    snprintf(p, sizeof p, "%s/dumpoff", dir);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(p); s_d3d.dump_frames_left = 0;
        printf("[DISPLAY] test: dumping off\n"); fflush(stdout); return;
    }
    snprintf(p, sizeof p, "%s/gameshot", dir);   /* the game image itself, at the render size */
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(p);
        char o[MAX_PATH]; snprintf(o, sizeof o, "%s/game_%u.bmp", dir, shots++);
        cap_readback_write(s_d3d.render_targets[fi], s_dm.gw, s_dm.gh, DXGI_FORMAT_R8G8B8A8_UNORM,
                           D3D12_RESOURCE_STATE_PRESENT, fi, o);
        printf("[DISPLAY] test game shot %s (%ux%u)\n", o, s_dm.gw, s_dm.gh); fflush(stdout);
        return;
    }
    snprintf(p, sizeof p, "%s/shot", dir);
    if (GetFileAttributesA(p) != INVALID_FILE_ATTRIBUTES) {
        DeleteFileA(p);
        const u32 sbi = s_d3d.swap_chain->lpVtbl->GetCurrentBackBufferIndex(s_d3d.swap_chain);
        char o[MAX_PATH]; snprintf(o, sizeof o, "%s/out_%u.bmp", dir, shots++);
        cap_readback_write(s_dm.sb[sbi], s_dm.sw, s_dm.sh, DXGI_FORMAT_R8G8B8A8_UNORM,
                           D3D12_RESOURCE_STATE_PRESENT, fi, o);
        printf("[DISPLAY] test shot %s (%ux%u)\n", o, s_dm.sw, s_dm.sh); fflush(stdout);
    }
}

static void dm_release(void)
{
    dm_restore_display();
    for (u32 i = 0; i < FRAME_COUNT; i++) {
        if (s_dm.sb[i]) s_dm.sb[i]->lpVtbl->Release(s_dm.sb[i]);
        if (s_dm.alloc[i]) s_dm.alloc[i]->lpVtbl->Release(s_dm.alloc[i]);
        if (s_dm.mup[i]) s_dm.mup[i]->lpVtbl->Release(s_dm.mup[i]);
        s_dm.sb[i] = NULL; s_dm.alloc[i] = NULL; s_dm.mup[i] = NULL;
    }
    if (s_dm.cl) s_dm.cl->lpVtbl->Release(s_dm.cl);
    if (s_dm.mtex) s_dm.mtex->lpVtbl->Release(s_dm.mtex);
    if (s_dm.pso_blit) s_dm.pso_blit->lpVtbl->Release(s_dm.pso_blit);
    if (s_dm.pso_blend) s_dm.pso_blend->lpVtbl->Release(s_dm.pso_blend);
    if (s_dm.pso_sharp) s_dm.pso_sharp->lpVtbl->Release(s_dm.pso_sharp);
    if (s_dm.pso_fxaa) s_dm.pso_fxaa->lpVtbl->Release(s_dm.pso_fxaa);
    if (s_dm.fx) s_dm.fx->lpVtbl->Release(s_dm.fx);
    if (s_dm.rs) s_dm.rs->lpVtbl->Release(s_dm.rs);
    if (s_dm.rtv) s_dm.rtv->lpVtbl->Release(s_dm.rtv);
    if (s_dm.srv) s_dm.srv->lpVtbl->Release(s_dm.srv);
    memset(&s_dm, 0, sizeof s_dm);
}
