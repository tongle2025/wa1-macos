# AGENTS.md — wa1-macos 工程规范与硬性红线

本文档面向后续接手维护、调试或二次开发的 AI Agent 与人类开发者，固化本仓库的架构约定、构建命令与**严禁回退的硬性工程红线**。

---

## 1. 项目概览与三层资产分离

- **项目目标**：*WHITE ALBUM: Memories like Falling Snow*（STING / AQUAPLUS 32 位 PE32）原生 macOS Apple Silicon (ARM64) 静态 AOT 重编译移植。
- **三层资产分离（严禁混放）**：
  1. **Git 仓库（本目录）**：仅保存纯工程源码（`src/`、`tools/winrecomp/`、`third_party/x87_math/`）、脚本（`scripts/`）、打包配置（`packaging/`）与文档（`README.md`、`AGENTS.md`、`docs/`）。
  2. **版权与派生产物（严禁入库，已被 `.gitignore` 屏蔽）**：`input/WA1.exe`、任何 `*.exe`/`*.dll`/`*.pck`/`*.dat`/`*.movie`、静态反编译生成的 `generated/wa1-recomp/`、构建目录 `build/`、调试日志 `logs/`、独立子库 `third_party/zydis/`。
  3. **本机用户数据**：存档固定隔离在 `~/Library/Application Support/wa1-macos/save`（由 `--save-dir` 或 `WA1_SAVE_DIR` 控制），重装 `.app` 绝不丢失存档。

---

## 2. 依赖与一键构建命令

### Homebrew 依赖
```bash
brew install cmake pkg-config sdl2 ffmpeg opus
```

### 完整重编译与打包流水线
```bash
# 1. 将合法获取的原版可执行文件放至 input/WA1.exe（gitignored）
# 2. 静态提升全部 317,323 条 x86 指令为 275 个代码页
python3 scripts/lift_wa1.py

# 3. 执行页内基本块直通 + goto 直跳变换（幂等，仅覆写变更页）
python3 scripts/enable_block_step.py

# 4. 构建并 ad-hoc 签名 build/WHITE ALBUM.app
./scripts/build_app.sh
```

> **增量编译提示**：`CMakeLists.txt` 已开启 `-O3 -mcpu=native -flto=thin` 与 `-Wl,-cache_path_lto,${CMAKE_BINARY_DIR}/lto_cache`。首次全量链接后，修改单个 `src/*.cpp` 重编链接仅需 ~8–12 秒。

---

## 3. 硬性工程红线清单（严禁回退）

修改代码前必须逐条核对，任何改动不得破坏以下已验证根因与机制：

### 3.1 静态重编译与热路径 Hook
1. **Hook 地址双向严格同步**：`src/main.cpp` 中新增或删除任何原生 Hook 地址，**必须同步更新** `scripts/enable_block_step.py` 中的 `NATIVE_HOOKS` 集合并重新运行 `python3 scripts/enable_block_step.py`，否则 `block_page_N` 内的 `goto` / 直通循环会跳过 Hook 入口。
2. **保留 SSE2 `sin`/`cos` 原生 Hook（`0x0050EF30` / `0x0050DCB0`）**：`winrecomp` 的 SSE2 仿真在 MSVC CRT 三角函数上存在锯齿跳变，移除会导致由绮 MotionPortrait 动态立绘头部矩阵抽搐（300 帧 71 次跳变）。
3. **保留 1 级扁平内存页表（`tools/winrecomp/include/winrecomp/memory.hpp`）**：`fast_r_` / `fast_w_` 与 `[[gnu::noinline, gnu::cold]]` 慢路径是全场景稳 60 FPS 的关键，修改页面映射（`commit`/`protect`/`discard_pages`/`unindex_region`）时必须保持 `fast_r_`/`fast_w_` 同步刷新。
4. **保持 `QueryPerformanceFrequency` 为标准 10 MHz（`10000000`）**：切勿改为 1 GHz 纳秒频率，否则游戏内部 32 位 `delta * 1000` 计算溢出。

### 3.2 图形渲染（D3D11 → OpenGL 4.1 Core）与 macOS 窗口
5. **严禁移除 `Map(D3D11_MAP_WRITE)` 的 GPU→CPU 回读**：WA1 对背景与存档缩略图采用 `CopyResource(staging, bg)` → `Map(WRITE=2)` → 局部改写 → `Unmap` → `CopyResource(bg, staging)`。必须维护 `gpu_dirty_for_cpu` 并在 `Map(READ / READ_WRITE / dirty WRITE)` 时执行 `glReadPixels`，否则会出现背景随机黑屏与存档缩略图全黑。
6. **严禁重新开启阻塞 VSync（必须保持 `SDL_GL_SetSwapInterval(0)`）**：WA1 依赖自身 60Hz 等待定时器控帧，开启阻塞 VSync 会卡死协同调度器，导致立绘抽搐和音频断流。
7. **GL 状态缓存一致性**：`src/wa1_d3d11.cpp` 已启用完整 GL 状态缓存；任何在 `execute_draw()` 之外直接调用 `glBindTexture` / `glDisable(GL_SCISSOR_TEST)` / `glColorMask` / `glDepthMask` / `glBindFramebuffer` 的辅助路径，必须同步更新或失效对应缓存字段。
8. **macOS 原生窗口红线**：
   - `src/wa1_macos_window.mm` 必须保持 `-fobjc-arc`；
   - 窗口必须显式设置 `[nsWin setColorSpace:[NSColorSpace sRGBColorSpace]]`，避免 P3 广色域偏色；
   - 全屏必须以 `NSWindow` 原生 Spaces 全屏（`NSWindowStyleMaskFullScreen` / `[nsWin toggleFullScreen:nil]`）为**唯一真值**，严禁混用 SDL 伪全屏或在全屏态强行 `SDL_SetWindowSize`。

### 3.3 协同调度、Win32 退出链、时间戳与音视频
9. **Win32 退出链不可破坏（`src/wa1_shims.cpp`）**：
   - 工作线程（`tid != 1`）调用 `SendMessageA` 必须封送回 `tid=1` 的 `msg_queue` 并让出执行权（对 `WM_USER=0x400` 附带投递 `WM_CLOSE`），严禁在工作线程直接回调 `WndProc` 导致自死锁；
   - `GetMessageA` 处理 `WM_CLOSE` / `WM_USER` 时必须泵送 `scheduler_pump()`，防止自投递轮询饿死工作线程；
   - 保留 `DestroyWindow`、`DefWindowProcA(WM_CLOSE)`、`DialogBoxParamA` 桩与退出时的 `host_shutdown()`。
10. **保留本地真实时间与文件时间戳实现**：`GetLocalTime`、`GetTimeZoneInformation`、`FileTimeToLocalFileTime`、`SystemTimeToTzSpecificLocalTime`（`wa1_shims.cpp`）及 `GetFileInformationByHandle`（`wa1_fs.cpp`）共同保证存档显示真实本地时间而非 1970 年。
11. **FFmpeg `last_read_pkt` 回退不可删除（`src/wa1_ffmpeg.cpp`）**：WA1 按值栈拷贝 `AVPacket`，`avcodec_decode_audio4` 依赖 `last_read_pkt` 回退推进音频时钟，删除会导致 OP 动画（`WA_op.movie`）白屏卡死。
12. **音频队列水位与 `audio_pump`**：保持 ~160ms SDL 音频水位（`bytes_per_sec / 6`）及调度器空闲唤醒时的 `audio_pump()`，确保存档切换与高负载时 0 断音。

---

## 4. 调试与验收标准方法

- **优先使用无头脚本回归，不依赖 GUI 自动化点击**：
  ```bash
  WA1_MUTE=1 ./build/macos-arm64/wa1_macos \
    --game-root "<GAME_ROOT>" \
    --save-dir "/tmp/wa1_test_save" \
    --headless --max-frames 1560 \
    --script "100:key:13,200:key:13,300:key:13,400:key:13,500:key:13,650:key:13,760:click:640:535,880:click:190:170,1140:click:300:445,1190:click:500:420,1380:dump:/tmp/verify.ppm"
  ```
- **实机性能观测**：游戏内按 **`F3` / `Cmd+I`** 开关内置 Retina 性能 HUD（FPS / CPU% / 功耗 W / 帧拆解 / 内存 / 唤醒频率），或带 `MTL_HUD_ENABLED=1` 叠加苹果官方 Metal HUD。
- **Git 提交纪律**：调试阶段改动留本地，里程碑验收后先检查 `git status` 与 `.gitignore` 确认无版权/构建文件，再整理清晰 commit 并推送。
