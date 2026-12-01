# wa1-macos 技术架构、工具链与开发手册

本文档记录 *WHITE ALBUM: Memories like Falling Snow*（白色相簿 1 重制版，STING / AQUAPLUS）原生 macOS Apple Silicon (ARM64) 静态重编译移植项目的完整技术栈、工具链、模块架构、34 个原生 Hook 清单、核心排障记录以及无头自动化调试工作流。

---

## 1. 技术栈与外部依赖

| 层级 | 技术 / 组件 | 说明 |
| :--- | :--- | :--- |
| **宿主平台** | macOS (Apple Silicon / ARM64) | 原生 `arm64` Mach-O 可执行文件，无需 Rosetta 2 / Wine / CrossOver |
| **开发语言** | C++20, Objective-C++ (`-fobjc-arc`), Python 3, Shell | 主体运行时与生成代码为 C++20；窗口/色彩空间桥接使用 ObjC++ |
| **构建系统** | CMake (>= 3.20) + Apple Clang (`-O2`) + `pkg-config` | 生成静态库 `wa2_x87_transcend`、`wr_runtime`、`wa1_lifted` 与主程序 `wa1_macos` |
| **静态反编译引擎** | `winrecomp` + **Zydis** (x86-32 反汇编器) | 将 32 位 PE32 (`WA1.exe`) 中的 **317,323 条 x86 指令**静态提升为 275 个 C++20 分页文件 |
| **浮点与 SIMD 仿真** | **Bochs SoftFloat3e** (`third_party/x87_math`) + 自研 `src/fp/` | 80 位扩展精度 x87 浮点与超越函数 + SSE/SSE2/SSSE3/SSE4.1 原生映射 |
| **图形渲染** | **SDL2** + **OpenGL 4.1 Core Profile** + **Cocoa** | 完整模拟 D3D11/DXGI 管线；全部 23 个 SM4.0 DXBC 着色器手工转译为 GLSL 410 |
| **音频解码与输出** | Homebrew **libopus** + **SDL2 Audio** | Hook 掉 guest 内部 Opus 解码直连原生 `opus_decode`；模拟 `WINMM.dll!waveOut*` 推流至 SDL2 48kHz 立体声 |
| **视频播放** | Homebrew **FFmpeg** (`libavformat`, `libavcodec`, `libswscale`, `libavutil`) | 32→64 位 ABI 桥接，直接驱动 `.movie`（MPEG4 / H.264 + AAC）原生解码 |
| **应用打包** | macOS `.app` Bundle + `codesign` (ad-hoc) | 通过 `scripts/build_app.sh` 组装 `WHITE ALBUM.app` 与启动脚本 |

### Homebrew 依赖安装

```bash
brew install cmake pkg-config sdl2 ffmpeg opus
```

> 注：`third_party/zydis/` 为构建 `winrecomp` 反编译工具时的源码依赖（已被 `.gitignore` 排除，不进入 Git 仓库）。

---

## 2. 编译与静态重编译流水线

整个构建流程分为 **离线静态提升（Lifting）** 与 **原生 ARM64 编译链接** 两阶段：

```text
input/WA1.exe (32-bit PE32, gitignored)
   │
   ▼  1. python3 scripts/lift_wa1.py
      调用 winrecomp + Zydis 解析 PE/CFG，提升全部 x86 指令
      调用 scripts/gen_fp_thunks.py 生成浮点辅助桥接
   │
   ▼  generated/wa1-recomp/
      ├── code_page_1025.cpp .. code_page_1299.cpp (275 个代码页)
      ├── dispatch.cpp
      └── fp_thunks.cpp
   │
   ▼  2. python3 scripts/enable_block_step.py
      对 275 个代码页做基本块直通（fallthrough）与页内批执行变换
      生成 compiled_block_step()，并在 34 个原生 Hook 地址处自动让出控制权
   │
   ▼  3. cmake -S . -B build/macos-arm64 && cmake --build build/macos-arm64 -j
      编译链接：wa2_x87_transcend + wr_runtime + wa1_lifted + src/* → wa1_macos
   │
   ▼  4. ./scripts/build_app.sh (可选)
      封装为 build/WHITE ALBUM.app 并进行 ad-hoc 签名
```

关键编译选项（见 `CMakeLists.txt`）：
- `-O3 -mcpu=native -flto=thin`：对 `wr_runtime`、`wa1_lifted` 与 `wa1_macos` 统一开启 Apple Silicon 原生指令调度与 ThinLTO 跨目标内联，并通过 `-Wl,-cache_path_lto` 缓存增量链接结果（单文件改动链接 ~8–12 秒）。
- `-DWA1_SKIP_CODE_CHECK`：跳过静态 `.text` 段自修改代码（SMC）检查，大幅降低执行开销。
- 页内 `goto` 直跳（`scripts/enable_block_step.py`）：将所有页内 `jcc`/`jmp`/`call` 改写为直接 `goto L_<pc>`，跨页跳转直接 `return ++n`，配合 `Memory` 1 级扁平页指针表（`fast_r_`/`fast_w_`）实现全场景锁 60 FPS。
- 内存布局：`WA1.exe` 映射到 `0x00400000 .. 0x10700000`（含 BSS 约 260MB），Guest 栈安全放置在 `0x20000000`。

---

## 3. 核心架构设计

### 3.1 静态 AOT 重编译 + 块步进执行（`winrecomp` + `enable_block_step.py`）
- 原始 `winrecomp` 逐条指令经 `dispatch` 查表分派，分支预测与函数调用开销大。
- `scripts/enable_block_step.py` 将连续无跳转的 `case` 改写为直通执行（fallthrough），并在同一 4KB 代码页内循环批量步进（`block_page_<N>`），显著提升 ARM64 原生指令吞吐。
- 在每个包含原生 Hook 的代码页入口处注入守卫 `if (limit > 1u && (s.eip == ...)) return n;`，确保执行流精确落回 `main.cpp` 的热路径 Hook 或 `register_native_function` 表。

### 3.2 协同式多线程调度器（`src/wa1_scheduler.cpp`）
- WA1 原版为多线程程序（主渲染/消息线程、逻辑线程、音频线程、资源加载线程等）。
- 本项目在单宿主线程上实现**非重入协同调度器**：为每个 Guest 线程维护独立 CPU 寄存器快照、TEB/TLS、栈和等待对象（Event / Semaphore / Mutex / Sleep / CriticalSection）。
- 避免跨线程真实数据竞争，同时在空闲等待唤醒时主动调用 `audio_pump()`，保证音频缓冲区不断流。

### 3.3 D3D11 → OpenGL 4.1 Core 翻译层（`src/wa1_d3d11.cpp`, `src/wa1_shaders.hpp`）
- 以 COM 虚表模拟 `ID3D11Device`、`ID3D11DeviceContext`、`IDXGISwapChain`、`ID3D11Texture2D`、`ID3D11Buffer` 等接口。
- 全部 23 个原版 SM4.0 DXBC 着色器经 `scripts/inspect_shaders.py` 与 `scripts/disasm_shaders.py` 分析后，静态转译为 OpenGL 4.1 Core GLSL（存放于 `src/wa1_shaders.hpp`）。
- 内部固定 1920×1080 离屏渲染，再按比例缩放至 Retina HiDPI 窗口，通过 `src/wa1_macos_window.mm` 强制 `NSColorSpace.sRGBColorSpace` 保持色彩一致，并支持原生 macOS Spaces 全屏（`Cmd+F` / `Alt+Enter`）。
- 关键性能优化：
  - **延迟 VB/IB 上传 + Buffer Orphaning (`GL_STREAM_DRAW`)**：将顶点/索引缓冲上传推迟到 `execute_draw()`，Save/Load 界面 `map` 耗时下降 **72×**（10.8ms → 0.15ms），`draw` 耗时下降 **5×**。
  - **禁用阻塞 VSync (`SDL_GL_SetSwapInterval(0)`)**：交由游戏自身 60Hz 定时器控帧，避免渲染阻塞逻辑与音频线程。

### 3.4 音频与视频子系统（`src/wa1_audio.cpp`, `src/wa1_ffmpeg.cpp`）
- **音频**：通过 Hook `0x004b6730` 将游戏内全部 BGM/语音/音效的 Opus 解码直接交给原生 Homebrew `libopus`；模拟 `WINMM.dll!waveOut*`（`WOM_DONE` 回调控速），并将 SDL2 音频队列水位设为 ~160ms（`bytes_per_sec / 6`），实测 0 断音。
- **视频**：拦截游戏调用的 32 位 FFmpeg DLL 符号，在 `src/wa1_ffmpeg.cpp` 中完成 32 位 Guest 结构体到 64 位原生 Homebrew FFmpeg 指针的映射，实现 OP 动画等 `.movie` 流畅播放（56–59.5 FPS）。

---

## 4. 34 个原生 ARM64 Hook 清单

所有 Hook 实现在 `src/main.cpp`，其地址集合必须与 `scripts/enable_block_step.py` 中的 `NATIVE_HOOKS` 保持严格一致。

### A. 正确性修复类（1 组，2 个地址）
| 地址 | 目标函数 | 作用与原因 |
| :--- | :--- | :--- |
| `0x0050EF30`, `0x0050DCB0` | MSVC SSE2 `sin(double)` / `cos(double)` | 修复 `winrecomp` SSE2 仿真下三角函数产生锯齿跳变，导致 MotionPortrait 头部矩阵 300 帧内出现 71 次抽搐的问题（修复后降为 0 次） |

### B. MotionPortrait 动态立绘加速（7 组，9 个地址，受 `WA1_HOOK_MASK` 控制）
> WA1 中的 MotionPortrait 模块是以 MSVC Debug (`/Od /RTC1`) 编译的，原版指令冗余极高。

| 地址 | 掩码位 | 作用 |
| :--- | :--- | :--- |
| `0x00439D7B` | bit 0 (`1`) | 网格顶点缓冲（VB）打包循环（占由绮场景 ~10.5% CPU） |
| `0x004222F0`, `0x004222A0`, `0x00421E70` | bit 1 (`2`) | Debug 编译的部件 ID / 数量 / 指针查询函数（~9.1% CPU） |
| `0x0041C258` | bit 2 (`4`) | Blendshape 内层点积循环（~2.5% CPU） |
| `0x0041D92F` | bit 3 (`8`) | 3×4 矩阵与权重顶点形变循环（~3.3% CPU） |
| `0x00422750`, `0x00422800` | bit 4 (`16`) | Debug 编译的 `grid_x` / `grid_y` 查找表（~9.5% CPU） |
| `0x004E9AFC` | 常开 | `_RTC_CheckEsp`（MSVC Debug 栈平衡检查空过） |

### C. 同步原语与线程开销消除（3 组，7 个地址）
| 地址 | 掩码位 | 作用 |
| :--- | :--- | :--- |
| `0x004AA880` | 常开 | `CThreadManager::GetCurrent()`（消除 120 万次 `GetCurrentThreadId` 调用） |
| `0x004AA740`, `0x004AA760`, `0x004AA780` | 常开 | `Lock` / `TryLock` / `Unlock`（消除 250 万次 CriticalSection API 调用） |
| `0x0048D080`, `0x0048D170`, `0x0048E380`, `0x0048E3A0`, `0x0048E3F0`, `0x0048E430` | bit 5 (`32`) | `CMutex::Lock`/`Unlock` 及 `LockWrapper`/`UnlockWrapper` 无竞争原生快路径与条件锁封装 |

### D. 音频解码与混音（5 个地址）
| 地址 | 作用 |
| :--- | :--- |
| `0x004B6730` | 原生 `libopus` `opus_decode`（替换 100% 仿真 Opus 解码） |
| `0x004B21DE` | Guest 音频流析构时清理对应的原生 `OpusDecoder` 实例 |
| `0x004A9D00` | SSE2 1024 采样音量缩放与饱和混音循环 |
| `0x004B6803`, `0x004BC4B0`, `0x004BE040` | PCM float→int16 钳位、CELT 增益乘法与噪声填充快路径（共计 6 个地址含上面 3 个） |

### E. 图像滤镜、解压与 CRT 基础函数（10 个地址）
| 地址 | 作用 |
| :--- | :--- |
| `0x0045E660`, `0x0045E6A4`, `0x0045E72F` | 1920×1080 CPU 像素滤镜（反色 / 灰度 / 半去饱和，原占帧尖峰 54.9% CPU） |
| `0x004B57D0` | STING LZ77 资源解压内层循环 |
| `0x00427E08` | 线性 ID 扫描循环 |
| `0x0049CFCC` | 状态校验和循环（类 Adler 累加） |
| `0x004EB780`, `0x004ED290` | CRT `memcpy` |
| `0x004EB620` | CRT `memset` |
| `0x0050A97E` | CRT `memcmp`（Save/Load 界面 #1 热点函数） |

---

## 5. 关键问题根因归档（踩坑记录）

1. **背景随机黑屏 & 存档缩略图全黑** (`src/wa1_d3d11.cpp`)
   - **根因**：游戏执行 `CopyResource(staging, bg)` → `Map(staging, D3D11_MAP_WRITE=2)` → 修改像素 → `Unmap` → `CopyResource(bg, staging)`。D3D11 规范要求 `MAP_WRITE` 保留 staging 原有内容；旧实现未在 `Map` 时从 GPU 回读纹理，导致新建的零初始化缓冲覆盖出黑屏。
   - **修复**：新增 `gpu_dirty_for_cpu` 标记，在 `READ(1)` / `READ_WRITE(3)` 以及脏标记下的 `WRITE(2)` 触发 `glReadPixels` 回读；`READ` 模式 `Unmap` 不再回传；补齐 `CopyResource(dst, backbuffer)` 支持存档缩略图。
2. **OP 动画 (`WA_op.movie`) 切换场景后白屏卡死** (`src/wa1_ffmpeg.cpp`)
   - **根因**：WA1 按值栈拷贝 `AVPacket`，`avcodec_decode_audio4` 找不到句柄时回退到了 `st->pkts.begin()->second`（残留的 `AP_logo.movie` 空包），音频时钟永远停在 `0.000s`，画面定格在第 0 帧白屏淡入。
   - **修复**：在 `av_read_frame` 中记录 `FfmpegState::last_read_pkt` 作为准确回退。
3. **由绮动态立绘局部抽搐 / 节奏跳帧** (`src/main.cpp`, `src/wa1_shims.cpp`)
   - **根因**：通过 `WA1_HOOK_MASK=0` A/B 对比排除了所有 MotionPortrait Hook 精度问题（逐位一致），追踪 4 号存档 300 帧后发现头部变换矩阵 `m01`/`m03` 出现 71 次锯齿跳变，根因是 MSVC SSE2 `sin`/`cos` 在 `winrecomp` 仿真中存在精度/符号跳变。
   - **修复**：原生 Hook `0x0050EF30` (`std::sin`) 与 `0x0050DCB0` (`std::cos`)，并将 `QueryPerformanceFrequency` 对齐为标准 Windows 10 MHz。

---

## 6. 调试工具链、CLI 参数与环境变量

无需手动点窗口或依赖低效 GUI 驱动，本项目内置了完整的**无头脚本回放 + 截帧 + 音频录制 + 性能剖析**能力。

### CLI 参数（`wa1_macos`）

| 参数 | 说明 |
| :--- | :--- |
| `--exe <path>` | 指定 `WA1.exe` 路径 |
| `--game-root <dir>` | 指定游戏根目录（含 `Data/`） |
| `--save-dir <dir>` | 指定隔离存档目录（避免污染正式存档） |
| `--headless` | 无头模式运行（不弹窗，仍完成完整渲染与逻辑） |
| `--max-frames <N>` | 运行指定帧数后自动退出 |
| `--dump-frame <path.ppm>` / `--dump-frame-num <N>` | 在第 `N` 帧导出画面截图（PPM 格式，可用 `sips` 转 JPG） |
| `--dump-audio <path.pcm>` | 导出混合后的 48kHz 立体声 PCM 音频用于静音/爆音检测 |
| `--profile <path>` | 导出帧耗时与热点剖析报告 |
| `--auto-click <interval>` | 每隔指定帧自动模拟点击推进剧情 |
| `--script <spec>` | 按帧编排鼠标移动/点击/按键脚本，用于精确复现读档、切场等流程 |
| `--budget <N>` | 单次调度步进预算上限 |

### 环境变量开关

| 环境变量 | 说明 |
| :--- | :--- |
| `WA1_GAME_ROOT` | 覆盖启动器默认游戏目录 |
| `WA1_SAVE_DIR` | 覆盖启动器默认存档目录 |
| `WA1_MUTE=1` | 静音输出 |
| `WA1_HOOK_MASK=<hex>` | 按位开关 MotionPortrait 与同步 Hook（默认全开；设 `0` 可做纯仿真 A/B 对照） |
| `WA1_TRACE_BG=1` | 开启 D3D11 背景纹理复制/Map 追踪日志（输出至 `/tmp/wa1_bg.log`） |
| `WA1_TRACE_MP=1` | 开启 MotionPortrait 顶点形变追踪日志 |
| `WA1_TRACE_FFMPEG=1` | 开启 FFmpeg 解码与时钟追踪日志 |

### 常用无头调试示例

```bash
./build/macos-arm64/wa1_macos \
  --game-root "<GAME_ROOT>" \
  --save-dir "/tmp/wa1_test_save" \
  --headless \
  --max-frames 300 \
  --dump-frame /tmp/frame_300.ppm \
  --dump-frame-num 299 \
  --profile /tmp/profile.txt
```
