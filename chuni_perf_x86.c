#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <d3d9.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <stdint.h>

/* -------------------------------------------------------------------------
 * Configuration
 * ------------------------------------------------------------------------- */
typedef struct {
    /* [display] */
    int enable;
    int req_width;      /* Window/display width on screen (0 = auto screen width) */
    int req_height;     /* Window/display height on screen (0 = auto screen height) */
    int render_width;   /* Internal D3D9 render width when native_res=1 (0 = match window width) */
    int render_height;  /* Internal D3D9 render height when native_res=1 (0 = match window height) */
    int only_downscale;
    int borderless;
    int aspect_stretch; /* 0 = fit (keep aspect), 1 = stretch */
    int native_res;     /* 1 = EXPERIMENTAL: render natively at screen resolution (scales RTs/DS/VP/Scissor) */
    int log_enable;

    /* [perf] */
    int low_quality;    /* 1 = disable AA / anisotropic filtering */
    int skip_small_rt;  /* 1 = skip draw calls into smaller non-screen RTs (bloom/blur) */
    int vsync_off;      /* 1 = force D3DPRESENT_INTERVAL_IMMEDIATE */
    int force_sdr_rt;   /* 1 = downgrade A16B16G16R16F HDR RTs to A8R8G8B8 */
    int skip_additive;  /* 1 = skip additive-blended draws (may hide slide/hold notes) */
    int skip_add_min_prims; /* >0 = skip ADD particle bursts >= N prims (protects 0x2C2FC540 slide/hold) */
    int skip_3d_min_prims; /* >0 = auto-skip non-ADD draws with prims >= threshold (3D BG/stages) */
    int high_priority;  /* 1 = raise process priority to HIGH_PRIORITY_CLASS */
    int perf_log;       /* 1 = log PERF FPS lines to chuni_perf.log */
    int show_fps;       /* 1 = show compact FPS counter overlay in top-left corner */
    int max_fps;        /* auto = monitor refresh rate (60 on 60Hz, 120 on 120Hz), 0 = unlimited, >0 = explicit cap */
    int hotkeys;        /* 1 = enable F7/F8/F9/F10 */
} Config;

static int g_monitor_hz = 60;

static Config g_cfg = {
    .enable = 1,
    .req_width = 0,
    .req_height = 0,
    .render_width = 0,
    .render_height = 0,
    .only_downscale = 1,
    .borderless = 1,
    .aspect_stretch = 0,
    .native_res = 0,
    .log_enable = 1,
    .low_quality = 1,
    .skip_small_rt = 1,
    .vsync_off = 1,
    .force_sdr_rt = 1,
    .skip_additive = 0,
    .skip_add_min_prims = 16,
    .skip_3d_min_prims = 500,
    .high_priority = 1,
    .perf_log = 1,
    .show_fps = 1,
    .max_fps = 60,
    .hotkeys = 1
};

#define MAX_SKIP_HASHES 64
static uint32_t g_skip_ps_hashes[MAX_SKIP_HASHES];
static int g_skip_ps_count = 0;

/* Optional: skip ONLY additive draws of specific shaders (leaves slides intact) */
static uint32_t g_skip_add_ps_hashes[MAX_SKIP_HASHES];
static int g_skip_add_ps_count = 0;

static char g_base_dir[MAX_PATH] = {0};
static char g_log_path[MAX_PATH + 32] = {0};
static char g_pass_log_path[MAX_PATH + 32] = {0};
static CRITICAL_SECTION g_log_cs;
static int g_log_cs_init = 0;

static int g_target_x = 0;
static int g_target_y = 0;
static int g_target_w = 0;
static int g_target_h = 0;
static int g_bb_w = 1920;
static int g_bb_h = 1080;
static int g_render_w = 1920;
static int g_render_h = 1080;
static double g_scale_x = 1.0;
static double g_scale_y = 1.0;
static int g_native_active = 0;
static int g_vp_log_count = 0;
static int g_sc_log_count = 0;
static int g_fvf_log_count = 0;
static int g_sr_log_count = 0;
static int g_active = 0;
static HWND g_game_hwnd = NULL;
static volatile LONG g_in_resize = 0;
static volatile LONG g_d3d_created = 0;
static volatile LONG g_device_created = 0;
static int g_present_logged = 0;

/* -------------------------------------------------------------------------
 * O(1) PixelShader Hash Cache (power-of-2 open addressing)
 * ------------------------------------------------------------------------- */
#define PS_CACHE_BITS 12
#define PS_CACHE_SIZE (1 << PS_CACHE_BITS) /* 4096 */
#define PS_CACHE_MASK (PS_CACHE_SIZE - 1)

typedef struct {
    IDirect3DPixelShader9 *ptr;
    uint32_t hash;
    UINT bytecode_bytes;
} PSCacheEntry;

static PSCacheEntry g_ps_cache[PS_CACHE_SIZE];

/* -------------------------------------------------------------------------
 * 3-Second Peak-Frame Render Pass Profiler
 * ------------------------------------------------------------------------- */
#define MAX_PASS_STATS 512
#define BLEND_OPAQUE 0
#define BLEND_ALPHA  1
#define BLEND_ADD    2

typedef struct {
    UINT rt_w;
    UINT rt_h;
    D3DFORMAT rt_fmt;
    uint32_t ps_hash;
    UINT ps_bytes;
    int blend_mode;
    UINT draws;
    UINT prims;
    UINT max_prims;
    UINT skipped;
} PassStat;

static PassStat g_cur_stats[MAX_PASS_STATS];
static int g_cur_stats_count = 0;
static UINT g_cur_frame_draws = 0;
static UINT g_cur_frame_prims = 0;

static PassStat g_peak_stats[MAX_PASS_STATS];
static int g_peak_stats_count = 0;
static double g_peak_frame_ms = -1.0;
static UINT g_peak_frame_draws = 0;
static UINT g_peak_frame_prims = 0;

static UINT g_cur_rt_w = 1920;
static UINT g_cur_rt_h = 1080;
static D3DFORMAT g_cur_rt_fmt = D3DFMT_UNKNOWN;
static uint32_t g_cur_ps_hash = 0;
static UINT g_cur_ps_bytes = 0;

/* 0 = idle, >0 = remaining frames to scan for peak frame */
static int g_capture_frames_left = 0;
static int g_capturing_frame = 0;
static int g_prev_f7 = 0, g_prev_f8 = 0, g_prev_f9 = 0, g_prev_f10 = 0;

/* In-game OSD toast notification */
static HWND g_osd_hwnd = NULL;
static char g_osd_text[160] = {0};
static DWORD g_osd_expire_tick = 0;
static CRITICAL_SECTION g_osd_cs;
static int g_osd_cs_init = 0;
static HFONT g_osd_font = NULL;

/* Top-left live FPS counter overlay */
static HWND g_fps_hwnd = NULL;
static char g_fps_text[48] = "FPS: --";
static volatile LONG g_fps_color_state = 2; /* 2=green, 1=yellow, 0=red */
static double g_fps_disp_sum = 0.0;
static int g_fps_disp_count = 0;
static DWORD g_fps_last_update = 0;

/* Tracked blend states */
static DWORD g_rs_alpha_blend = 0;
static DWORD g_rs_src_blend = D3DBLEND_ONE;
static DWORD g_rs_dest_blend = D3DBLEND_ZERO;

/* -------------------------------------------------------------------------
 * Original function pointers
 * ------------------------------------------------------------------------- */
typedef IDirect3D9 *(WINAPI *PFN_Direct3DCreate9)(UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_EnumAdapterModes)(
    IDirect3D9 *, UINT, D3DFORMAT, UINT, D3DDISPLAYMODE *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_GetAdapterDisplayMode)(
    IDirect3D9 *, UINT, D3DDISPLAYMODE *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateDevice)(
    IDirect3D9 *, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS *, IDirect3DDevice9 **);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Reset)(
    IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_Present)(
    IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateTexture)(
    IDirect3DDevice9 *, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateRenderTarget)(
    IDirect3DDevice9 *, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_CreateDepthStencilSurface)(
    IDirect3DDevice9 *, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9 **, HANDLE *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_StretchRect)(
    IDirect3DDevice9 *, IDirect3DSurface9 *, const RECT *, IDirect3DSurface9 *, const RECT *, D3DTEXTUREFILTERTYPE);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetViewport)(
    IDirect3DDevice9 *, const D3DVIEWPORT9 *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetScissorRect)(
    IDirect3DDevice9 *, const RECT *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetFVF)(
    IDirect3DDevice9 *, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetRenderTarget)(
    IDirect3DDevice9 *, DWORD, IDirect3DSurface9 *);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetRenderState)(
    IDirect3DDevice9 *, D3DRENDERSTATETYPE, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetSamplerState)(
    IDirect3DDevice9 *, DWORD, D3DSAMPLERSTATETYPE, DWORD);
typedef HRESULT (STDMETHODCALLTYPE *PFN_DrawPrimitive)(
    IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_DrawIndexedPrimitive)(
    IDirect3DDevice9 *, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_DrawPrimitiveUP)(
    IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, const void *, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_DrawIndexedPrimitiveUP)(
    IDirect3DDevice9 *, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void *, D3DFORMAT, const void *, UINT);
typedef HRESULT (STDMETHODCALLTYPE *PFN_SetPixelShader)(
    IDirect3DDevice9 *, IDirect3DPixelShader9 *);

typedef BOOL (WINAPI *PFN_EnumDisplaySettingsA)(LPCSTR, DWORD, DEVMODEA *);
static PFN_EnumDisplaySettingsA orig_EnumDisplaySettingsA = NULL;

static PFN_Direct3DCreate9 orig_Direct3DCreate9 = NULL;
static PFN_EnumAdapterModes orig_EnumAdapterModes = NULL;
static PFN_GetAdapterDisplayMode orig_GetAdapterDisplayMode = NULL;
static PFN_CreateDevice orig_CreateDevice = NULL;
static PFN_Reset orig_Reset = NULL;
static PFN_Present orig_Present = NULL;
static PFN_CreateTexture orig_CreateTexture = NULL;
static PFN_CreateRenderTarget orig_CreateRenderTarget = NULL;
static PFN_CreateDepthStencilSurface orig_CreateDepthStencilSurface = NULL;
static PFN_StretchRect orig_StretchRect = NULL;
static PFN_SetViewport orig_SetViewport = NULL;
static PFN_SetScissorRect orig_SetScissorRect = NULL;
static PFN_SetFVF orig_SetFVF = NULL;
static PFN_SetRenderTarget orig_SetRenderTarget = NULL;
static PFN_SetRenderState orig_SetRenderState = NULL;
static PFN_SetSamplerState orig_SetSamplerState = NULL;
static PFN_DrawPrimitive orig_DrawPrimitive = NULL;
static PFN_DrawIndexedPrimitive orig_DrawIndexedPrimitive = NULL;
static PFN_DrawPrimitiveUP orig_DrawPrimitiveUP = NULL;
static PFN_DrawIndexedPrimitiveUP orig_DrawIndexedPrimitiveUP = NULL;
static PFN_SetPixelShader orig_SetPixelShader = NULL;

/* FPS / frame-time stats & custom max_fps pacer */
static LARGE_INTEGER g_qpc_freq = {0};
static LARGE_INTEGER g_last_present = {0};
static LARGE_INTEGER g_pace_next = {0};
static double g_ft_sum = 0.0, g_ft_min = 9999.0, g_ft_max = 0.0;
static int g_ft_count = 0;

/* -------------------------------------------------------------------------
 * Logging helpers
 * ------------------------------------------------------------------------- */
static void init_paths(void) {
    char exe_path[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe_path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return;
    char *slash = strrchr(exe_path, '\\');
    if (!slash) return;
    slash[1] = '\0';
    size_t dlen = strlen(exe_path);
    if (dlen >= sizeof(g_base_dir)) dlen = sizeof(g_base_dir) - 1;
    memcpy(g_base_dir, exe_path, dlen);
    g_base_dir[dlen] = '\0';
    snprintf(g_log_path, sizeof(g_log_path), "%schuni_perf.log", g_base_dir);
    snprintf(g_pass_log_path, sizeof(g_pass_log_path), "%schuni_passes.log", g_base_dir);
}

static void log_write_ex(int to_dbg, const char *fmt, va_list ap) {
    if (!g_cfg.log_enable) return;
    char buf[768];
    int n = snprintf(buf, sizeof(buf), "[chuni_perf] ");
    if (n < 0) n = 0;
    vsnprintf(buf + n, sizeof(buf) - (size_t)n, fmt, ap);
    size_t len = strlen(buf);
    if (len + 2 < sizeof(buf) && (len == 0 || buf[len - 1] != '\n')) {
        buf[len] = '\n';
        buf[len + 1] = '\0';
    }
    if (to_dbg) OutputDebugStringA(buf);

    if (g_log_path[0]) {
        if (g_log_cs_init) EnterCriticalSection(&g_log_cs);
        FILE *f = fopen(g_log_path, "a");
        if (f) {
            SYSTEMTIME st;
            GetLocalTime(&st);
            fprintf(f, "%02d:%02d:%02d.%03d %s",
                    st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, buf);
            fclose(f);
        }
        if (g_log_cs_init) LeaveCriticalSection(&g_log_cs);
    }
}

static void log_msg(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_write_ex(1, fmt, ap);
    va_end(ap);
}

/* File-only log (never triggers OutputDebugStringA debugger pause!) */
static void log_file_only(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_write_ex(0, fmt, ap);
    va_end(ap);
}

/* -------------------------------------------------------------------------
 * Config & DPI & Target Resolution
 * ------------------------------------------------------------------------- */
static void parse_hash_list(const char *str, uint32_t *out_arr, int *out_count) {
    *out_count = 0;
    if (!str || !*str) return;
    const char *p = str;
    while (*p && *out_count < MAX_SKIP_HASHES) {
        while (*p == ' ' || *p == '\t' || *p == ',') p++;
        if (!*p) break;
        char *end = NULL;
        unsigned long val = strtoul(p, &end, 0);
        if (end == p) { p++; continue; }
        if (val != 0) out_arr[(*out_count)++] = (uint32_t)val;
        p = end;
    }
}

static void write_default_ini(const char *ini_path) {
    static const char *default_ini =
        "[display]\r\n"
        "; 1 = enable patch, 0 = disable\r\n"
        "enable=1\r\n"
        "\r\n"
        "; Window/display resolution on screen (0 = auto detect current monitor resolution)\r\n"
        "width=0\r\n"
        "height=0\r\n"
        "\r\n"
        "; Internal D3D9 render resolution when native_res=1 (0 = match window size)\r\n"
        "; Example: keep width=0, height=0 to fill 1366x768, and set render_width=960, render_height=540\r\n"
        "; (or 1280x720 / 1024x576) for a huge FPS boost while still filling the full screen!\r\n"
        "render_width=0\r\n"
        "render_height=0\r\n"
        "\r\n"
        "; fit     = keep 16:9 aspect ratio, centered (recommended)\r\n"
        "; stretch = stretch to fill screen\r\n"
        "aspect=fit\r\n"
        "\r\n"
        "; 1 = only downscale if screen < 1080p\r\n"
        "only_downscale=1\r\n"
        "\r\n"
        "; 1 = borderless window\r\n"
        "borderless=1\r\n"
        "\r\n"
        "; 0 = render internally at 1920x1080 and downscale via Present() (safe)\r\n"
        "; 1 = EXPERIMENTAL: render natively at screen resolution (scales RTs/DS/VP/Scissor)\r\n"
        "native_res=0\r\n"
        "\r\n"
        "; 1 = write chuni_perf.log\r\n"
        "log=1\r\n"
        "\r\n"
        "[perf]\r\n"
        "; 1 = disable Anti-Aliasing & lower Anisotropic Filtering (safe for Intel HD 5500)\r\n"
        "low_quality=1\r\n"
        "\r\n"
        "; 1 = skip draw calls into smaller non-screen RTs (bloom/blur/glow)\r\n"
        "; Live toggle: F10 (F8 to reset)\r\n"
        "skip_small_rt=1\r\n"
        "\r\n"
        "; 1 = disable VSync (prevents dropping to 30 FPS when frame > 16.7ms)\r\n"
        "vsync_off=1\r\n"
        "\r\n"
        "; 1 = downgrade HDR RenderTargets (A16B16G16R16F) to SDR (A8R8G8B8)\r\n"
        "force_sdr_rt=1\r\n"
        "\r\n"
        "; 0 = keep slide ribbons & yellow hold notes clearly visible!\r\n"
        "skip_additive=0\r\n"
        "\r\n"
        "; >0 = skip big ADD particle bursts >= N prims (kills gold note burst 0xC21A5281 prims=50)\r\n"
        "; Always protects 0x2C2FC540 (slide ribbons & yellow hold note body). Set 0 to disable.\r\n"
        "skip_add_min_prims=16\r\n"
        "\r\n"
        "; >0 = auto-skip heavy 3D stage/BG draws (>= N prims, non-ADD) across ALL songs!\r\n"
        "; Keeps all notes, yellow hold notes, slide ribbons, and 2D UI intact.\r\n"
        "; Live toggle: F7\r\n"
        "skip_3d_min_prims=500\r\n"
        "\r\n"
        "; 1 = raise chusanApp.exe CPU priority to HIGH (reduces micro-stutters on 2-core CPUs)\r\n"
        "high_priority=1\r\n"
        "\r\n"
        "; 1 = log PERF FPS lines to chuni_perf.log (set 0 when done benchmarking)\r\n"
        "perf_log=1\r\n"
        "\r\n"
        "; 1 = show compact FPS counter overlay in top-left corner\r\n"
        "show_fps=1\r\n"
        "\r\n"
        "; FPS cap: auto = match monitor refresh rate (60 on 60Hz, 120 on 120Hz, fallback 60)\r\n"
        ";          0    = unlimited\r\n"
        ";          >0   = explicit FPS cap (e.g. 60 / 75 / 90 / 120 / 144)\r\n"
        "; When set higher than your monitor Hz (or 0): auto-disables VSync and spoofs refresh rate.\r\n"
        ";\r\n"
        "; --- NOTES FOR 120 FPS ON 60Hz MONITORS ---\r\n"
        "; 1) In segatools.ini, set BOTH dipsw2=0 (120FPS) AND dipsw3=0 (SP).\r\n"
        ";    (dipsw2=0 + dipsw3=1 CVT will crash / Error 3401!)\r\n"
        "; 2) In config_sp.json, set \"emoney\": { \"enable\": false } and \"high_baudrate\": false if needed.\r\n"
        "; 3) Only if you hit ERROR 4105 from amdaemon.exe in 120 FPS SP mode, run the launcher as Administrator.\r\n"
        "; 4) Keep max_fps=120 (do NOT uncap on 60Hz or the game may run at double speed).\r\n"
        "; 5) To revert to standard 60 FPS CVT mode: set dipsw2=1, dipsw3=1 in segatools.ini and max_fps=60 (or auto).\r\n"
        "max_fps=auto\r\n"
        "\r\n"
        "; 1 = enable live hotkeys + English OSD toast:\r\n"
        ";     F7  = toggle 3D BG filter (skip_3d_min_prims)\r\n"
        ";     F8  = reset BG, Bloom, and Hold/Slide to ON\r\n"
        ";     F9  = 3-second Peak-Frame scan -> chuni_passes.log (shows Blend + PS_Hash)\r\n"
        ";     F10 = toggle Bloom/Small RT\r\n"
        "hotkeys=1\r\n"
        "\r\n"
        "; Skip heavy 3D stage shaders + heavy 3.3KB Result Screen shader (0x47C9F13A)\r\n"
        "skip_ps_hashes=0x3EA7547A,0xBC016E89,0xF4FBA3F2,0x46056D71,0x52AB1A09,0x750446FF,0x47C9F13A,0xFDC8633A,0xA1A378F4,0xE7D50BF1,0x72E14F77\r\n"
        "\r\n"
        "; Skip ONLY additive draws for specific shader hashes (keeps slide ribbons & yellow hold notes visible!)\r\n"
        "skip_add_ps_hashes=0xF6FB0152\r\n";

    FILE *f = fopen(ini_path, "wb");
    if (f) {
        fwrite(default_ini, 1, strlen(default_ini), f);
        fclose(f);
    }
}

static int get_monitor_refresh_rate(void) {
    HMODULE u32 = GetModuleHandleA("user32.dll");
    if (u32) {
        typedef BOOL (WINAPI *PFN_EDS)(LPCSTR, DWORD, DEVMODEA *);
        FARPROC p = GetProcAddress(u32, "EnumDisplaySettingsA");
        if (p) {
            PFN_EDS fn = (PFN_EDS)(void *)p;
            DEVMODEA dm;
            memset(&dm, 0, sizeof(dm));
            dm.dmSize = sizeof(dm);
            if (fn(NULL, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency >= 30 && dm.dmDisplayFrequency <= 500) {
                return (int)dm.dmDisplayFrequency;
            }
        }
    }
    return 60;
}

static void load_config(void) {
    g_monitor_hz = get_monitor_refresh_rate();
    g_cfg.max_fps = g_monitor_hz;

    char ini_path[MAX_PATH + 32];
    snprintf(ini_path, sizeof(ini_path), "%schuni_perf.ini", g_base_dir);
    if (GetFileAttributesA(ini_path) == INVALID_FILE_ATTRIBUTES) {
        write_default_ini(ini_path);
    }

    g_cfg.enable = GetPrivateProfileIntA("display", "enable", g_cfg.enable, ini_path);
    g_cfg.req_width = GetPrivateProfileIntA("display", "width", g_cfg.req_width, ini_path);
    g_cfg.req_height = GetPrivateProfileIntA("display", "height", g_cfg.req_height, ini_path);
    g_cfg.render_width = GetPrivateProfileIntA("display", "render_width", g_cfg.render_width, ini_path);
    g_cfg.render_height = GetPrivateProfileIntA("display", "render_height", g_cfg.render_height, ini_path);
    g_cfg.only_downscale = GetPrivateProfileIntA("display", "only_downscale", g_cfg.only_downscale, ini_path);
    g_cfg.borderless = GetPrivateProfileIntA("display", "borderless", g_cfg.borderless, ini_path);
    g_cfg.native_res = GetPrivateProfileIntA("display", "native_res", g_cfg.native_res, ini_path);
    g_cfg.log_enable = GetPrivateProfileIntA("display", "log", g_cfg.log_enable, ini_path);

    char aspect[32] = {0};
    GetPrivateProfileStringA("display", "aspect", "fit", aspect, sizeof(aspect), ini_path);
    g_cfg.aspect_stretch = (_stricmp(aspect, "stretch") == 0) ? 1 : 0;

    g_cfg.low_quality = GetPrivateProfileIntA("perf", "low_quality", g_cfg.low_quality, ini_path);
    g_cfg.skip_small_rt = GetPrivateProfileIntA("perf", "skip_small_rt", g_cfg.skip_small_rt, ini_path);
    g_cfg.vsync_off = GetPrivateProfileIntA("perf", "vsync_off", g_cfg.vsync_off, ini_path);
    g_cfg.force_sdr_rt = GetPrivateProfileIntA("perf", "force_sdr_rt", g_cfg.force_sdr_rt, ini_path);
    g_cfg.skip_additive = GetPrivateProfileIntA("perf", "skip_additive", g_cfg.skip_additive, ini_path);
    g_cfg.skip_add_min_prims = GetPrivateProfileIntA("perf", "skip_add_min_prims", g_cfg.skip_add_min_prims, ini_path);
    g_cfg.skip_3d_min_prims = GetPrivateProfileIntA("perf", "skip_3d_min_prims", g_cfg.skip_3d_min_prims, ini_path);
    g_cfg.high_priority = GetPrivateProfileIntA("perf", "high_priority", g_cfg.high_priority, ini_path);
    g_cfg.perf_log = GetPrivateProfileIntA("perf", "perf_log", g_cfg.perf_log, ini_path);
    g_cfg.show_fps = GetPrivateProfileIntA("perf", "show_fps", g_cfg.show_fps, ini_path);

    char fps_buf[32] = {0};
    GetPrivateProfileStringA("perf", "max_fps", "auto", fps_buf, sizeof(fps_buf), ini_path);
    if (fps_buf[0] == '\0' || _stricmp(fps_buf, "auto") == 0) {
        g_cfg.max_fps = g_monitor_hz;
    } else {
        int val = atoi(fps_buf);
        g_cfg.max_fps = (val < 0) ? g_monitor_hz : val;
    }

    g_cfg.hotkeys = GetPrivateProfileIntA("perf", "hotkeys", g_cfg.hotkeys, ini_path);

    char hash_buf[1024] = {0};
    GetPrivateProfileStringA("perf", "skip_ps_hashes", "", hash_buf, sizeof(hash_buf), ini_path);
    parse_hash_list(hash_buf, g_skip_ps_hashes, &g_skip_ps_count);

    char add_buf[1024] = {0};
    GetPrivateProfileStringA("perf", "skip_add_ps_hashes", "", add_buf, sizeof(add_buf), ini_path);
    parse_hash_list(add_buf, g_skip_add_ps_hashes, &g_skip_add_ps_count);
}

static void enable_dpi_awareness(void) {
    HMODULE u32 = GetModuleHandleA("user32.dll");
    if (u32) {
        typedef BOOL (WINAPI *PFN_SetDpiCtx)(HANDLE);
        FARPROC p1 = GetProcAddress(u32, "SetProcessDpiAwarenessContext");
        if (p1) {
            PFN_SetDpiCtx pSetCtx = (PFN_SetDpiCtx)(void *)p1;
            if (pSetCtx((HANDLE)(LONG_PTR)-4)) return;
        }
        typedef BOOL (WINAPI *PFN_SetDpiAware)(void);
        FARPROC p2 = GetProcAddress(u32, "SetProcessDPIAware");
        if (p2) {
            PFN_SetDpiAware pSet = (PFN_SetDpiAware)(void *)p2;
            pSet();
        }
    }
}

static void compute_target_rect(int bb_w, int bb_h) {
    int scr_w = GetSystemMetrics(SM_CXSCREEN);
    int scr_h = GetSystemMetrics(SM_CYSCREEN);

    int avail_w = (g_cfg.req_width > 0) ? g_cfg.req_width : scr_w;
    int avail_h = (g_cfg.req_height > 0) ? g_cfg.req_height : scr_h;

    if (bb_w <= 0) bb_w = 1920;
    if (bb_h <= 0) bb_h = 1080;

    if (g_cfg.only_downscale && g_cfg.req_width == 0 && g_cfg.req_height == 0) {
        if (avail_w >= bb_w && avail_h >= bb_h) {
            g_active = 0;
            log_msg("Screen %dx%d >= backbuffer %dx%d, leaving native size.", avail_w, avail_h, bb_w, bb_h);
            return;
        }
    }

    int out_w = avail_w;
    int out_h = avail_h;

    if (!g_cfg.aspect_stretch) {
        double scale_w = (double)avail_w / (double)bb_w;
        double scale_h = (double)avail_h / (double)bb_h;
        double scale = (scale_w < scale_h) ? scale_w : scale_h;
        out_w = (int)(bb_w * scale + 0.5);
        out_h = (int)(bb_h * scale + 0.5);

        if (abs(out_w - avail_w) <= 2) out_w = avail_w;
        if (abs(out_h - avail_h) <= 2) out_h = avail_h;
    }

    g_target_w = out_w;
    g_target_h = out_h;
    g_target_x = (scr_w - out_w) / 2;
    g_target_y = (scr_h - out_h) / 2;
    if (g_target_x < 0) g_target_x = 0;
    if (g_target_y < 0) g_target_y = 0;
    g_active = 1;

    log_msg("Screen=%dx%d BackBuffer=%dx%d -> Target Window=%dx%d at (%d,%d) [%s, %s]",
            scr_w, scr_h, bb_w, bb_h, g_target_w, g_target_h, g_target_x, g_target_y,
            g_cfg.aspect_stretch ? "stretch" : "fit",
            g_cfg.borderless ? "borderless" : "framed");
}

/* -------------------------------------------------------------------------
 * In-Game OSD Toast
 * ------------------------------------------------------------------------- */
static void osd_show(const char *fmt, ...) {
    char buf[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);

    if (g_osd_cs_init) EnterCriticalSection(&g_osd_cs);
    strncpy(g_osd_text, buf, sizeof(g_osd_text) - 1);
    g_osd_text[sizeof(g_osd_text) - 1] = '\0';
    g_osd_expire_tick = GetTickCount() + 2600;
    if (g_osd_cs_init) LeaveCriticalSection(&g_osd_cs);

    if (g_osd_hwnd && IsWindow(g_osd_hwnd)) {
        PostMessageA(g_osd_hwnd, WM_APP + 1, 0, 0);
    }
}

static LRESULT CALLBACK osd_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);

        HBRUSH bg = CreateSolidBrush(RGB(20, 24, 34));
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);

        HBRUSH border = CreateSolidBrush(RGB(80, 180, 255));
        FrameRect(hdc, &rc, border);
        DeleteObject(border);

        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(245, 248, 255));
        if (g_osd_font) SelectObject(hdc, g_osd_font);

        char text[160];
        if (g_osd_cs_init) EnterCriticalSection(&g_osd_cs);
        strncpy(text, g_osd_text, sizeof(text) - 1);
        text[sizeof(text) - 1] = '\0';
        if (g_osd_cs_init) LeaveCriticalSection(&g_osd_cs);

        RECT tr = rc;
        tr.left += 12;
        tr.right -= 12;
        DrawTextA(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_APP + 1:
        SetWindowPos(hwnd, HWND_TOPMOST, 12, g_cfg.show_fps ? 46 : 12, 480, 38,
                     SWP_NOACTIVATE | SWP_SHOWWINDOW);
        InvalidateRect(hwnd, NULL, TRUE);
        SetTimer(hwnd, 1, 200, NULL);
        return 0;
    case WM_TIMER:
        if ((int)(GetTickCount() - g_osd_expire_tick) >= 0) {
            KillTimer(hwnd, 1);
            ShowWindow(hwnd, SW_HIDE);
        }
        return 0;
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static LRESULT CALLBACK fps_wndproc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC hdc = BeginPaint(hwnd, &ps);
        RECT rc;
        GetClientRect(hwnd, &rc);

        HBRUSH bg = CreateSolidBrush(RGB(14, 18, 26));
        FillRect(hdc, &rc, bg);
        DeleteObject(bg);

        HBRUSH border = CreateSolidBrush(RGB(60, 75, 95));
        FrameRect(hdc, &rc, border);
        DeleteObject(border);

        SetBkMode(hdc, TRANSPARENT);
        LONG st = g_fps_color_state;
        COLORREF col = (st == 2) ? RGB(110, 255, 140)
                     : (st == 1) ? RGB(255, 220, 90)
                                 : RGB(255, 110, 110);
        SetTextColor(hdc, col);
        if (g_osd_font) SelectObject(hdc, g_osd_font);

        char text[48];
        if (g_osd_cs_init) EnterCriticalSection(&g_osd_cs);
        strncpy(text, g_fps_text, sizeof(text) - 1);
        text[sizeof(text) - 1] = '\0';
        if (g_osd_cs_init) LeaveCriticalSection(&g_osd_cs);

        RECT tr = rc;
        tr.left += 8;
        tr.right -= 8;
        DrawTextA(hdc, text, -1, &tr, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        EndPaint(hwnd, &ps);
        return 0;
    }
    case WM_APP + 2:
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;
    case WM_ERASEBKGND:
        return 1;
    }
    return DefWindowProcA(hwnd, msg, wParam, lParam);
}

static DWORD WINAPI osd_thread(LPVOID lpParam) {
    (void)lpParam;
    HINSTANCE hInst = GetModuleHandleA(NULL);

    g_osd_font = CreateFontA(
        -15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY, DEFAULT_PITCH | FF_SWISS, "Segoe UI");

    if (g_cfg.hotkeys) {
        WNDCLASSEXA wc = {0};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = osd_wndproc;
        wc.hInstance = hInst;
        wc.lpszClassName = "ChuniPerfOSDClass";
        RegisterClassExA(&wc);

        g_osd_hwnd = CreateWindowExA(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
            wc.lpszClassName, "ChuniPerfOSD", WS_POPUP,
            12, g_cfg.show_fps ? 46 : 12, 480, 38, NULL, NULL, hInst, NULL);

        if (g_osd_hwnd) {
            SetLayeredWindowAttributes(g_osd_hwnd, 0, 225, LWA_ALPHA);
            if (g_osd_text[0] && (int)(g_osd_expire_tick - GetTickCount()) > 0) {
                PostMessageA(g_osd_hwnd, WM_APP + 1, 0, 0);
            }
        }
    }

    if (g_cfg.show_fps) {
        WNDCLASSEXA fwc = {0};
        fwc.cbSize = sizeof(fwc);
        fwc.lpfnWndProc = fps_wndproc;
        fwc.hInstance = hInst;
        fwc.lpszClassName = "ChuniPerfFPSClass";
        RegisterClassExA(&fwc);

        g_fps_hwnd = CreateWindowExA(
            WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT | WS_EX_LAYERED,
            fwc.lpszClassName, "ChuniPerfFPS", WS_POPUP,
            12, 12, 165, 28, NULL, NULL, hInst, NULL);

        if (g_fps_hwnd) {
            SetLayeredWindowAttributes(g_fps_hwnd, 0, 215, LWA_ALPHA);
            ShowWindow(g_fps_hwnd, SW_SHOWNOACTIVATE);
            UpdateWindow(g_fps_hwnd);
        }
    }

    MSG msg;
    while (GetMessageA(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageA(&msg);
    }
    return 0;
}

/* -------------------------------------------------------------------------
 * O(1) Shader Hash & Pass Profiling Helpers
 * ------------------------------------------------------------------------- */
static uint32_t fnv1a_hash(const void *data, UINT len) {
    const uint8_t *b = (const uint8_t *)data;
    uint32_t h = 2166136261u;
    for (UINT i = 0; i < len; i++) {
        h ^= b[i];
        h *= 16777619u;
    }
    return h;
}

static void get_ps_info(IDirect3DPixelShader9 *ps, uint32_t *out_hash, UINT *out_bytes) {
    if (!ps) {
        *out_hash = 0;
        *out_bytes = 0;
        return;
    }

    uintptr_t pval = (uintptr_t)ps;
    uint32_t idx = (uint32_t)((pval >> 4) ^ (pval >> 12)) & PS_CACHE_MASK;
    for (int probe = 0; probe < 16; probe++) {
        PSCacheEntry *e = &g_ps_cache[(idx + (uint32_t)probe) & PS_CACHE_MASK];
        if (e->ptr == ps) {
            *out_hash = e->hash;
            *out_bytes = e->bytecode_bytes;
            return;
        }
        if (e->ptr == NULL) {
            UINT sz = 0;
            uint32_t hash = 0;
            if (SUCCEEDED(ps->lpVtbl->GetFunction(ps, NULL, &sz)) && sz > 0 && sz <= 65536) {
                void *buf = malloc(sz);
                if (buf) {
                    if (SUCCEEDED(ps->lpVtbl->GetFunction(ps, buf, &sz))) {
                        hash = fnv1a_hash(buf, sz);
                    }
                    free(buf);
                }
            }
            e->ptr = ps;
            e->hash = hash;
            e->bytecode_bytes = sz;
            *out_hash = hash;
            *out_bytes = sz;
            return;
        }
    }

    /* Fallback if bucket full (virtually impossible with 4096 slots) */
    *out_hash = 0;
    *out_bytes = 0;
}

static inline int current_blend_mode(void) {
    if (!g_rs_alpha_blend) return BLEND_OPAQUE;
    if (g_rs_dest_blend == D3DBLEND_ONE) return BLEND_ADD;
    return BLEND_ALPHA;
}

static int should_skip_draw(UINT prims) {
    int bm = current_blend_mode();
    /* Auto-skip heavy 3D stage/BG draws across ALL songs (leaves ADD hold/slide & 2D UI intact) */
    if (g_cfg.skip_3d_min_prims > 0 && bm != BLEND_ADD && prims >= (UINT)g_cfg.skip_3d_min_prims) {
        return 1;
    }
    if (g_cfg.skip_additive && bm == BLEND_ADD) {
        return 1;
    }
    /* Skip big additive particle bursts (e.g. gold note burst 0xC21A5281 MaxPrims=50)
     * while protecting 0x2C2FC540 (slide ribbons & yellow hold note body). */
    if (g_cfg.skip_add_min_prims > 0 && bm == BLEND_ADD &&
        prims >= (UINT)g_cfg.skip_add_min_prims && g_cur_ps_hash != 0x2C2FC540u) {
        return 1;
    }
    if (g_skip_add_ps_count > 0 && bm == BLEND_ADD && g_cur_ps_hash != 0) {
        for (int i = 0; i < g_skip_add_ps_count; i++) {
            if (g_skip_add_ps_hashes[i] == g_cur_ps_hash) return 1;
        }
    }
    if (g_cfg.skip_small_rt) {
        if (g_cur_rt_w > 0 && g_cur_rt_h > 0 &&
            (g_cur_rt_w < (UINT)g_bb_w || g_cur_rt_h < (UINT)g_bb_h)) {
            return 1;
        }
    }
    if (g_skip_ps_count > 0 && g_cur_ps_hash != 0) {
        for (int i = 0; i < g_skip_ps_count; i++) {
            if (g_skip_ps_hashes[i] == g_cur_ps_hash) return 1;
        }
    }
    return 0;
}

static void record_draw(UINT prims, int skipped) {
    if (!g_capturing_frame) return;
    g_cur_frame_draws++;
    g_cur_frame_prims += prims;
    int bm = current_blend_mode();

    for (int i = 0; i < g_cur_stats_count; i++) {
        PassStat *s = &g_cur_stats[i];
        if (s->rt_w == g_cur_rt_w && s->rt_h == g_cur_rt_h &&
            s->rt_fmt == g_cur_rt_fmt && s->ps_hash == g_cur_ps_hash &&
            s->blend_mode == bm) {
            s->draws++;
            s->prims += prims;
            if (prims > s->max_prims) s->max_prims = prims;
            if (skipped) s->skipped++;
            return;
        }
    }
    if (g_cur_stats_count < MAX_PASS_STATS) {
        PassStat *s = &g_cur_stats[g_cur_stats_count++];
        s->rt_w = g_cur_rt_w;
        s->rt_h = g_cur_rt_h;
        s->rt_fmt = g_cur_rt_fmt;
        s->ps_hash = g_cur_ps_hash;
        s->ps_bytes = g_cur_ps_bytes;
        s->blend_mode = bm;
        s->draws = 1;
        s->prims = prims;
        s->max_prims = prims;
        s->skipped = skipped ? 1 : 0;
    }
}

static int cmp_pass_stat(const void *a, const void *b) {
    const PassStat *pa = (const PassStat *)a;
    const PassStat *pb = (const PassStat *)b;
    if (pa->rt_w != pb->rt_w) return (pa->rt_w > pb->rt_w) ? -1 : 1;
    if (pa->rt_h != pb->rt_h) return (pa->rt_h > pb->rt_h) ? -1 : 1;
    if (pa->blend_mode != pb->blend_mode) return (pa->blend_mode > pb->blend_mode) ? -1 : 1;
    if (pa->draws != pb->draws) return (pa->draws > pb->draws) ? -1 : 1;
    return 0;
}

static const char *blend_name(int bm) {
    if (bm == BLEND_ADD) return "ADD";
    if (bm == BLEND_ALPHA) return "ALPHA";
    return "OPAQUE";
}

static void dump_peak_report(void) {
    if (!g_pass_log_path[0]) return;
    qsort(g_peak_stats, (size_t)g_peak_stats_count, sizeof(PassStat), cmp_pass_stat);

    FILE *f = fopen(g_pass_log_path, "w");
    if (!f) return;

    UINT total_skipped = 0;
    for (int i = 0; i < g_peak_stats_count; i++) total_skipped += g_peak_stats[i].skipped;

    SYSTEMTIME st;
    GetLocalTime(&st);
    fprintf(f, "=== CHUNITHM D3D9 3s Peak-Frame Render Pass Report (%02d:%02d:%02d) ===\n",
            st.wHour, st.wMinute, st.wSecond);
    fprintf(f, "PeakFrame=%.2fms | UniqueGroups=%d | TotalDraws=%u | TotalPrims=%u | Skipped=%u | skip_small_rt=%d | skip_add=%d\n\n",
            g_peak_frame_ms, g_peak_stats_count, g_peak_frame_draws, g_peak_frame_prims,
            total_skipped, g_cfg.skip_small_rt, g_cfg.skip_additive);
    fprintf(f, "%-11s | %-6s | %-6s | %-10s | %-7s | %-6s | %-8s | %-8s | %-7s\n",
            "RT_Size", "RT_Fmt", "Blend", "PS_Hash", "PS_Size", "Draws", "Prims", "MaxPrims", "Skipped");
    fprintf(f, "------------+--------+--------+------------+---------+--------+----------+----------+--------\n");

    for (int i = 0; i < g_peak_stats_count; i++) {
        const PassStat *s = &g_peak_stats[i];
        char sz[32];
        snprintf(sz, sizeof(sz), "%ux%u", s->rt_w, s->rt_h);
        fprintf(f, "%-11s | %6d | %-6s | 0x%08X | %7u | %6u | %8u | %8u | %7u\n",
                sz, (int)s->rt_fmt, blend_name(s->blend_mode), s->ps_hash, s->ps_bytes,
                s->draws, s->prims, s->max_prims, s->skipped);
    }
    fclose(f);
    log_file_only("Saved 3s peak frame (%.2fms, %d groups, %u draws, %u prims) to chuni_passes.log",
                  g_peak_frame_ms, g_peak_stats_count, g_peak_frame_draws, g_peak_frame_prims);
    osd_show("[F9] Peak saved (%.1fms, %u draws) -> chuni_passes.log",
             g_peak_frame_ms, g_peak_frame_draws);
}

/* -------------------------------------------------------------------------
 * Window resizing helper
 * ------------------------------------------------------------------------- */
static void apply_window_size(HWND hwnd, const char *reason) {
    if (!g_active || !hwnd || !IsWindow(hwnd)) return;
    if (InterlockedCompareExchange(&g_in_resize, 1, 0) != 0) return;

    LONG style = GetWindowLongA(hwnd, GWL_STYLE);
    LONG exstyle = GetWindowLongA(hwnd, GWL_EXSTYLE);
    int win_w = g_target_w;
    int win_h = g_target_h;
    int win_x = g_target_x;
    int win_y = g_target_y;

    if (g_cfg.borderless) {
        LONG new_style = (style & ~(WS_CAPTION | WS_THICKFRAME | WS_MINIMIZEBOX | WS_MAXIMIZEBOX | WS_SYSMENU)) | WS_POPUP;
        if (new_style != style) {
            SetWindowLongA(hwnd, GWL_STYLE, new_style);
            style = new_style;
        }
        LONG new_ex = exstyle & ~(WS_EX_DLGMODALFRAME | WS_EX_CLIENTEDGE | WS_EX_STATICEDGE | WS_EX_WINDOWEDGE);
        if (new_ex != exstyle) {
            SetWindowLongA(hwnd, GWL_EXSTYLE, new_ex);
            exstyle = new_ex;
        }
    } else {
        RECT r = { 0, 0, g_target_w, g_target_h };
        AdjustWindowRectEx(&r, (DWORD)style, FALSE, (DWORD)exstyle);
        win_w = r.right - r.left;
        win_h = r.bottom - r.top;
    }

    BOOL ok = SetWindowPos(hwnd, HWND_TOP, win_x, win_y, win_w, win_h,
                           SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER);

    RECT cr = {0}, wr = {0};
    GetClientRect(hwnd, &cr);
    GetWindowRect(hwnd, &wr);
    log_msg("apply_window_size(%s) hwnd=%p ok=%d -> win=%dx%d client=%ldx%ld pos=(%ld,%ld)",
            reason, (void *)hwnd, ok, win_w, win_h,
            cr.right - cr.left, cr.bottom - cr.top, wr.left, wr.top);

    InterlockedExchange(&g_in_resize, 0);
}

static void check_and_fix_window(HWND hwnd, const char *reason) {
    if (!g_active || !hwnd || !IsWindow(hwnd)) return;
    RECT cr;
    if (GetClientRect(hwnd, &cr)) {
        int cw = cr.right - cr.left;
        int ch = cr.bottom - cr.top;
        if (cw != g_target_w || ch != g_target_h) {
            apply_window_size(hwnd, reason);
        }
    }
}

/* -------------------------------------------------------------------------
 * IAT & Vtable hooking helpers
 * ------------------------------------------------------------------------- */
static void *get_iat_entry(HMODULE mod, const char *target_dll, const char *target_func, void ***out_slot) {
    if (!mod) return NULL;
    BYTE *base = (BYTE *)mod;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER *)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return NULL;

    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return NULL;

    IMAGE_DATA_DIRECTORY imp_dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!imp_dir.VirtualAddress) return NULL;

    IMAGE_IMPORT_DESCRIPTOR *imp = (IMAGE_IMPORT_DESCRIPTOR *)(base + imp_dir.VirtualAddress);
    for (; imp->Name; imp++) {
        const char *dll = (const char *)(base + imp->Name);
        if (_stricmp(dll, target_dll) != 0) continue;

        IMAGE_THUNK_DATA *orig_thunk = (IMAGE_THUNK_DATA *)(base + (imp->OriginalFirstThunk ? imp->OriginalFirstThunk : imp->FirstThunk));
        IMAGE_THUNK_DATA *iat_thunk  = (IMAGE_THUNK_DATA *)(base + imp->FirstThunk);

        for (; orig_thunk->u1.AddressOfData; orig_thunk++, iat_thunk++) {
            if (IMAGE_SNAP_BY_ORDINAL(orig_thunk->u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME *ibn = (IMAGE_IMPORT_BY_NAME *)(base + orig_thunk->u1.AddressOfData);
            if (strcmp((const char *)ibn->Name, target_func) == 0) {
                if (out_slot) *out_slot = (void **)&iat_thunk->u1.Function;
                return (void *)iat_thunk->u1.Function;
            }
        }
    }
    return NULL;
}

static void *patch_iat_slot(void **slot, void *hook_fn) {
    if (!slot) return NULL;
    void *cur = *slot;
    if (cur == hook_fn) return NULL;

    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old_prot)) {
        return NULL;
    }
    *slot = hook_fn;
    VirtualProtect(slot, sizeof(void *), old_prot, &old_prot);
    return cur;
}

static void *patch_vtable(void *iface, int index, void *hook_fn) {
    if (!iface) return NULL;
    void **vtable = *(void ***)iface;
    if (!vtable) return NULL;
    DWORD old_prot = 0;
    if (!VirtualProtect(&vtable[index], sizeof(void *), PAGE_READWRITE, &old_prot)) {
        return NULL;
    }
    void *prev = vtable[index];
    if (prev != hook_fn) {
        vtable[index] = hook_fn;
    }
    VirtualProtect(&vtable[index], sizeof(void *), old_prot, &old_prot);
    return prev;
}

/* -------------------------------------------------------------------------
 * Hooked Direct3D9 Device methods
 * ------------------------------------------------------------------------- */
static void scale_rt_dims(UINT *w, UINT *h, const char *tag) {
    if (!g_native_active) return;
    if (*w == 1920 && *h == 1080) {
        log_file_only("%s scale 1920x1080 -> %dx%d", tag, g_render_w, g_render_h);
        *w = (UINT)g_render_w;
        *h = (UINT)g_render_h;
    }
}

static HRESULT STDMETHODCALLTYPE hook_CreateTexture(
    IDirect3DDevice9 *self, UINT Width, UINT Height, UINT Levels, DWORD Usage,
    D3DFORMAT Format, D3DPOOL Pool, IDirect3DTexture9 **ppTexture, HANDLE *pSharedHandle)
{
    if (Usage & D3DUSAGE_RENDERTARGET) {
        if (g_cfg.force_sdr_rt && Format == D3DFMT_A16B16G16R16F) {
            log_file_only("CreateTexture RT HDR->SDR: %ux%u (113 -> 21)", Width, Height);
            Format = D3DFMT_A8R8G8B8;
        }
        scale_rt_dims(&Width, &Height, "CreateTexture RT");
    }
    return orig_CreateTexture(self, Width, Height, Levels, Usage, Format, Pool, ppTexture, pSharedHandle);
}

static HRESULT STDMETHODCALLTYPE hook_CreateRenderTarget(
    IDirect3DDevice9 *self, UINT Width, UINT Height, D3DFORMAT Format,
    D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Lockable,
    IDirect3DSurface9 **ppSurface, HANDLE *pSharedHandle)
{
    if (g_cfg.force_sdr_rt && Format == D3DFMT_A16B16G16R16F) {
        log_file_only("CreateRenderTarget HDR->SDR: %ux%u (113 -> 21)", Width, Height);
        Format = D3DFMT_A8R8G8B8;
    }
    scale_rt_dims(&Width, &Height, "CreateRenderTarget");
    return orig_CreateRenderTarget(self, Width, Height, Format, MultiSample, MultisampleQuality, Lockable, ppSurface, pSharedHandle);
}

static HRESULT STDMETHODCALLTYPE hook_CreateDepthStencilSurface(
    IDirect3DDevice9 *self, UINT Width, UINT Height, D3DFORMAT Format,
    D3DMULTISAMPLE_TYPE MultiSample, DWORD MultisampleQuality, BOOL Discard,
    IDirect3DSurface9 **ppSurface, HANDLE *pSharedHandle)
{
    if (g_native_active) {
        log_file_only("CreateDepthStencilSurface: req %ux%u fmt=%d", Width, Height, (int)Format);
        scale_rt_dims(&Width, &Height, "CreateDepthStencilSurface");
    }
    return orig_CreateDepthStencilSurface(self, Width, Height, Format, MultiSample, MultisampleQuality, Discard, ppSurface, pSharedHandle);
}

static void scale_rect_if_needed(const RECT *in, RECT *out, const RECT **ppOut, UINT max_w, UINT max_h) {
    if (!in) { *ppOut = NULL; return; }
    *out = *in;
    if (g_native_active &&
        (in->right > (LONG)max_w || in->bottom > (LONG)max_h ||
         (in->right == 1920 && in->bottom == 1080))) {
        out->left = (LONG)(in->left * g_scale_x + 0.5);
        out->top = (LONG)(in->top * g_scale_y + 0.5);
        out->right = (LONG)(in->right * g_scale_x + 0.5);
        out->bottom = (LONG)(in->bottom * g_scale_y + 0.5);
        if (out->right > (LONG)max_w) out->right = (LONG)max_w;
        if (out->bottom > (LONG)max_h) out->bottom = (LONG)max_h;
        if (out->left < 0) out->left = 0;
        if (out->top < 0) out->top = 0;
    }
    *ppOut = out;
}

static HRESULT STDMETHODCALLTYPE hook_StretchRect(
    IDirect3DDevice9 *self, IDirect3DSurface9 *pSrc, const RECT *pSrcRect,
    IDirect3DSurface9 *pDst, const RECT *pDstRect, D3DTEXTUREFILTERTYPE Filter)
{
    if (g_native_active && (pSrcRect || pDstRect)) {
        if (g_sr_log_count < 8) {
            g_sr_log_count++;
            log_file_only("StretchRect src=%p(%ld,%ld,%ld,%ld) dst=%p(%ld,%ld,%ld,%ld)",
                          (void *)pSrc,
                          pSrcRect ? pSrcRect->left : -1, pSrcRect ? pSrcRect->top : -1,
                          pSrcRect ? pSrcRect->right : -1, pSrcRect ? pSrcRect->bottom : -1,
                          (void *)pDst,
                          pDstRect ? pDstRect->left : -1, pDstRect ? pDstRect->top : -1,
                          pDstRect ? pDstRect->right : -1, pDstRect ? pDstRect->bottom : -1);
        }
        RECT sr, dr;
        const RECT *psr = NULL, *pdr = NULL;
        D3DSURFACE_DESC sd = {0}, dd = {0};
        UINT sw = (UINT)g_render_w, sh = (UINT)g_render_h;
        UINT dw = (UINT)g_render_w, dh = (UINT)g_render_h;
        if (pSrc && SUCCEEDED(pSrc->lpVtbl->GetDesc(pSrc, &sd))) { sw = sd.Width; sh = sd.Height; }
        if (pDst && SUCCEEDED(pDst->lpVtbl->GetDesc(pDst, &dd))) { dw = dd.Width; dh = dd.Height; }
        scale_rect_if_needed(pSrcRect, &sr, &psr, sw, sh);
        scale_rect_if_needed(pDstRect, &dr, &pdr, dw, dh);
        return orig_StretchRect(self, pSrc, psr, pDst, pdr, Filter);
    }
    return orig_StretchRect(self, pSrc, pSrcRect, pDst, pDstRect, Filter);
}

static HRESULT STDMETHODCALLTYPE hook_SetViewport(
    IDirect3DDevice9 *self, const D3DVIEWPORT9 *pViewport)
{
    if (g_native_active && pViewport) {
        D3DVIEWPORT9 vp = *pViewport;
        int scaled = 0;
        if (vp.Width > g_cur_rt_w || vp.Height > g_cur_rt_h ||
            (vp.X + vp.Width > g_cur_rt_w) || (vp.Y + vp.Height > g_cur_rt_h)) {
            vp.X = (DWORD)(vp.X * g_scale_x + 0.5);
            vp.Y = (DWORD)(vp.Y * g_scale_y + 0.5);
            vp.Width = (DWORD)(vp.Width * g_scale_x + 0.5);
            vp.Height = (DWORD)(vp.Height * g_scale_y + 0.5);
            if (vp.X >= g_cur_rt_w) vp.X = 0;
            if (vp.Y >= g_cur_rt_h) vp.Y = 0;
            if (vp.X + vp.Width > g_cur_rt_w) vp.Width = g_cur_rt_w - vp.X;
            if (vp.Y + vp.Height > g_cur_rt_h) vp.Height = g_cur_rt_h - vp.Y;
            scaled = 1;
        }
        if (g_vp_log_count < 15) {
            g_vp_log_count++;
            log_file_only("SetViewport #%d: (%lu,%lu %lux%lu) rt=%ux%u -> (%lu,%lu %lux%lu) scaled=%d",
                          g_vp_log_count,
                          (unsigned long)pViewport->X, (unsigned long)pViewport->Y,
                          (unsigned long)pViewport->Width, (unsigned long)pViewport->Height,
                          g_cur_rt_w, g_cur_rt_h,
                          (unsigned long)vp.X, (unsigned long)vp.Y,
                          (unsigned long)vp.Width, (unsigned long)vp.Height, scaled);
        }
        return orig_SetViewport(self, &vp);
    }
    return orig_SetViewport(self, pViewport);
}

static HRESULT STDMETHODCALLTYPE hook_SetScissorRect(
    IDirect3DDevice9 *self, const RECT *pRect)
{
    if (g_native_active && pRect) {
        RECT r = *pRect;
        int scaled = 0;
        if (r.right > (LONG)g_cur_rt_w || r.bottom > (LONG)g_cur_rt_h ||
            (r.right == 1920 && r.bottom == 1080)) {
            r.left = (LONG)(r.left * g_scale_x + 0.5);
            r.top = (LONG)(r.top * g_scale_y + 0.5);
            r.right = (LONG)(r.right * g_scale_x + 0.5);
            r.bottom = (LONG)(r.bottom * g_scale_y + 0.5);
            if (r.left < 0) r.left = 0;
            if (r.top < 0) r.top = 0;
            if (r.right > (LONG)g_cur_rt_w) r.right = (LONG)g_cur_rt_w;
            if (r.bottom > (LONG)g_cur_rt_h) r.bottom = (LONG)g_cur_rt_h;
            scaled = 1;
        }
        if (g_sc_log_count < 10) {
            g_sc_log_count++;
            log_file_only("SetScissorRect #%d: (%ld,%ld,%ld,%ld) rt=%ux%u -> (%ld,%ld,%ld,%ld) scaled=%d",
                          g_sc_log_count,
                          pRect->left, pRect->top, pRect->right, pRect->bottom,
                          g_cur_rt_w, g_cur_rt_h,
                          r.left, r.top, r.right, r.bottom, scaled);
        }
        return orig_SetScissorRect(self, &r);
    }
    return orig_SetScissorRect(self, pRect);
}

static HRESULT STDMETHODCALLTYPE hook_SetFVF(IDirect3DDevice9 *self, DWORD FVF) {
    if (g_native_active && g_fvf_log_count < 10) {
        g_fvf_log_count++;
        log_file_only("SetFVF #%d: 0x%08lX (XYZRHW=%d)",
                      g_fvf_log_count, (unsigned long)FVF, (FVF & D3DFVF_XYZRHW) ? 1 : 0);
    }
    return orig_SetFVF(self, FVF);
}

static HRESULT STDMETHODCALLTYPE hook_SetRenderTarget(
    IDirect3DDevice9 *self,
    DWORD RenderTargetIndex,
    IDirect3DSurface9 *pRenderTarget)
{
    if (RenderTargetIndex == 0) {
        if (pRenderTarget) {
            D3DSURFACE_DESC desc;
            if (SUCCEEDED(pRenderTarget->lpVtbl->GetDesc(pRenderTarget, &desc))) {
                g_cur_rt_w = desc.Width;
                g_cur_rt_h = desc.Height;
                g_cur_rt_fmt = desc.Format;
            }
        } else {
            g_cur_rt_w = (UINT)g_bb_w;
            g_cur_rt_h = (UINT)g_bb_h;
            g_cur_rt_fmt = D3DFMT_UNKNOWN;
        }
    }
    return orig_SetRenderTarget(self, RenderTargetIndex, pRenderTarget);
}

static HRESULT STDMETHODCALLTYPE hook_SetRenderState(
    IDirect3DDevice9 *self,
    D3DRENDERSTATETYPE State,
    DWORD Value)
{
    if (State == D3DRS_ALPHABLENDENABLE) g_rs_alpha_blend = Value;
    else if (State == D3DRS_SRCBLEND) g_rs_src_blend = Value;
    else if (State == D3DRS_DESTBLEND) g_rs_dest_blend = Value;

    if (g_cfg.low_quality) {
        if (State == D3DRS_MULTISAMPLEANTIALIAS || State == D3DRS_ANTIALIASEDLINEENABLE) {
            Value = FALSE;
        }
    }
    return orig_SetRenderState(self, State, Value);
}

static HRESULT STDMETHODCALLTYPE hook_SetSamplerState(
    IDirect3DDevice9 *self,
    DWORD Sampler,
    D3DSAMPLERSTATETYPE Type,
    DWORD Value)
{
    if (g_cfg.low_quality) {
        if (Type == D3DSAMP_MAXANISOTROPY) {
            Value = 1;
        } else if ((Type == D3DSAMP_MINFILTER || Type == D3DSAMP_MAGFILTER) &&
                   Value == D3DTEXF_ANISOTROPIC) {
            Value = D3DTEXF_LINEAR;
        }
    }
    return orig_SetSamplerState(self, Sampler, Type, Value);
}

static HRESULT STDMETHODCALLTYPE hook_SetPixelShader(
    IDirect3DDevice9 *self,
    IDirect3DPixelShader9 *pShader)
{
    get_ps_info(pShader, &g_cur_ps_hash, &g_cur_ps_bytes);
    return orig_SetPixelShader(self, pShader);
}

static HRESULT STDMETHODCALLTYPE hook_DrawPrimitive(
    IDirect3DDevice9 *self, D3DPRIMITIVETYPE Type, UINT StartVertex, UINT PrimitiveCount)
{
    int skip = should_skip_draw(PrimitiveCount);
    record_draw(PrimitiveCount, skip);
    if (skip) return D3D_OK;
    return orig_DrawPrimitive(self, Type, StartVertex, PrimitiveCount);
}

static HRESULT STDMETHODCALLTYPE hook_DrawIndexedPrimitive(
    IDirect3DDevice9 *self, D3DPRIMITIVETYPE Type, INT BaseVertexIndex,
    UINT MinVertexIndex, UINT NumVertices, UINT startIndex, UINT primCount)
{
    int skip = should_skip_draw(primCount);
    record_draw(primCount, skip);
    if (skip) return D3D_OK;
    return orig_DrawIndexedPrimitive(self, Type, BaseVertexIndex, MinVertexIndex, NumVertices, startIndex, primCount);
}

static HRESULT STDMETHODCALLTYPE hook_DrawPrimitiveUP(
    IDirect3DDevice9 *self, D3DPRIMITIVETYPE Type, UINT PrimitiveCount,
    const void *pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
    int skip = should_skip_draw(PrimitiveCount);
    record_draw(PrimitiveCount, skip);
    if (skip) return D3D_OK;
    return orig_DrawPrimitiveUP(self, Type, PrimitiveCount, pVertexStreamZeroData, VertexStreamZeroStride);
}

static HRESULT STDMETHODCALLTYPE hook_DrawIndexedPrimitiveUP(
    IDirect3DDevice9 *self, D3DPRIMITIVETYPE Type, UINT MinVertexIndex,
    UINT NumVertices, UINT PrimitiveCount, const void *pIndexData,
    D3DFORMAT IndexDataFormat, const void *pVertexStreamZeroData, UINT VertexStreamZeroStride)
{
    int skip = should_skip_draw(PrimitiveCount);
    record_draw(PrimitiveCount, skip);
    if (skip) return D3D_OK;
    return orig_DrawIndexedPrimitiveUP(self, Type, MinVertexIndex, NumVertices, PrimitiveCount,
                                       pIndexData, IndexDataFormat, pVertexStreamZeroData, VertexStreamZeroStride);
}

static void handle_hotkeys(void) {
    if (!g_cfg.hotkeys) return;
    int f7 = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    int f8 = (GetAsyncKeyState(VK_F8) & 0x8000) != 0;
    int f9 = (GetAsyncKeyState(VK_F9) & 0x8000) != 0;
    int f10 = (GetAsyncKeyState(VK_F10) & 0x8000) != 0;

    if (f7 && !g_prev_f7) {
        g_cfg.skip_3d_min_prims = (g_cfg.skip_3d_min_prims > 0) ? 0 : 500;
        log_file_only("F7 pressed: skip_3d_min_prims=%d", g_cfg.skip_3d_min_prims);
        osd_show("[F7] 3D BG Filter (>=500 prims): %s",
                 (g_cfg.skip_3d_min_prims > 0) ? "DISABLED (BG OFF)" : "ENABLED (BG ON)");
    }
    if (f9 && !g_prev_f9) {
        g_capture_frames_left = 180; /* ~3 seconds peak-frame scan */
        g_capturing_frame = 0;
        g_peak_frame_ms = -1.0;
        g_peak_frame_draws = 0;
        g_peak_frame_prims = 0;
        g_peak_stats_count = 0;
        log_file_only("F9 pressed: scanning 180 frames (3s) for peak frame...");
        osd_show("[F9] Scanning 3s peak frame...");
    }
    if (f10 && !g_prev_f10) {
        g_cfg.skip_small_rt = !g_cfg.skip_small_rt;
        log_file_only("F10 pressed: skip_small_rt=%d", g_cfg.skip_small_rt);
        osd_show("[F10] Bloom/Small RT: %s",
                 g_cfg.skip_small_rt ? "DISABLED" : "ENABLED");
    }
    if (f8 && !g_prev_f8) {
        g_cfg.skip_small_rt = 0;
        g_cfg.skip_additive = 0;
        g_cfg.skip_3d_min_prims = 0;
        log_file_only("F8 pressed: reset all filters to 0");
        osd_show("[F8] Reset: BG=ON, Bloom=ON, Hold/Slide=ON");
    }

    g_prev_f7 = f7;
    g_prev_f8 = f8;
    g_prev_f9 = f9;
    g_prev_f10 = f10;
}

static void apply_frame_limiter(void) {
    if (g_cfg.max_fps <= 0 || g_qpc_freq.QuadPart <= 0) return;
    LONGLONG interval = g_qpc_freq.QuadPart / (LONGLONG)g_cfg.max_fps;
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    if (g_pace_next.QuadPart == 0 || now.QuadPart > g_pace_next.QuadPart + interval * 2) {
        g_pace_next.QuadPart = now.QuadPart + interval;
        return;
    }

    LONGLONG remain = g_pace_next.QuadPart - now.QuadPart;
    if (remain > 0) {
        double rem_ms = (double)remain * 1000.0 / (double)g_qpc_freq.QuadPart;
        if (rem_ms > 2.0) {
            Sleep((DWORD)(rem_ms - 1.5));
        }
        do {
            QueryPerformanceCounter(&now);
        } while (now.QuadPart < g_pace_next.QuadPart);
    }
    g_pace_next.QuadPart += interval;
}

static HRESULT STDMETHODCALLTYPE hook_Present(
    IDirect3DDevice9 *self,
    const RECT *pSourceRect,
    const RECT *pDestRect,
    HWND hDestWindowOverride,
    const RGNDATA *pDirtyRegion)
{
    if (g_qpc_freq.QuadPart == 0) QueryPerformanceFrequency(&g_qpc_freq);
    apply_frame_limiter();
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    double frame_ms = 0.0;
    if (g_last_present.QuadPart != 0 && g_qpc_freq.QuadPart > 0) {
        frame_ms = (double)(now.QuadPart - g_last_present.QuadPart) * 1000.0 / (double)g_qpc_freq.QuadPart;
        if (g_cfg.show_fps && frame_ms > 0.0 && frame_ms < 2000.0) {
            g_fps_disp_sum += frame_ms;
            g_fps_disp_count++;
            DWORD tick = GetTickCount();
            if (tick - g_fps_last_update >= 350 && g_fps_disp_count > 0) {
                double avg = g_fps_disp_sum / (double)g_fps_disp_count;
                double fps = (avg > 0.0) ? (1000.0 / avg) : 0.0;
                g_fps_color_state = (fps >= 55.0) ? 2 : (fps >= 40.0 ? 1 : 0);
                if (g_osd_cs_init) EnterCriticalSection(&g_osd_cs);
                snprintf(g_fps_text, sizeof(g_fps_text), "FPS: %.1f (%.1fms)", fps, avg);
                if (g_osd_cs_init) LeaveCriticalSection(&g_osd_cs);
                if (g_fps_hwnd && IsWindow(g_fps_hwnd)) {
                    PostMessageA(g_fps_hwnd, WM_APP + 2, 0, 0);
                }
                g_fps_disp_sum = 0.0;
                g_fps_disp_count = 0;
                g_fps_last_update = tick;
            }
        }
        if (g_cfg.perf_log && frame_ms > 0.0 && frame_ms < 2000.0) {
            g_ft_sum += frame_ms;
            if (frame_ms < g_ft_min) g_ft_min = frame_ms;
            if (frame_ms > g_ft_max) g_ft_max = frame_ms;
            g_ft_count++;
            if (g_ft_count >= 120) {
                double avg = g_ft_sum / (double)g_ft_count;
                double fps = (avg > 0.0) ? (1000.0 / avg) : 0.0;
                log_file_only("PERF: FPS=%.1f avg=%.2fms min=%.2fms max=%.2fms (small_rt=%d sdr=%d add=%d)",
                              fps, avg, g_ft_min, g_ft_max,
                              g_cfg.skip_small_rt, g_cfg.force_sdr_rt, g_cfg.skip_additive);
                g_ft_sum = 0.0; g_ft_min = 9999.0; g_ft_max = 0.0; g_ft_count = 0;
            }
        }
    }
    g_last_present = now;

    /* Finish capturing current frame and keep the heaviest one */
    if (g_capturing_frame) {
        if (frame_ms > g_peak_frame_ms ||
            (g_peak_stats_count == 0 && g_cur_stats_count > 0)) {
            g_peak_frame_ms = frame_ms;
            g_peak_frame_draws = g_cur_frame_draws;
            g_peak_frame_prims = g_cur_frame_prims;
            g_peak_stats_count = g_cur_stats_count;
            memcpy(g_peak_stats, g_cur_stats, (size_t)g_cur_stats_count * sizeof(PassStat));
        }
        g_capturing_frame = 0;
        g_capture_frames_left--;
        if (g_capture_frames_left <= 0) {
            dump_peak_report();
        }
    }

    handle_hotkeys();

    if (g_capture_frames_left > 0) {
        g_cur_stats_count = 0;
        g_cur_frame_draws = 0;
        g_cur_frame_prims = 0;
        g_capturing_frame = 1;
    }

    HWND target = hDestWindowOverride ? hDestWindowOverride : g_game_hwnd;
    if (g_active && target) {
        check_and_fix_window(target, "Present");
        if (!g_present_logged) {
            g_present_logged = 1;
            RECT cr = {0};
            GetClientRect(target, &cr);
            log_msg("First Present! target=%p ClientRect=%ldx%ld",
                    (void *)target, cr.right - cr.left, cr.bottom - cr.top);
        }
    }
    return orig_Present(self, pSourceRect, pDestRect, hDestWindowOverride, pDirtyRegion);
}

static HRESULT STDMETHODCALLTYPE hook_Reset(
    IDirect3DDevice9 *self,
    D3DPRESENT_PARAMETERS *pPresentationParameters);

static void hook_device_vtable(IDirect3DDevice9 *dev) {
    void *prev;
    #define HOOK_VT(idx, fn, orig) \
        prev = patch_vtable(dev, idx, (void *)fn); \
        if (prev && prev != (void *)fn) orig = (__typeof__(orig))prev

    HOOK_VT(16, hook_Reset, orig_Reset);
    HOOK_VT(17, hook_Present, orig_Present);
    HOOK_VT(23, hook_CreateTexture, orig_CreateTexture);
    HOOK_VT(28, hook_CreateRenderTarget, orig_CreateRenderTarget);
    HOOK_VT(29, hook_CreateDepthStencilSurface, orig_CreateDepthStencilSurface);
    HOOK_VT(34, hook_StretchRect, orig_StretchRect);
    HOOK_VT(37, hook_SetRenderTarget, orig_SetRenderTarget);
    HOOK_VT(47, hook_SetViewport, orig_SetViewport);
    HOOK_VT(57, hook_SetRenderState, orig_SetRenderState);
    HOOK_VT(69, hook_SetSamplerState, orig_SetSamplerState);
    HOOK_VT(75, hook_SetScissorRect, orig_SetScissorRect);
    HOOK_VT(81, hook_DrawPrimitive, orig_DrawPrimitive);
    HOOK_VT(82, hook_DrawIndexedPrimitive, orig_DrawIndexedPrimitive);
    HOOK_VT(83, hook_DrawPrimitiveUP, orig_DrawPrimitiveUP);
    HOOK_VT(84, hook_DrawIndexedPrimitiveUP, orig_DrawIndexedPrimitiveUP);
    HOOK_VT(89, hook_SetFVF, orig_SetFVF);
    HOOK_VT(107, hook_SetPixelShader, orig_SetPixelShader);
    #undef HOOK_VT
}

static HRESULT STDMETHODCALLTYPE hook_Reset(
    IDirect3DDevice9 *self,
    D3DPRESENT_PARAMETERS *pPresentationParameters)
{
    if (pPresentationParameters && g_cfg.enable) {
        if (g_native_active && g_render_w > 0 && g_render_h > 0) {
            pPresentationParameters->BackBufferWidth = (UINT)g_render_w;
            pPresentationParameters->BackBufferHeight = (UINT)g_render_h;
            pPresentationParameters->Windowed = TRUE;
            pPresentationParameters->FullScreen_RefreshRateInHz = 0;
        } else if (pPresentationParameters->BackBufferWidth < 1920 ||
                   pPresentationParameters->BackBufferHeight < 1080) {
            log_msg("Reset OVERRIDE: bb %ux%u -> 1920x1080",
                    pPresentationParameters->BackBufferWidth,
                    pPresentationParameters->BackBufferHeight);
            pPresentationParameters->BackBufferWidth = 1920;
            pPresentationParameters->BackBufferHeight = 1080;
            pPresentationParameters->FullScreen_RefreshRateInHz = 0;
        }
        if (g_cfg.vsync_off || g_cfg.max_fps == 0 || g_cfg.max_fps > 60) {
            pPresentationParameters->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        }
    }
    HRESULT hr = orig_Reset(self, pPresentationParameters);
    if (SUCCEEDED(hr) && pPresentationParameters) {
        g_bb_w = (int)pPresentationParameters->BackBufferWidth;
        g_bb_h = (int)pPresentationParameters->BackBufferHeight;
        g_cur_rt_w = (UINT)g_bb_w;
        g_cur_rt_h = (UINT)g_bb_h;
        if (!g_native_active) {
            compute_target_rect(g_bb_w, g_bb_h);
        }
        if (g_active && g_game_hwnd) {
            apply_window_size(g_game_hwnd, "Reset");
        }
        log_msg("Device Reset OK (BackBuffer=%dx%d Windowed=%d native=%d)",
                g_bb_w, g_bb_h, pPresentationParameters->Windowed, g_native_active);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_CreateDevice(
    IDirect3D9 *self,
    UINT Adapter,
    D3DDEVTYPE DeviceType,
    HWND hFocusWindow,
    DWORD BehaviorFlags,
    D3DPRESENT_PARAMETERS *pPresentationParameters,
    IDirect3DDevice9 **ppReturnedDeviceInterface)
{
    if (pPresentationParameters) {
        log_msg("CreateDevice BEFORE: hwnd=%p devWin=%p bb=%ux%u windowed=%d swap=%d",
                (void *)hFocusWindow, (void *)pPresentationParameters->hDeviceWindow,
                pPresentationParameters->BackBufferWidth,
                pPresentationParameters->BackBufferHeight,
                pPresentationParameters->Windowed,
                pPresentationParameters->SwapEffect);

        compute_target_rect(1920, 1080);

        int req_rw = (g_cfg.render_width > 0) ? g_cfg.render_width : g_target_w;
        int req_rh = (g_cfg.render_height > 0) ? g_cfg.render_height : g_target_h;
        if (g_cfg.native_res && (g_cfg.render_width > 0 || g_cfg.render_height > 0) &&
            (g_target_w <= 0 || g_target_h <= 0)) {
            g_target_w = GetSystemMetrics(SM_CXSCREEN);
            g_target_h = GetSystemMetrics(SM_CYSCREEN);
            g_target_x = 0;
            g_target_y = 0;
            g_active = 1;
            if (req_rw <= 0) req_rw = g_target_w;
            if (req_rh <= 0) req_rh = g_target_h;
        }

        if (g_cfg.native_res && req_rw > 0 && req_rh > 0 &&
            (req_rw < 1920 || req_rh < 1080 || g_cfg.render_width > 0 || g_cfg.render_height > 0)) {
            g_native_active = 1;
            g_render_w = req_rw;
            g_render_h = req_rh;
            g_scale_x = (double)g_render_w / 1920.0;
            g_scale_y = (double)g_render_h / 1080.0;
            pPresentationParameters->BackBufferWidth = (UINT)g_render_w;
            pPresentationParameters->BackBufferHeight = (UINT)g_render_h;
            pPresentationParameters->Windowed = TRUE;
            pPresentationParameters->FullScreen_RefreshRateInHz = 0;
            log_msg("CreateDevice NATIVE_RES: render=%dx%d -> window=%dx%d (scale %.4f x %.4f)",
                    g_render_w, g_render_h, g_target_w, g_target_h, g_scale_x, g_scale_y);
        } else {
            g_native_active = 0;
            g_render_w = 1920;
            g_render_h = 1080;
            if (pPresentationParameters->BackBufferWidth < 1920 ||
                pPresentationParameters->BackBufferHeight < 1080) {
                log_msg("CreateDevice OVERRIDE: bb %ux%u -> 1920x1080",
                        pPresentationParameters->BackBufferWidth,
                        pPresentationParameters->BackBufferHeight);
                pPresentationParameters->BackBufferWidth = 1920;
                pPresentationParameters->BackBufferHeight = 1080;
                pPresentationParameters->Windowed = TRUE;
                pPresentationParameters->FullScreen_RefreshRateInHz = 0;
            }
        }
        if (g_cfg.vsync_off || g_cfg.max_fps == 0 || g_cfg.max_fps > 60) {
            pPresentationParameters->PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
            log_msg("CreateDevice OVERRIDE: PresentationInterval -> IMMEDIATE (vsync_off=%d max_fps=%d)",
                    g_cfg.vsync_off, g_cfg.max_fps);
        }
    }

    HRESULT hr = orig_CreateDevice(self, Adapter, DeviceType, hFocusWindow,
                                   BehaviorFlags, pPresentationParameters, ppReturnedDeviceInterface);
    log_msg("CreateDevice AFTER: hr=0x%08lX", (unsigned long)hr);

    if (SUCCEEDED(hr) && ppReturnedDeviceInterface && *ppReturnedDeviceInterface) {
        InterlockedExchange(&g_device_created, 1);

        HWND hwnd = (pPresentationParameters && pPresentationParameters->hDeviceWindow)
                    ? pPresentationParameters->hDeviceWindow : hFocusWindow;
        g_game_hwnd = hwnd;

        if (pPresentationParameters) {
            g_bb_w = (int)pPresentationParameters->BackBufferWidth;
            g_bb_h = (int)pPresentationParameters->BackBufferHeight;
        }
        if (g_bb_w <= 0 || g_bb_h <= 0) {
            g_bb_w = g_native_active ? g_render_w : 1920;
            g_bb_h = g_native_active ? g_render_h : 1080;
        }
        g_cur_rt_w = (UINT)g_bb_w;
        g_cur_rt_h = (UINT)g_bb_h;

        if (!g_native_active) {
            compute_target_rect(g_bb_w, g_bb_h);
        }
        if (g_active && g_game_hwnd) {
            apply_window_size(g_game_hwnd, "CreateDevice");
        }

        IDirect3DDevice9 *dev = *ppReturnedDeviceInterface;
        hook_device_vtable(dev);
        if (g_cfg.low_quality) {
            orig_SetRenderState(dev, D3DRS_MULTISAMPLEANTIALIAS, FALSE);
            orig_SetRenderState(dev, D3DRS_ANTIALIASEDLINEENABLE, FALSE);
        }
        log_msg("Hooked D3D9 vtable (native=%d bb=%dx%d low_q=%d small_rt=%d sdr=%d 3d_min=%d)",
                g_native_active, g_bb_w, g_bb_h,
                g_cfg.low_quality, g_cfg.skip_small_rt, g_cfg.force_sdr_rt,
                g_cfg.skip_3d_min_prims);
    }
    return hr;
}

static UINT get_spoof_hz(void) {
    if (g_cfg.max_fps > g_monitor_hz && g_cfg.max_fps > 60) return (UINT)g_cfg.max_fps;
    if (g_cfg.max_fps == 0 && g_monitor_hz < 120) return 120;
    return 0;
}

static BOOL WINAPI hook_EnumDisplaySettingsA(LPCSTR lpszDeviceName, DWORD iModeNum, DEVMODEA *lpDevMode) {
    BOOL ok = orig_EnumDisplaySettingsA(lpszDeviceName, iModeNum, lpDevMode);
    if (ok && lpDevMode) {
        UINT hz = get_spoof_hz();
        if (hz > 60 && lpDevMode->dmDisplayFrequency > 0 && lpDevMode->dmDisplayFrequency < hz) {
            lpDevMode->dmDisplayFrequency = (DWORD)hz;
            lpDevMode->dmFields |= DM_DISPLAYFREQUENCY;
        }
    }
    return ok;
}

static HRESULT STDMETHODCALLTYPE hook_EnumAdapterModes(
    IDirect3D9 *self, UINT Adapter, D3DFORMAT Format, UINT Mode, D3DDISPLAYMODE *pMode)
{
    HRESULT hr = orig_EnumAdapterModes(self, Adapter, Format, Mode, pMode);
    if (SUCCEEDED(hr) && pMode) {
        UINT hz = get_spoof_hz();
        if (hz > 60 && pMode->RefreshRate > 0 && pMode->RefreshRate < hz) {
            pMode->RefreshRate = hz;
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE hook_GetAdapterDisplayMode(
    IDirect3D9 *self, UINT Adapter, D3DDISPLAYMODE *pMode)
{
    HRESULT hr = orig_GetAdapterDisplayMode(self, Adapter, pMode);
    if (SUCCEEDED(hr) && pMode) {
        UINT hz = get_spoof_hz();
        if (hz > 60 && pMode->RefreshRate < hz) {
            pMode->RefreshRate = hz;
        }
    }
    return hr;
}

static IDirect3D9 *WINAPI hook_Direct3DCreate9(UINT SDKVersion) {
    InterlockedExchange(&g_d3d_created, 1);
    log_msg("Direct3DCreate9(%u) called (orig=%p)", SDKVersion, (void *)orig_Direct3DCreate9);
    IDirect3D9 *d3d = orig_Direct3DCreate9(SDKVersion);
    if (d3d) {
        void *prev = patch_vtable(d3d, 16, (void *)hook_CreateDevice);
        if (prev && prev != (void *)hook_CreateDevice) {
            orig_CreateDevice = (PFN_CreateDevice)prev;
        }
        if (get_spoof_hz() > 60) {
            void *p7 = patch_vtable(d3d, 7, (void *)hook_EnumAdapterModes);
            if (p7 && p7 != (void *)hook_EnumAdapterModes) orig_EnumAdapterModes = (PFN_EnumAdapterModes)p7;
            void *p8 = patch_vtable(d3d, 8, (void *)hook_GetAdapterDisplayMode);
            if (p8 && p8 != (void *)hook_GetAdapterDisplayMode) orig_GetAdapterDisplayMode = (PFN_GetAdapterDisplayMode)p8;
            log_msg("Spoofing D3D9 refresh rate -> %u Hz for max_fps=%d", get_spoof_hz(), g_cfg.max_fps);
        }
        log_msg("Hooked IDirect3D9::CreateDevice (d3d=%p prev=%p)", (void *)d3d, prev);
    }
    return d3d;
}

/* -------------------------------------------------------------------------
 * Watcher thread
 * ------------------------------------------------------------------------- */
typedef struct {
    DWORD pid;
    HWND found;
} FindWinCtx;

static BOOL CALLBACK enum_win_cb(HWND hwnd, LPARAM lParam) {
    FindWinCtx *ctx = (FindWinCtx *)lParam;
    DWORD pid = 0;
    GetWindowThreadProcessId(hwnd, &pid);
    if (pid != ctx->pid) return TRUE;
    if (!IsWindowVisible(hwnd)) return TRUE;

    RECT wr = {0};
    GetWindowRect(hwnd, &wr);
    if ((wr.right - wr.left) >= 640 && (wr.bottom - wr.top) >= 480) {
        ctx->found = hwnd;
        return FALSE;
    }
    return TRUE;
}

static DWORD WINAPI watcher_thread(LPVOID lpParam) {
    (void)lpParam;
    DWORD pid = GetCurrentProcessId();
    HMODULE exe = GetModuleHandleA(NULL);
    HMODULE real_d3d9 = GetModuleHandleA("d3d9.dll");
    void *real_create9 = real_d3d9 ? (void *)GetProcAddress(real_d3d9, "Direct3DCreate9") : NULL;
    log_msg("Watcher started (pid=%lu)", (unsigned long)pid);

    int hooked_d3d = 0;
    int hooked_eds = 0;
    HMODULE real_u32 = GetModuleHandleA("user32.dll");
    void *real_eds = real_u32 ? (void *)GetProcAddress(real_u32, "EnumDisplaySettingsA") : NULL;
    for (int i = 0; i < 600; i++) {
        if (!hooked_d3d) {
            void **slot = NULL;
            void *cur = get_iat_entry(exe, "d3d9.dll", "Direct3DCreate9", &slot);
            if (slot && cur != (void *)hook_Direct3DCreate9 &&
                ((real_create9 && cur != real_create9) || i >= 25)) {
                orig_Direct3DCreate9 = (PFN_Direct3DCreate9)patch_iat_slot(slot, (void *)hook_Direct3DCreate9);
                hooked_d3d = 1;
                log_msg("Chained IAT Direct3DCreate9 after segatools (tick=%d prev=%p)", i, (void *)orig_Direct3DCreate9);
            }
        }
        if (!hooked_eds && get_spoof_hz() > 60) {
            void **slot = NULL;
            void *cur = get_iat_entry(exe, "user32.dll", "EnumDisplaySettingsA", &slot);
            if (slot && cur != (void *)hook_EnumDisplaySettingsA &&
                ((real_eds && cur != real_eds) || i >= 25)) {
                orig_EnumDisplaySettingsA = (PFN_EnumDisplaySettingsA)patch_iat_slot(slot, (void *)hook_EnumDisplaySettingsA);
                hooked_eds = 1;
                log_msg("Chained IAT EnumDisplaySettingsA -> %u Hz (tick=%d prev=%p)",
                        get_spoof_hz(), i, (void *)orig_EnumDisplaySettingsA);
            }
        }

        if (g_game_hwnd && g_active) {
            check_and_fix_window(g_game_hwnd, "watcher-known");
        } else if (!g_device_created && !g_game_hwnd && i >= 100) {
            FindWinCtx ctx = { .pid = pid, .found = NULL };
            EnumWindows(enum_win_cb, (LPARAM)&ctx);
            if (ctx.found && !g_device_created && !g_game_hwnd) {
                RECT cr = {0};
                GetClientRect(ctx.found, &cr);
                g_game_hwnd = ctx.found;
                compute_target_rect(cr.right - cr.left, cr.bottom - cr.top);
                if (g_active) {
                    apply_window_size(ctx.found, "watcher-fallback");
                }
            }
        }
        Sleep(10);
    }

    log_file_only("Watcher finished (d3d=%ld dev=%ld active=%d)",
                  g_d3d_created, g_device_created, g_active);
    return 0;
}

/* -------------------------------------------------------------------------
 * Entry Point
 * ------------------------------------------------------------------------- */
BOOL WINAPI DllMain(HINSTANCE hinstDLL, DWORD fdwReason, LPVOID lpvReserved) {
    (void)lpvReserved;
    if (fdwReason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinstDLL);
        InitializeCriticalSection(&g_log_cs);
        g_log_cs_init = 1;
        InitializeCriticalSection(&g_osd_cs);
        g_osd_cs_init = 1;
        init_paths();
        load_config();

        if (g_cfg.log_enable && g_log_path[0]) {
            FILE *f = fopen(g_log_path, "w");
            if (f) fclose(f);
        }

        if (!g_cfg.enable) {
            log_msg("Disabled via chuni_perf.ini");
            return TRUE;
        }

        enable_dpi_awareness();
        timeBeginPeriod(1);
        if (g_cfg.high_priority) {
            SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);
        }

        log_msg("Loaded into PID=%lu (monitor=%dHz max_fps=%d low_q=%d small_rt=%d sdr=%d add=%d prio=%d skip_ps=%d skip_add_ps=%d)",
                (unsigned long)GetCurrentProcessId(), g_monitor_hz, g_cfg.max_fps,
                g_cfg.low_quality, g_cfg.skip_small_rt, g_cfg.force_sdr_rt,
                g_cfg.skip_additive, g_cfg.high_priority, g_skip_ps_count, g_skip_add_ps_count);

        HANDLE hThread = CreateThread(NULL, 0, watcher_thread, NULL, 0, NULL);
        if (hThread) CloseHandle(hThread);

        if (g_cfg.hotkeys || g_cfg.show_fps) {
            HANDLE hOsd = CreateThread(NULL, 0, osd_thread, NULL, 0, NULL);
            if (hOsd) CloseHandle(hOsd);
        }
    }
    return TRUE;
}
