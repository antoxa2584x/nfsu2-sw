<div align="center">

<img src="https://cdn2.steamgriddb.com/logo/4b29fa4efe4fb7bc667c7b301b74d52d.png" alt="Need for Speed: Underground 2" width="520">

### Xbox static recompilation for Nintendo Switch, Steam Deck and Linux

The original Xbox (NTSC-U) release of **Need for Speed: Underground 2**, lifted
instruction by instruction to C and running natively, with no emulator.

![Switch](https://img.shields.io/badge/Nintendo%20Switch-homebrew-E60012?logo=nintendoswitch&logoColor=white)
![Steam Deck](https://img.shields.io/badge/Steam%20Deck-native-1A9FFF?logo=steamdeck&logoColor=white)
![Linux](https://img.shields.io/badge/Linux-x86__64-FCC624?logo=linux&logoColor=black)
![Vulkan](https://img.shields.io/badge/Vulkan-1.3-AC162C?logo=vulkan&logoColor=white)
![OpenGL](https://img.shields.io/badge/OpenGL-renderer-5586A4?logo=opengl&logoColor=white)
![Version](https://img.shields.io/badge/version-0.6.0-blue)

[Features](#-features) · [Playing on Switch](#-playing-on-switch) · [Playing on Steam Deck](#-playing-on-steam-deck) · [Building](#%EF%B8%8F-building) · [Configuration](#%EF%B8%8F-configuration) · [Status](#-status)

</div>

---

> [!IMPORTANT]
> **No game data is included.** You need your own copy of the Xbox disc,
> extracted (`default.xbe`, `NFSUNDER/`, ...).
>
> Only the **NTSC-U (USA)** disc works: its `default.xbe` is **4,038,656
> bytes**. The code is recompiled from that one file; other regions, demos
> and patched XBEs stop at boot with "This default.xbe is not the supported
> one".

## ✨ Features

- 🏁 **Native code**: the whole game runs as recompiled C, built with
  [xboxrecomp](https://github.com/sp00nznet/xboxrecomp)
- 🎮 **Two renderers**: Vulkan (NVK on Switch) and OpenGL, with render scaling
  up to 4x
- 📺 **Widescreen 16:9** by default, using the game's own wide mode
- 🪞 **Car reflections** (Vulkan), switchable in the game's
  **Options → Video → Car Reflections**; Off also skips the six reflection
  passes the game draws every race frame
- 🔍 **Resolution Scale** in **Options → Video** (Vulkan): 1x, 1.5x
  (default), 2x, 2.5x, applied at once
- 🔆 **FSR 1 upscaling** (Vulkan, **Options → Video → Upscaling**) when the
  picture is shown larger than it is rendered
- 🚗 **Car Lighting** (Vulkan, **Options → Video**): Original, Per-Pixel
  (default) or Enhanced (glossier paint and glass)
- 🖼️ **Cleaner picture** (Vulkan): mipmaps with trilinear and anisotropic
  filtering, mipmapped car reflections, FXAA, square pixels in 16:9 races
  (1280x720 at 1.5x); **Anti-Aliasing**, **Anisotropic** (Off-16x) and
  **Square Pixels** in **Options → Video**
- ⏱️ **Uncapped frame rate** in races and the open world (up to 60 fps;
  the Xbox game caps them at 30); camera sequences keep their original speed
- 🎥 **Right-stick camera look** while driving (springs back on release)
- 🧩 **PC texture packs**: packs that name each `.dds` after the texture
  (e.g. *Vanilla HD Textures*) replace the game's textures
  ([Texture packs](#-texture-packs))
- 🎬 **Full-screen movies** decoded with FFmpeg (VP6)
- 🔊 **Audio** through an emulated Xbox APU, with 5.1 downmixed to stereo
- 👥 **Two-player split screen**, with Joy-Con pairs or one sideways Joy-Con
  per player
- 📳 **Rumble** on Switch HD rumble and SDL controllers, strength set in
  **Options → Gameplay → Vibration** (Off, 10%-100%)
- 🔤 **Switch wording** in the menus (Start → `+`, no Xbox Live or hard-disk
  names)
- 💾 Saves stay next to the game in `game/UDATA`; the **Options → Audio**
  volumes (the Xbox game never saved them) are kept in `nfsu2x_options.txt`
- 🟦 **Steam Deck build**: 16:10 picture with a wider view, FSR, longer draw
  distance, soft street-light cones, 16-bit render targets, Steam library
  art ([Playing on Steam Deck](#-playing-on-steam-deck))

## 🕹️ Playing on Switch

1. Copy the NRO to `sdmc:/switch/nfsu2x/` (`nfsu2x-vulkan.nro` for the Vulkan
   build).
2. Copy the **extracted** disc (not the ISO) to `sdmc:/switch/nfsu2x/game/`.
   `tools/make_sd.py` does steps 1 and 2 from the release zip and the disc
   image: `python3 tools/make_sd.py --iso <USA disc>.iso --release nfsu2x.zip --out sd`
   gives `sd/switch/nfsu2x/`, to copy to the root of the card.
3. Start it with **title takeover**: hold **R** while launching any game.
   Applet mode leaves too little memory.

```
sdmc:/switch/nfsu2x/
├── nfsu2x-vulkan.nro
├── nfsu2x_env.txt      optional settings, KEY=VALUE per line
├── nfsu2x_options.txt  written by the in-game options the port adds and
│                       the Audio volumes
└── game/
    ├── default.xbe
    └── ...
```

Buttons map by label (Switch A = Xbox A); White = L, Black = R, the right
stick looks around. Settings go in `nfsu2x_env.txt` (see
[Configuration](#%EF%B8%8F-configuration)) and the log is written to the
same folder.

The release `nfsu2x_env.txt` turns the log off (`NFSU2_NO_LOG=1`). For a bug
report set `NFSU2_NO_LOG=0` and attach `sdmc:/switch/nfsu2x/nfsu2x_log.txt`.
It also raises the clocks (`NFSU2_CPU_MHZ` / `_GPU_MHZ` / `_MEM_MHZ`; delete
those lines for the system's clocks). While sys-clk or Horizon OC runs they
are ignored; set the clocks in its profile instead.

## 🟦 Playing on Steam Deck

1. Unpack `nfsu2x-deck-<version>.tar.gz` anywhere (internal storage or the
   SD card), e.g. `/home/deck/Games/nfsu2x`.
2. Put the **extracted** NTSC-U disc into `nfsu2x/game/`.
3. In Desktop Mode run `nfsu2x-install.sh` once: it adds *Need for Speed
   Underground 2* with its icon to the applications menu. Then Steam →
   **Add a Non-Steam Game** → tick it, and play from Game Mode. Library art
   is set the first time it starts from Steam (visible after a Steam
   restart).

```
nfsu2x/
├── nfsu2x.sh           launcher (Steam starts this)
├── nfsu2x_env.txt      settings, KEY=VALUE per line (all commented out)
├── nfsu2x_options.txt  written by the in-game options the port adds
├── nfsu2x_log.txt      last run's log (.prev.txt the one before)
├── textures/           optional PC texture pack
└── game/               extracted disc, saves in game/UDATA
```

Controls are the Deck's own through Steam Input (Gamepad layout), by label:
L1/R1 = White/Black, Menu = Start, View = Back. Rumble plays on the Deck's
haptics. CPU/GPU clocks and the TDP limit stay with Steam's Quick Access →
Performance and are only logged (`[clock]` lines). Steam launch options
(`KEY=VALUE %command%`) override `nfsu2x_env.txt`.

Deck defaults (each can be changed in `nfsu2x_env.txt` or Options → Video):

| Setting | Deck default |
|---|---|
| Picture | 16:10 with a wider field of view (`NFSU2_ASPECT=16:9` for 16:9) |
| Resolution scale | 2.5x until changed in Options → Video (1.5x + FSR looks about as sharp and runs faster) |
| Draw distance | `NFSU2_DRAW_DISTANCE=1.6` (traffic radius, scenery detail), `NFSU2_CAR_DETAIL=4` |
| Street lights | soft light cones (`RECOMP_VK_SOFT_VOLUMES=0` for the original) |
| Render targets | 16-bit colour (`RECOMP_VK_HIGH_PRECISION=0` for 8-bit) |
| Window | fullscreen (`RECOMP_FULLSCREEN=0`; F11 / Alt+Enter toggle) |
| Replay legend | "Black" reads "RB" (`NFSU2_DECK_TEXT=0`) |

The same build runs on other Linux PCs with SDL2 and a Vulkan driver (the
Deck defaults apply only on a Deck, or with `NFSU2_DECK=1`). On AMD GPUs
RADV's DCC is turned off (it showed noisy textures); `RECOMP_VK_DCC=1`
keeps it.

## 🧩 Texture packs

PC packs for NFSU2 that name every `.dds` after the texture it replaces
work on every Vulkan build. Put the pack's folder into `textures/` next to
the game folder (Switch: `sdmc:/switch/nfsu2x/textures/`, Deck: next to
`nfsu2x.sh`), e.g. `textures/NFSU2_LiveTextures/*.dds`. The first start
indexes the disc's textures (a few seconds, saved as
`textures/nfsu2x_texpack.idx`); replacements appear a moment after a
texture is first drawn. DXT1/3/5 and 32-bit DDS. Front-end textures (stored
compressed on the disc) are not replaced yet.
`NFSU2_TEXTURE_PACK=<folder>` uses another folder, `=0` turns packs off,
`RECOMP_TEXPACK_MB` (default 2048) limits the memory they take.

## 🛠️ Building

<details open>
<summary><b>1. Lift the XBE to C</b></summary>

```sh
# Writes NFSU2_GEN_DIR (default /root/nfsu2x/gen)
NFSU2_XBE=/path/to/game/default.xbe NFSU2_GEN_DIR=/path/to/gen tools/regen.sh
```

</details>

<details open>
<summary><b>2a. Linux</b> (SDL2 + OpenGL or Vulkan)</summary>

```sh
cmake -S . -B build -G Ninja -DNFSU2_GEN_DIR=/path/to/gen   # add -DNFSU2_VULKAN=ON for Vulkan
cmake --build build
NFSU2_GAME_DIR=/path/to/game build/nfsu2_recomp
```

</details>

<details open>
<summary><b>2b. Nintendo Switch</b> (devkitA64, switch-sdl2, switch-mesa)</summary>

```sh
NFSU2_GEN_DIR=/path/to/gen NFSU2_GAME_SRC=/path/to/game switch/build.sh
# Vulkan build (needs mesa-switch NVK and glslang for Switch)
VULKAN=1 JOBS=6 NFSU2_GEN_DIR=/path/to/gen switch/build.sh
```

</details>

<details open>
<summary><b>2c. Steam Deck</b> (Docker + Valve's Steam Runtime 3 SDK)</summary>

```sh
NFSU2_GEN_DIR=/path/to/gen deck/build.sh     # -> deck_out/nfsu2x-deck-<version>.tar.gz
```

Builds in Valve's `sniper` SDK image (glibc 2.31) with `-march=x86-64-v3`;
the binary needs only the system's SDL2 and Vulkan loader. Install as in
[Playing on Steam Deck](#-playing-on-steam-deck) (also `deck/README.txt`).

</details>

### Project layout

| Path | What |
|---|---|
| `src/main.c` | boot and runtime defaults |
| `src/recomp_manual.c` | hand-written overrides of lifted functions |
| `src/switch_nx.c` | Switch log device, env file, exception handler, loading screen |
| `src/text_patch.c` | menu string rewrites (Switch/Deck wording, labels of the added options) |
| `src/texture_pack.c` | PC texture pack index and matching |
| `config/seed_functions.json` | entry points the static pass cannot see |
| `xboxrecomp/` | the toolkit (MIT), vendored with this port's changes: NV2A renderers (Vulkan, OpenGL), SDL audio, Switch platform layer, translator fixes |
| `tools/regen.sh` | XBE → lifted C (`gen/`, never committed) |
| `tools/make_sd.py` | release zip + disc image → the SD card folder (`switch/nfsu2x/`) |
| `switch/build.sh` | Switch NRO build + SD-card staging |
| `deck/build.sh`, `src/steamdeck.c` | Steam Deck build (Steam Runtime container), launcher, Deck detection and clock log |

## ⚙️ Configuration

The port reads two files from its folder (`sdmc:/switch/nfsu2x/` on the
Switch, the `nfsu2x/` folder on the Deck, the working directory on Linux):

| File | Written by | Holds |
|---|---|---|
| `nfsu2x_env.txt` | you | the runtime switches below, one `KEY=VALUE` per line, `#` starts a comment |
| `nfsu2x_options.txt` | the game | the options the port adds to the menus (below); delete it to reset them |

On Linux the switches are ordinary environment variables (the Deck launcher
exports the `nfsu2x_env.txt` lines that are not already set). Anything left
out runs at its default. Most of the list is for debugging, so the sections
below are folded.

```ini
# sdmc:/switch/nfsu2x/nfsu2x_env.txt
NFSU2_NO_LOG=0
RECOMP_WIDESCREEN=0
```

### In-game options added by the port

| Menu row | Values | `nfsu2x_options.txt` |
|---|---|---|
| Options → Video → Car Reflections | On / Off | `reflections=1` |
| Options → Video → Resolution Scale (Vulkan) | 1x / 1.5x / 2x / 2.5x | `scale=150` |
| Options → Video → Anti-Aliasing (Vulkan) | Off / On (FXAA) | `fxaa=1` |
| Options → Video → Anisotropic (Vulkan) | Off / 2x / 4x / 8x / 16x | `aniso=16` |
| Options → Video → Square Pixels (Vulkan) | Off / On | `square=1` |
| Options → Video → Upscaling (Vulkan) | Off / FSR | `fsr=1` |
| Options → Video → Car Lighting (Vulkan) | Original / Per-Pixel / Enhanced | `carlight=1` |
| Options → Gameplay → Vibration | Off / 10% … 100% | `vibration=100` |
| Options → Audio (the game's six sliders) | 0 … 1 | `menu_music=`, `game_music=`, `speech=`, `sfx=`, `tires=`, `engine=` |

An environment switch that turns a feature off (e.g. `RECOMP_VK_FXAA=0`)
wins over the option.

<details>
<summary><b>Build and code generation</b></summary>

| Variable | Meaning |
|---|---|
| `XBOXRECOMP_DIR` | Toolkit to build or regenerate with (default: the vendored `xboxrecomp/`). |
| `NFSU2_XBE` | `default.xbe` to lift (`tools/regen.sh`). |
| `NFSU2_GEN_DIR` | Directory for the lifted C (default `/root/nfsu2x/gen`). |
| `LIFT_ONLY=1` | `regen.sh`: skip disasm / function id / ABI analysis and only re-lift (enough after translator or `recomp_manual.c` changes; seed changes need the full run). |
| `RECOMP_LEAF_LOCALS=0` | Translator: keep MMX leaf-function registers in globals instead of C locals. |
| `RECOMP_REG_LOCALS=0` | Translator: keep eax..edi/esp in globals instead of C locals. |
| `RECOMP_X87_LOCALS=0` | Translator: keep the x87 stack top in its global instead of a local. |
| `NFSU2_GAME_SRC` | `switch/build.sh`: extracted disc to stage (default `/root/nfsu2x/game`). |
| `SD_ROOT` | `switch/build.sh`: staging SD-card root (default `<repo>/switch_sd`). |
| `BUILD_DIR` | `switch/build.sh`: build directory (default `/root/nfsu2x/build-switch`, `-vk` with `VULKAN=1`). |
| `JOBS` | `switch/build.sh`: parallel compile jobs (6 fits `-O2` in RAM). |
| `VULKAN=1` | `switch/build.sh`: build the Vulkan renderer (`nfsu2x-vulkan.nro`). |
| `NVK_SDK`, `GLSLANG_DIR` | `switch/build.sh` with `VULKAN=1`: mesa-switch NVK install and Switch glslang. |
| `FFMPEG_DIR` | `switch/build.sh`: LGPL VP6-only FFmpeg for the movies (`tools/build_ffmpeg_vp6.sh`). |

</details>

<details>
<summary><b>Game and host</b></summary>

| Variable | Meaning |
|---|---|
| `NFSU2_GAME_DIR` | Extracted disc (Linux; default `./game`). The Switch always uses `sdmc:/switch/nfsu2x/game/`. |
| `NFSU2_GL=0` | Use the executor's CPU renderer instead of the GPU renderer. |
| `NFSU2_APU=0` | With `RECOMP_AC97_READY=plain`: no emulated APU (no sound). |
| `NFSU2_SIM_STEPS` | Longest game-time step per frame, in 1/60 s (default 6 = 100 ms; 3 = the original 50 ms cap, which slows races below 20 fps). |
| `NFSU2_FPS_CAP=30` | Keep the game's 30 fps cap in races and the open world (default: uncapped, up to 60 fps). |
| `NFSU2_NATIVE_VP6` | Movie decoder: 1 = FFmpeg (default when built with it), 0 = the lifted decoder, 2 = both and compare. |
| `NFSU2_MOVIE_FLASH=1` | Keep the opening trailer's white flash frames (shown black by default). |
| `NFSU2_SWITCH_TEXT` | Switch wording in the menus (Start → +, no Xbox Live/hard-disk names): 1 on (Switch default), 0 off. |
| `NFSU2_NIS_CAP=0` | Uncap camera sequences too (race intros, shops; they then run fast). |
| `NFSU2_FREE_LOOK=0` | No right-stick camera look (for pad layouts with throttle/gears on the right stick). |
| `NFSU2_LOOK_MS` | Right-stick look easing time in ms. |
| `NFSU2_DRAW_DISTANCE` | Traffic radius and scenery detail distance, 1..4 (1 = Xbox; Deck 1.6). |
| `NFSU2_CAR_DETAIL` | Car models keep their detail N times further, 1..16 (Deck 4). |
| `NFSU2_ASPECT` | `16:9` (default) or `16:10` (Deck default; Vulkan): widens the view and the 2D layout instead of cutting the sides. |
| `NFSU2_TEXTURE_PACK` | Texture pack folder (default `textures` next to the game), `=0` off. |
| `RECOMP_TEXPACK_MB`, `RECOMP_TEXPACK_MAX_SIZE` | Texture pack memory budget (MB, default 2048) and largest side loaded. |
| `NFSU2_XBE_CHECK=0` | Boot a `default.xbe` other than the NTSC-U one (it will crash). |
| `NFSU2_EXIT_TRACE=1` | Print the guest state at exit. |
| `RECOMP_WIDESCREEN=0` | Tell the game the TV is 4:3 (default 16:9). |
| `RECOMP_CMDLINE` | Command line handed to the title (e.g. `+map intro`). |
| `HOME`, `XDG_DATA_HOME` | Linux: fallback save directory (`$XDG_DATA_HOME/xboxrecomp`, else `~/.local/share/xboxrecomp`) when none is configured. NFSU2's own saves go to `<game>/UDATA`. |

</details>

<details>
<summary><b>Switch (Horizon)</b></summary>

| Variable | Meaning |
|---|---|
| `NFSU2_NO_LOG=1` / `NFSU2_LOG=0` | No log file, no `[perf]` reports, no profiler. |
| `NFSU2_LOG_SYNC=1` | Write every log line to the card at once (slow; for hangs). |
| `NFSU2_LOADER=0` | No loading screen (logo + bar) before the first frame. |
| `NFSU2_CPU_MHZ`, `NFSU2_GPU_MHZ`, `NFSU2_MEM_MHZ` | Clocks while the game has focus (caps 1785 / 921.6 / 1600; restored on exit). Ignored while sys-clk or Horizon OC runs. |
| `NFSU2_CLOCK_FORCE=1` | Set the clocks even with sys-clk / Horizon OC running. |
| `RECOMP_NX_PROFILE` | Sampling profiler into `prof.bin`: 1 = busy threads, 2 = every thread above 2%. |
| `RECOMP_NX_SHM=1` | Guest RAM from shared memory instead of code memory. |
| `RECOMP_NX_AUDIO_PRIO=0` | Leave the APU and SDL audio threads at priority 59 (default: above the game threads). |
| `RECOMP_NX_GUEST_RT=1` | Run the time-critical guest thread (EA mixer) at a real-time host priority. |
| `RECOMP_NX_JOYCON=single` | One sideways Joy-Con per player. |
| `RECOMP_NX_JOYCON_ROTATE=0` | Don't rotate the sideways Joy-Con stick. |
| `RECOMP_GUEST_ONE_CORE` | 1 = pin guest threads to one core, 2 = guest threads only (interrupts float). |

</details>

<details>
<summary><b>Steam Deck and Linux desktop</b></summary>

| Variable | Meaning |
|---|---|
| `NFSU2_DECK` | 1 = apply the Deck defaults on any PC, 0 = not even on a Deck. |
| `NFSU2_DECK_TEXT=0` | Keep "Black" in the replay legend (the Deck shows "RB"). |
| `NFSU2_CLOCK_LOG=0` | No `[clock]` lines in the log. |
| `RECOMP_FULLSCREEN` | 1 = fullscreen (Deck default), 0 = window; F11 / Alt+Enter toggle. |
| `RECOMP_PRESENT_FILL=1` | With `NFSU2_ASPECT=16:9`: fill a 16:10 screen's height, sides cut. |
| `RECOMP_WINDOW_TITLE`, `RECOMP_WINDOW_ICON=<bmp>` | Window title and icon. |
| `RECOMP_VK_DCC=1` | AMD: keep RADV's DCC (off by default: noisy textures). |

</details>

<details>
<summary><b>Scheduling and kernel</b></summary>

| Variable | Meaning |
|---|---|
| `RECOMP_GIL=0` | No guest lock (guest threads run in parallel; races the title's streaming). |
| `RECOMP_GIL_EAGER=1` | Hand the guest lock over by guest priority (main thread and time-critical threads pre-empt). |
| `RECOMP_KERNEL_FAST=0` | Release the guest lock in every kernel call, even the cheap time queries and IRQL changes. |
| `RECOMP_FRAME_LAG=1` | Wait on the previous frame's fence instead of the current one (game and GPU work overlap). |
| `RECOMP_VBLANK` | Vblank interrupt for D3D (default 1). |
| `RECOMP_WORKERS=inline` | Run the title's worker routines inline instead of on threads. |
| `RECOMP_ASYNC_IO=1` | Asynchronous NtReadFile. |
| `RECOMP_CS_MODE=single` | Every guest critical section behind one recursive lock. |
| `RECOMP_NATIVE=0` | Use the lifted culling functions instead of the native C versions. |
| `RECOMP_NATIVE_CHECK=1` | Run both and report any difference. |
| `RECOMP_QUIET` | 1 = no periodic kernel/GPU summaries (Switch default), 0 = show them. |
| `RECOMP_NO_LOG=1` | No `xbox_kernel.log`. |
| `XBOX_LOG_LEVEL` | Kernel log level (0 errors … trace). |
| `RECOMP_KERNEL_LOG_BUDGET` | Kernel calls logged before the log goes quiet. |

</details>

<details>
<summary><b>Graphics (GL and Vulkan renderers)</b></summary>

| Variable | Meaning |
|---|---|
| `RECOMP_PB_EXEC` | Execute the NV2A pushbuffer (default 1; the title draws through it). |
| `RECOMP_GL_SCALE` | Render resolution multiple, 0.5..4 (fractions allowed). Vulkan: only until Options → Video → Resolution Scale is changed (default there 1.5x). |
| `RECOMP_GL_THREAD=1` | GL renderer: GL calls on their own thread. |
| `RECOMP_GL_DIRECT=0` | Convert every vertex to float4 instead of uploading it as stored. |
| `RECOMP_GL_DXT=0` | Decode DXT textures on the CPU instead of uploading them compressed. |
| `RECOMP_GL_SHARED_Z=0` | One depth buffer per colour surface (old behaviour; lights show through walls). |
| `RECOMP_GL_TEX_MB` | Texture cache budget in MB (least recently used go first). |
| `RECOMP_PROG_CACHE` | Shader/pipeline cache file (`progcache.bin`), `=0` off. |
| `RECOMP_VP=0` | No vertex programs (their batches are skipped). |
| `RECOMP_GL_DUMP=<prefix>[,every]` | Write presented frames as BMP (every N frames, default 60). |
| `RECOMP_GL_WATCH=<hex va>` | Log draws into or sampling that address, with pixel read-backs. |
| `RECOMP_GL_TRACE=1` | Shader sources and compile/link errors. |
| `RECOMP_GL_FINISH=1` | Wait for the GPU after every operation (finds the call that hangs it). |
| `RECOMP_FPS_LOG=1` | Presented frames per 10 s. |
| `RECOMP_VK_MIPS=0` | Vulkan: no mipmaps (distant textures shimmer, the old look). |
| `RECOMP_VK_ANISO` | Vulkan: anisotropic filtering, 1..16 (default 16; 1 = off). |
| `RECOMP_VK_LOD_BIAS` | Vulkan: mip bias, negative = sharper (default -0.25). |
| `RECOMP_VK_FXAA=0` | Vulkan: no FXAA (plain scaled blit to the screen). |
| `RECOMP_VK_SQUARE=0` | Vulkan: in 16:9, no extra 4/3 columns for square pixels (races 960x720 instead of 1280x720 at 1.5x). |
| `RECOMP_GL_SCALE_X` | Vulkan: a different horizontal scale (absolute; Resolution Scale keeps the ratio). |
| `RECOMP_VK_CUBE=0` | Vulkan: no cube maps (car reflections off), whatever Options → Video says. |
| `RECOMP_VK_FSR=0`, `RECOMP_VK_FSR_SHARP` | Vulkan: no FSR; RCAS sharpness in stops (default 0.25, lower = sharper). |
| `RECOMP_VK_PIXEL_LIGHT=0` | Vulkan: original per-vertex car lighting, whatever Options → Video says. |
| `RECOMP_VK_SOFT_VOLUMES` | Vulkan: soft street-light cones (Deck default 1). |
| `RECOMP_VK_HIGH_PRECISION` | Vulkan: 16-bit render targets (Deck default 1). |
| `RECOMP_VK_NEON_LIGHT=1`, `RECOMP_VK_NEON_GAIN`, `RECOMP_VK_NEON_FLOOR` | Vulkan, experimental: car neon lights the body and the floor. |
| `RECOMP_VK_INSTANCE=0` | Vulkan: don't merge repeated draws into instanced ones. |
| `RECOMP_VK_ASYNC_PRESENT=0` | Vulkan: present on the renderer thread (Switch default: a worker thread). |
| `RECOMP_VK_NAT=0`, `RECOMP_VK_SYNC=0`, `RECOMP_VK_STATE_CACHE=0`, `RECOMP_CULL=0` | Vulkan: turn off one renderer optimisation each (early Z, barrier pruning, state reuse, off-screen batch skip). |
| `RECOMP_DRAW_STATS=1` | Draws, draw calls, barriers and descriptor writes per frame. |
| `RECOMP_VK_DUMP_PRESENT=<w>x<h>` | Headless: dump frames as presented on a w x h screen. |
| `RECOMP_VK_HEADLESS=1` | Vulkan on Linux: no window (also implied by `SDL_VIDEODRIVER=offscreen`). |
| `RECOMP_VK_VALIDATION=1` | Vulkan on Linux: Khronos validation layer. |
| `RECOMP_VK_TRACE=<n>` | Vulkan: name every step of the first n draws/clears/flips. |
| `RECOMP_TEX_STATS=1` | List each texture format and size decoded. |
| `RECOMP_TEX_STATE=1`, `RECOMP_TEX_DUMP=<prefix>`, `RECOMP_TEX_DUMP_EVERY=<n>` | Texture register state; dump textures to BMP. |
| `RECOMP_FB_DUMP=<prefix>`, `RECOMP_FB_WINDOW=1`, `RECOMP_FB_VA=<va>`, `RECOMP_FB_WINDOW_DUMP_EVERY=<n>` | Framebuffer window / dumps (CPU presenter). |
| `RECOMP_FFP_TRACE`, `RECOMP_SKIP_TRACE`, `RECOMP_TRACE_FLIP=<n>`, `RECOMP_PB_EXEC_VERBOSE`, `RECOMP_PB_UNHANDLED_ALL`, `RECOMP_PB_SCAN`, `RECOMP_NV2A_TRACE`, `RECOMP_RASTER_TEST`, `RECOMP_FIND_NAN`, `RECOMP_FIND_QUAD` | Pushbuffer / NV2A debugging traces. |
| `RECOMP_FMV_HOST`, `RECOMP_FMV_DUMP=<prefix>` | Host-side movie player (off) and movie frame dumps. |

</details>

<details>
<summary><b>Audio</b></summary>

| Variable | Meaning |
|---|---|
| `RECOMP_AUDIO=0` | No host audio device (the APU then paces by wall clock). |
| `RECOMP_AUDIO_VOLUME` | Master volume 0..100 (default 50; output is soft-limited to −6 dBFS). |
| `RECOMP_AUDIO_BLOCKS` | Host queue depth in 256-sample blocks (default 8, Switch 12). |
| `RECOMP_AUDIO_DUMP=<path>,<start s>,<secs>` | Record the exact PCM sent to the device (48 kHz s16 stereo), written once full. |
| `RECOMP_APU_VOICE_DUMP=<voice hex>,<path>,<start s>,<secs>` | Record one APU voice before/after its filter (float32) and log its registers once a second (v0F4 = menu music). |
| `RECOMP_AC97_READY` | AC97 codec presence for DirectSound (default `plain`). |
| `RECOMP_APU_MIXDOWN_ALL=0` | Mix only bins 0/1 to stereo instead of every bin. |
| `RECOMP_APU_DSP_ACK=<addr,...>`, `RECOMP_DSP_ACK=<addr,...>` | Acknowledge DSP command doorbells at these guest addresses. |
| `RECOMP_APU_TRACE=1` | Front-end methods and a per-second voice summary (disturbs the audio itself). |
| `RECOMP_APU_RING_STATS=1` | Stale ring-voice reads every 10 s (Linux; always on in the Switch `[perf]` report). |

</details>

<details>
<summary><b>Input</b></summary>

| Variable | Meaning |
|---|---|
| `RECOMP_USB` | Emulated OHCI USB with the pads (default 1). |
| `RECOMP_USB_PADS=1` | Only one pad (default two). |
| `RECOMP_USB_PORT`, `RECOMP_USB_PORT2` | Root port of pad 1 / pad 2 (0-based). |
| `RECOMP_USB_HC`, `RECOMP_USB_NDP` | Host controller for the pads and its number of ports. |
| `RECOMP_PAD_LAYOUT=position` | Map buttons by position (Xbox layout) instead of by label. |
| `RECOMP_PAD_SCRIPT`, `RECOMP_PAD2_SCRIPT` | Timed presses, e.g. `4000:start:300,9000:a:200` (ms from the first pad read). |
| `RECOMP_PAD_PRESS=<mask>` | Press these buttons periodically. |
| `RECOMP_KEYBOARD=1` | Keyboard as a pad (Linux). |
| `RECOMP_RUMBLE=0` | No rumble. |
| `RECOMP_RUMBLE_TRACE=1`, `RECOMP_INPUT_DIAG=1`, `RECOMP_KEY_TRACE=1`, `RECOMP_USB_TRACE=1` | Input debugging traces. |

</details>

<details>
<summary><b>Debugging</b></summary>

| Variable | Meaning |
|---|---|
| `RECOMP_WATCHDOG_SECS=<s>` | Snapshot the main guest thread after s seconds without progress (and exit). |
| `RECOMP_WATCHDOG_KEEP=1` | Keep running after the watchdog snapshot. |
| `RECOMP_WATCH=<addr>`, `RECOMP_WATCH_RAW=1` | Name the guest code that changes a guest dword. |
| `RECOMP_KERNEL_WATCH=<addr>`, `RECOMP_KERNEL_WATCH_ALL=1` | Sample a guest dword around every kernel call. |
| `RECOMP_PEEK=<addr,...>`, `RECOMP_PEEK_CHAIN=<addr,off,...>` | Print guest dwords / follow a pointer chain periodically. |
| `RECOMP_POKE=<addr:val,...>` | Write guest dwords at boot. |
| `RECOMP_TRAP_NULL=1` | Fault on guest null-page access. |
| `RECOMP_UNIMPL_TRAP=1` | Abort at the first unimplemented instruction. |
| `RECOMP_IRQL_TRACE=1` | Log the first IRQL transitions. |
| `RECOMP_CS_WATCH=<va>`, `RECOMP_CS_TRACE_CRT=1` | Critical-section tracing. |
| `RECOMP_TRACE_ARGS=<n>`, `RECOMP_TRACE_DEREF=1`, `RECOMP_TRACE_BUDGET`, `RECOMP_TRACE_PROFILE=1` | Function-entry traces (functions chosen at regen) and a call profile. |
| `RECOMP_FORCE_RETURN` | Read but currently has no effect. |

</details>

## 🚦 Status

| Platform | State |
|---|---|
| 🎮 Switch hardware | Playable: Career, Quick Race, split screen, audio, rumble (Vulkan build recommended) |
| 🟦 Steam Deck | Playable (first tested with v0.6.0) |
| 🐧 Linux | Playable with SDL2 and Vulkan or OpenGL |
| Eden (emulator) | OpenGL build reaches the Main Menu; the Vulkan build does not run (NVK submissions never complete) |

Still open: cube maps on OpenGL (Vulkan has them; new renderer work goes
into Vulkan only), bump/dot-product texture modes, fixed-function lighting,
compressed front-end textures in texture packs.

## 📚 More

- [`CLAUDE.md`](CLAUDE.md): detailed engineering notes
- [`PERF_NOTES.md`](PERF_NOTES.md): performance work and measurements
- [`VULKAN_NOTES.md`](VULKAN_NOTES.md): the Vulkan renderer

<div align="center">
<sub>Need for Speed and Underground are trademarks of Electronic Arts. This is
an unofficial fan project, not affiliated with or endorsed by EA or Microsoft.</sub>
</div>
