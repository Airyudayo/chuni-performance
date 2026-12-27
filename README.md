# CHUNITHM Performance & Resolution Patch (`chuni_perf_x86.dll`)

A lightweight 32-bit (`x86`) Direct3D 9 hook DLL for **CHUNITHM (`chusanApp.exe`)** designed for sub-1080p monitors and low-end / integrated GPUs (e.g. `1366x768`, `1280x720`, Intel HD Graphics). Works without modifying `chusanApp.exe`.

## Features
- **Auto / Custom Display & Render Resolution:** Fits the game window to any monitor resolution with Per-Monitor DPI Awareness. Supports **native internal rendering (`native_res=1`)** and **custom internal resolution (`render_width` / `render_height`)** with automatic Direct3D 9 upscaling to fill your screen (e.g. render at `1024x576` or `960x540` on a `1366x768` screen).
- **Low-End GPU Optimizations:**
  - `low_quality=1`: Disables MSAA / antialiased lines and downgrades anisotropic filtering to linear.
  - `force_sdr_rt=1`: Downgrades `A16B16G16R16F` (HDR) render targets to `A8R8G8B8` (SDR), cutting RT memory bandwidth in half.
  - `skip_small_rt=1`: Skips bloom / glow / blur passes on smaller off-screen render targets.
  - `skip_3d_min_prims=500`: Automatically skips heavy 3D stage/BG draws across **all songs** while keeping notes, yellow hold notes, slide ribbons, and 2D UI intact.
  - `skip_add_min_prims=16`: Skips heavy additive particle bursts (e.g. gold note bursts) while protecting `0x2C2FC540` (slide ribbons & yellow hold note body).
  - `skip_ps_hashes` / `skip_add_ps_hashes`: Optional per-shader skip lists using bytecode FNV-1a hashes.
- **Custom FPS Cap & >60 FPS on 60Hz Monitors (`max_fps`):** Uses a `timeBeginPeriod(1)` + QPC frame pacer, disables VSync when `max_fps > 60` or `0`, and spoofs `IDirect3D9` / `EnumDisplaySettingsA` refresh rates so 120 FPS mode works on 60Hz screens.
- **CPU Priority Boost:** `high_priority=1` sets `chusanApp.exe` to `HIGH_PRIORITY_CLASS`.
- **Zero-Setup Auto Config:** Automatically creates `chuni_perf.ini` with full commented defaults on first DLL injection — no installer script required.
- **In-Game Overlays & Hotkeys:** Top-left color-coded FPS counter (`show_fps=1`) and click-through English OSD toast notifications for hotkeys (`hotkeys=1`).

## Installation

### Option 1: Direct DLL Injection (No `.bat` Installer Needed)
1. Copy `chuni_perf_x86.dll` into your CHUNITHM `bin` folder (next to `chusanApp.exe`).
2. Add `-k chuni_perf_x86.dll` **after** `-k chusanhook_x86.dll` in your launch command:
   ```bat
   inject_x86 -w -k chusanhook_x86.dll -k chuni_perf_x86.dll chusanApp.exe
   ```
3. Launch the game **as Administrator**. `chuni_perf.ini` will be **automatically created** on first run.

### Option 2: Automated Installer (`install.bat`)
1. Run:
   ```bat
   install.bat "D:\CHUNITHM Mate\bin"
   ```
   This copies `chuni_perf_x86.dll` and `chuni_perf.ini` into your `bin` folder, backs up `launch.bat` to `launch.bat.bak`, and appends `-k chuni_perf_x86.dll` after `-k chusanhook_x86.dll`.
2. Launch `launch.bat` (or `launch_fast.bat`) **as Administrator**.

*(Tip: Using `-w` instead of `-d` in `inject_x86` avoids debugger pauses and reduces micro-stutter on low-end CPUs.)*

## Configuration (`chuni_perf.ini`)

### `[display]`
| Key | Default | Description |
|---|---|---|
| `enable` | `1` | Enable (`1`) or disable (`0`) the patch |
| `width` / `height` | `0` | Window size on screen (`0` = auto detect monitor resolution) |
| `render_width` / `render_height` | `0` | Internal D3D9 render size when `native_res=1` (`0` = match window size; e.g. `1024x576` or `960x540` upscales to full screen) |
| `aspect` | `fit` | `fit` (keep 16:9, centered) or `stretch` (fill screen) |
| `only_downscale` | `1` | Only scale down when monitor is smaller than 1080p |
| `borderless` | `1` | Borderless popup window (`1`) or framed window (`0`) |
| `native_res` | `0` | `0` = render 1080p and downscale via `Present()`; `1` = scale BackBuffer, RenderTargets, DepthStencil, Viewport, ScissorRect, and `StretchRect` directly |
| `log` | `1` | Write logs to `chuni_perf.log` |

### `[perf]`
| Key | Default | Description |
|---|---|---|
| `low_quality` | `1` | Disable MSAA / line AA and clamp anisotropic filtering |
| `skip_small_rt` | `1` | Skip off-screen bloom/glow/blur render targets smaller than BackBuffer |
| `vsync_off` | `1` | Force `D3DPRESENT_INTERVAL_IMMEDIATE` |
| `force_sdr_rt` | `1` | Downgrade HDR float16 render targets (`113`) to `A8R8G8B8` (`21`) |
| `skip_additive` | `0` | Skip all additive draws (`1` hides slide ribbons and yellow hold bodies) |
| `skip_add_min_prims` | `16` | Skip additive particle bursts `>= N` prims (protects `0x2C2FC540`) |
| `skip_3d_min_prims` | `500` | Auto-skip non-additive 3D stage/BG draws `>= N` prims |
| `high_priority` | `1` | Raise `chusanApp.exe` to `HIGH_PRIORITY_CLASS` |
| `perf_log` | `1` | Periodically log FPS / frame-time stats to `chuni_perf.log` (`0` to avoid disk I/O during gameplay) |
| `show_fps` | `1` | Show top-left live FPS overlay (`FPS: 60.0 (16.7ms)`) |
| `max_fps` | `120` | Custom FPS cap (`0` = unlimited, or `60`/`75`/`90`/`120`/`144`) |
| `hotkeys` | `1` | Enable in-game hotkeys and English OSD toast notifications |
| `skip_ps_hashes` | *(preset)* | Comma-separated FNV-1a pixel shader hashes to skip completely |
| `skip_add_ps_hashes` | `0xF6FB0152` | Comma-separated hashes to skip only when using additive blending |

## Important Notes for 120 FPS on 60Hz Monitors
1. Run `launch.bat` / `launch_fast.bat` **as Administrator** (prevents `ERROR 4105` from `amdaemon.exe`).
2. In `segatools.ini`, set **both** `dipsw2=0` (120 FPS) **and** `dipsw3=0` (SP). Using `dipsw2=0` with `dipsw3=1` (CVT) will crash / trigger Error 3401.
3. In `config_sp.json`, set `"emoney": { "enable": false }` and `"high_baudrate": false` if you don't have SP eMoney / high-baud Aime hardware.
4. Keep `max_fps=120` on 60Hz monitors — leaving it uncapped can cause the game to run at double speed.
5. To revert to standard 60 FPS CVT mode: set `dipsw2=1` and `dipsw3=1` in `segatools.ini`, and `max_fps=60` in `chuni_perf.ini`.

## Hotkeys
- **`F7`**: Toggle 3D BG filter (`skip_3d_min_prims`)
- **`F8`**: Reset filters (`BG=ON`, `Bloom=ON`, `Hold/Slide=ON`)
- **`F9`**: Run a 3-second Peak-Frame scan and save the heaviest frame's pass/shader report to `chuni_passes.log`
- **`F10`**: Toggle Bloom / Small RT skipping (`skip_small_rt`)

## Building from Source
Requires MinGW-w64 (i686 / 32-bit `gcc`):
```bat
build.bat "C:\path\to\gcc.exe"
```

## Uninstall
1. Delete `chuni_perf_x86.dll` (and optionally `chuni_perf.ini`, `chuni_perf.log`, `chuni_passes.log`).
2. Rename `launch.bat.bak` back to `launch.bat`.
