# wa1-macos

Native macOS Apple Silicon (ARM64) static AOT recompilation port of **WHITE ALBUM: Memories like Falling Snow** (*白色相簿：編綴的冬日回憶*).

## Disclaimer

- This repository contains **source code and build tooling only**. It does **not** include any copyrighted game executables (`WA1.exe`, `WHITE ALBUM Memories like Falling Snow.exe`), game data assets (`Data/`, `*.pck`, `*.tex`, `*.fnt`, `*.sdat`, `*.movie`, `*.dll`), save files, or generated lifted C++ code (`generated/`).
- You must supply your own legally owned copy of the game to lift, build, and run this port locally. Do not redistribute original game files or lifted outputs.

## Architecture

- **Static AOT Recompilation (`winrecomp` + Zydis)**: Lifts all 317,323 x86 instructions of the 32-bit PE32 executable into native ARM64 C++20 (`generated/wa1-recomp/`), paired with portable SoftFloat3e x87 + ARM64 SSE/SSE2/SSSE3/SSE4.1 math kernels (`src/fp/`).
- **Graphics (`src/wa1_d3d11.cpp`, `src/wa1_shaders.hpp`, `src/wa1_macos_window.mm`)**: Translates all 23 unique SM4.0 DXBC shaders to OpenGL 4.1 Core GLSL, renders internally at 1920×1080 with Retina HiDPI aspect-preserving scaling, explicit sRGB colorspace (`NSColorSpace.sRGBColorSpace`), and native macOS Spaces fullscreen (`Cmd+F` / `Alt+Enter`).
- **Audio (`src/wa1_audio.cpp`, `src/main.cpp`)**: Native Homebrew `libopus` decoding hook (`opus_decode`), native ARM64 SSE2 channel mixer, and 48 kHz stereo PCM streaming from `WINMM.dll!waveOut*` (`WOM_DONE` callback pacing) to SDL2 Audio (`SDL_QueueAudio`).
- **Video (`src/wa1_ffmpeg.cpp`)**: 32→64-bit bridge to Homebrew FFmpeg (`libavformat`, `libavcodec`, `libswscale`, `libavutil`) for native `.movie` (MPEG4 / H.264 + AAC) playback.
- **Cooperative Scheduler & Filesystem (`src/wa1_scheduler.cpp`, `src/wa1_fs.cpp`)**: Non-reentrant cooperative Win32 thread/event/timer scheduler with per-thread TEB/TLS, case-insensitive game data resolution, and isolated save directory (`--save-dir`).

## Prerequisites (Homebrew)

```bash
brew install cmake pkg-config sdl2 ffmpeg opus
```

## Build & Package

```bash
# 1. Place your legally owned game executable at input/WA1.exe (gitignored)
# 2. Lift the binary and enable in-page basic-block execution:
python3 scripts/lift_wa1.py
python3 scripts/enable_block_step.py

# 3. Build and ad-hoc sign build/WHITE ALBUM.app:
./scripts/build_app.sh

# Optional: build a self-contained .app bundling Homebrew dylibs and local game data:
# WA1_GAME_ROOT="/path/to/WHITE ALBUM Memories like Falling Snow" ./scripts/build_app.sh --standalone
```

## Running

Double-click `build/WHITE ALBUM.app` (or run from terminal):

```bash
WA1_GAME_ROOT="/path/to/WHITE ALBUM Memories like Falling Snow" open "build/WHITE ALBUM.app"
```

Environment overrides supported by the launcher:
- `WA1_GAME_ROOT`: Path to the game installation directory containing `Data/` and `WHITE ALBUM Memories like Falling Snow.exe` (alternatively, place them in `WHITE ALBUM.app/Contents/Resources/game_data/` or `~/Library/Application Support/wa1-macos/game_data/`).
- `WA1_SAVE_DIR`: Custom save directory (defaults to `~/Library/Application Support/wa1-macos/save`).
- `WA1_HUD=1`: Show the built-in Retina performance HUD (FPS, CPU%, Power W, frame breakdown, memory, wakeups/s) on startup.
- `MTL_HUD_ENABLED=1`: Enable Apple's native Metal Performance HUD alongside the game.
- `WA1_MUTE=1`: Mute audio output.

### Shortcuts
- `Cmd+F` or `Alt+Enter`: Toggle native macOS Spaces fullscreen (synced with the green traffic light and in-game Options)
- `F3` or `Cmd+I`: Toggle built-in Retina performance HUD
- `Cmd+Q`: Quit cleanly

## Third-Party Components & Licenses

- **Project source (`src/`, `scripts/`, `packaging/`, `CMakeLists.txt`)** — MIT License (see [`LICENSE`](./LICENSE)).
- **WinRecomp (`tools/winrecomp/`)** — MIT License (see [`tools/winrecomp/LICENSE`](./tools/winrecomp/LICENSE) and [`tools/winrecomp/NOTICE.md`](./tools/winrecomp/NOTICE.md)). Builds against **Zydis / Zycore** (MIT License, fetched locally into `third_party/zydis/` and not bundled in this repository).
- **Scalar x87 arithmetic & SoftFloat 3e (`third_party/x87_math/`)** — Imported from [Bochs](https://github.com/bochs-emu/Bochs) (`b083c0c2515796254de31556989fe4b7b765ddc4`); carries SoftFloat BSD-style notices and **LGPL-2.1** terms (see [`third_party/x87_math/README.md`](./third_party/x87_math/README.md), [`third_party/x87_math/NOTICE.txt`](./third_party/x87_math/NOTICE.txt), and [`third_party/x87_math/LICENSE-LGPL-2.1.txt`](./third_party/x87_math/LICENSE-LGPL-2.1.txt)). Retain those notices and comply with LGPL-2.1 relinking obligations if distributing compiled binaries.
- **Runtime libraries (installed separately via Homebrew)**: SDL2 (zlib License), FFmpeg (LGPL-2.1+ / GPL depending on user build), libopus (BSD 3-Clause).

## Documentation
- [AGENTS.md](AGENTS.md): Engineering standards, asset separation rules, and non-negotiable red lines.
- [docs/TECHNICAL_OVERVIEW.md](docs/TECHNICAL_OVERVIEW.md): Detailed architecture, 37 native ARM64 hooks, root-cause archive, and headless debugging workflow.
