<p align="center">
  <img src="assets/branding/odysseyps5-banner.png" alt="OdysseyPS5 — Native PlayStation 5 Static Recompilation • 4K 60 FPS • 1440p 120 Hz VRR" width="100%" />
</p>

# OdysseyPS5

Native PlayStation 5 static recompilation of **Super Mario Odyssey (v1.0.0)** built on [`super-odyssey-pc-recomp`](https://github.com/Simon3Sarkis/super-odyssey-pc-recomp) and [`ps5-kit-v1`](https://github.com/Cloudiny/dkb-ps5-recomp) (RADV `libvulkan_radeon.ps5.a`, `ps5-native-tool`, direct-memory demand paging, and native DualSense + 6-axis IMU).

> **Legal Notice:** This repository contains **zero** Nintendo copyrighted assets, binaries, keys, lifted game code, or precompiled shaders. You must supply your own legally dumped Super Mario Odyssey v1.0.0 (`main` build ID `3ca12dfaaf9c82da`) as a decrypted `.nup` (no keys needed) or `.nsp`/`.nsz`/`.xci`/`.xcz` (with your own `prod.keys`).

---

## Verified Real PS5 Hardware Performance

Tested on a **Base PS5 (`CFI-1216A`, FW 13.600.007, 12,016 MiB DMEM + 720 MiB FMEM, 4K @ 119.88 Hz display)**:

| Mode | Display / Internal Res | FPS (Measured) | Frame Pacing (`p50` / `p99`) | Dropped Frames | VRAM / DMEM |
|---|---|---|---|---|---|
| **4K 60 Hz (Default)** | `3840×2160` / `2160p` | **60.0–61.1 FPS locked** (10.5 min live play: 60.3 mean, 60.6 median, 60.0 p5) | `16.65 ms` / `16.71 ms` | **0** | `1.4–3.3 GiB` / `3.6–4.0 GiB` |
| **1440p 120 Hz (VRR)** | `3840×2160` @ 119.88 Hz / `1440p` | **119.9–120.0 FPS** steady-state (`90–116 FPS` in heaviest 1,250-draw vistas) | `8.34 ms` / `8.53–8.56 ms` | **0** | `1.4–2.4 GiB` / `3.6–3.8 GiB` |
| **4K 120 Hz (VRR)** | `3840×2160` @ 119.88 Hz / `2160p` | **120.0 FPS** menus/light scenes, **75–95 FPS** in 1,250-draw Cap Kingdom vistas | `12.5–13.2 ms` | **0** | `1.5–2.4 GiB` / `3.6 GiB` |

### Key PS5 Engineering & Optimizations
- **64 GiB Guest VA Relocation (`0x1000000000..0x1320000000`, `HEAP_BASE=0x1240000000`):** Clear of RADV's `[256, 512) GiB` device memory window, with all 115,554 lifted functions (`main`, `sdk`, `subsdk0`), 25/25 Odyssey patches, and offline SPIR-V global-memory addresses rebased cleanly.
- **Zero-Syscall Monotonic Clock (`runtime/platform/ps5.c`):** Uses `sceKernelGetProcessTimeCounter()` (**12 ns/read** vs `clock_gettime` **880 ns/read** — **73× faster**), validated against `CLOCK_MONOTONIC` at startup.
- **Lazy 64 KiB DMEM Demand Paging + DMEM Thread Stacks:** Guest memory and 4 MiB guest thread stacks allocate from PS5 Direct Memory (`DIRECT_TYPE=12`, preserving GPU RW bits across `mprotect`), keeping 541 MiB FMEM headroom free.
- **Offline SPIR-V Shader Pack + `SPKI` Fast Index + Zero-Black-Screen Fallback (`ps5/build_shader_pack.py`, `runtime/nvn/vulkan/exec.c`):** **27,692** precompiled SPIR-V 1.6 modules (`340.6 MB` zstd-15) indexed in **2 ms** via `shaders.pack.idx` (down from 3.7 s sequential scan); warm RADV pipeline prewarm takes **0.09 s** (`0 ms` driver compile). If any specialized optional variant (`glow_comp`, `glow_chain`, `hud_filter`, `soft_shadow`, `rt_kind`) misses the pack, the runtime logs the GLSL for offline packing and immediately falls back to the base SPIR-V in `shaders.pack` instead of skipping full-screen draws.
- **Zero-Stutter PS5 UFS I/O & Audio Scheduling:** Async batched stderr/log writer, background `vk_pipelines.bin` autosave (persisting across PS-button/shell exits), detached background writer for `shader-variants.bin` / `shader-fills.bin` / `translations.bin`, virtual CWD (`ps5/ps5_vfs_cwd.c`) bypassing PS5's `chdir() -> EPERM`, and adaptive `audren` queue-headroom sync + priority-399 `libSceAudioOut` pusher (`runtime/services/audio.c`, `ps5/sdl3_ps5/sdl3_ps5.c`).
- **Native PS5 SDL3 Shim (`ps5/sdl3_ps5/`):** Direct `VK_KHR_display` (4K/1440p/1080p @ 59.94/119.88 Hz), 4-player DualSense (`libScePad`) with rumble, light bar, native PlayStation button prompts, real-time priority (`350`) 48 kHz `libSceAudioOut` mixer, and verified `ScePadData` 6-axis IMU (`accel@0x1c`, `gyro@0x28`).
- **Full In-Game Video Playback (`ps5/build_ffmpeg_ps5.py`, `runtime/hle/movie.c`):** Cross-compiled minimal FFmpeg 7.1.1 (`mov`/`matroska` demuxer + `h264`/`aac`/`vp8`/`vp9`/`av1` decoders + `libswscale`) streaming all 44 `.mp4` Action-Guide, World Map, and Snow Kingdom clips directly from `extracted/romfs.bin` via custom `AVIOContext`.
- **Clean Boot Splash Transition (`runtime/platform/ps5.c`, `runtime/nvn/vulkan/device.c`):** Keeps the PS5 splash screen (`pic1.png`) visible through NSO load & pipeline prewarm, revealing the swapchain once the first live frames present.

---

## Controls (DualSense)

- **Standard Controls:** PlayStation prompts enabled by default (Cross/Circle/Square/Triangle, L1/R1, L2/R2, L3/R3, DualSense gyro & accelerometer).
- **Open OdysseyPS5 Settings Overlay:** Press **Touchpad + Options** simultaneously.
- **Motion Tuning (optional):** Override IMU axis signs without rebuilding via `ODYSSEY_PS5_MOTION_SIGNS=++++++` (accel X/Y/Z, gyro X/Y/Z).

---

## Runtime Configuration (`odyssey_env.txt`)

Located at `/data/homebrew/PPSA99202/odyssey_env.txt` on the PS5 (editable live via `ps5/ps5_bench.py --set-env`):

```ini
# Default: Locked Native 4K @ 60 Hz
ODYSSEY_DATA_ROOT=/data/odyssey-ps5
ODYSSEY_PS5_DISPLAY=3840x2160
ODYSSEY_PS5_RES=2160
ODYSSEY_PS5_HZ=60
ODYSSEY_NATIVE_120=0
ODYSSEY_NO_PBIN=1
MESA_SHADER_CACHE_DIR=/data/odyssey-ps5/cache/mesa-cache
MESA_SHADER_CACHE_MAX_SIZE=2G
```

**To enable 1440p @ 120 Hz (recommended for 120 Hz / VRR displays):**
```bash
python3 ps5/ps5_bench.py --set-env ODYSSEY_PS5_RES=1440 ODYSSEY_PS5_HZ=120 ODYSSEY_NATIVE_120=1 --stop --launch
```

**To return to Native 4K @ 60 Hz locked:**
```bash
python3 ps5/ps5_bench.py --set-env ODYSSEY_PS5_RES=2160 ODYSSEY_PS5_HZ=60 ODYSSEY_NATIVE_120=0 --stop --launch
```

---

## Building & Deploying (Single Command — Linux / WSL2 -> PS5)

### Prerequisites
- [`ps5-kit`](https://github.com/Cloudiny/dkb-ps5-recomp) extracted at `~/ps5-kit` (or pass `--kit /path/to/ps5-kit`)
- `python3`, a host C compiler (`clang` or `gcc`), and `glslangValidator` (`sudo apt install clang glslang-tools python3-venv`)
- Your legally dumped **Super Mario Odyssey v1.0.0** as:
  - a decrypted **`.nup`** file (**no `prod.keys` needed**), OR
  - a Switch **`.nsp` / `.nsz` / `.xci` / `.xcz`** file (+ your `prod.keys`), OR
  - an already-extracted folder (`exefs/` + `romfs.bin` or `romfs/`)

Everything else — Vulkan/SPIR-V/VMA/zstd headers, minimal PS5 FFmpeg 7.1.1, Python virtualenv (`requirements.txt`), Switch package unpacker, NSO lifting, offline SPIR-V shader packing + `.idx` indexing, cross-compilation, FSELF signing, and PS5 folder staging — is handled automatically by **`build.py`**.

### One-Command Build
```bash
# Check prerequisites first (optional)
python3 build.py --check

# Option A: Build directly from a .nup file (NO prod.keys required!)
python3 build.py /path/to/SuperMarioOdyssey.nup

# Option B: Build directly from a Switch .nsp / .nsz / .xci / .xcz
python3 build.py /path/to/SuperMarioOdyssey.nsp --keys /path/to/prod.keys

# Option C: Build from an already-extracted folder
python3 build.py /path/to/extracted
```

**Useful presets & flags:**
```bash
python3 build.py game.nup --profile 1440p120    # 1440p @ 120 Hz VRR preset for Base PS5
python3 build.py game.nup --model pro           # PS5 Pro build (4K @ 120 Hz VRR)
python3 build.py game.nup --game-opt hot-O2     # -O2 on hot lifted game chunks
python3 build.py game.nup --deploy 10.0.0.20    # Auto-upload to PS5 via PS5Upload MCP
```

### Installing on PS5
When `build.py` finishes, copy the two generated folders in `out/` to your PS5:
1. `out/PPSA99202/` -> `/data/homebrew/PPSA99202/`
2. `out/odyssey-ps5/` -> `/data/odyssey-ps5/`

Launch **Super Mario Odyssey PS5** from your PS5 homebrew launcher!

### Live Telemetry & Benchmarking
```bash
python3 -u ps5/ps5_bench.py --status --log --tail 40
```

---

## Credits & License
- Upstream static recompilation runtime & lifter: [`Simon3Sarkis/super-odyssey-pc-recomp`](https://github.com/Simon3Sarkis/super-odyssey-pc-recomp) (MIT License)
- PS5 homebrew toolchain & RADV port: `ps5-kit-v1` / [`Cloudiny/dkb-ps5-recomp`](https://github.com/Cloudiny/dkb-ps5-recomp)
- Original PS5 XMB icon ([`assets/ps5/icon0.png`](assets/ps5/icon0.png)), splash backdrop ([`assets/ps5/pic1.png`](assets/ps5/pic1.png)), and README banner ([`assets/branding/odysseyps5-banner.png`](assets/branding/odysseyps5-banner.png)) — 100% original artwork.
