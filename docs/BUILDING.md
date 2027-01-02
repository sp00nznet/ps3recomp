# Building ps3recomp

Complete guide to building the ps3recomp runtime library and game projects.

---

## Table of Contents

1. [Prerequisites](#prerequisites)
2. [Building the Runtime Library](#building-the-runtime-library)
3. [Build Options](#build-options)
4. [Graphics Backends](#graphics-backends)
5. [Platform-Specific Notes](#platform-specific-notes)
6. [Compiler Support](#compiler-support)
7. [CMake Build System Details](#cmake-build-system-details)
8. [Linking Against the Runtime](#linking-against-the-runtime)
9. [Building a Game Project](#building-a-game-project)
10. [Troubleshooting](#troubleshooting)

---

## Prerequisites

### Required

| Tool | Minimum Version | Purpose |
|------|----------------|---------|
| **CMake** | 3.20 | Build system generator |
| **C Compiler** | C17 support | Compile runtime and HLE modules |
| **C++ Compiler** | C++20 support | Compile templates, module registration |
| **Python** | 3.10+ (CI uses 3.12) | Recompiler tools |

### Recommended

| Tool | Purpose |
|------|---------|
| **Ninja** | Faster builds than Make/MSBuild; CI and the commands in these docs use it |
| **ccache** | Compiler cache for faster rebuilds |

### Platform-Specific Requirements

CI builds with the compilers on GitHub's `windows-latest`, `ubuntu-latest` and `macos-14` runner images; no older compiler version is tested.

**Windows:**
- clang-cl (LLVM) with Visual Studio 2022 (MSVC 17.x) for the headers and libraries (what CI uses); plain MSVC `cl` builds the runtime library (see the Windows notes below), but lifted game code needs clang-cl
- Windows SDK 10.0.19041+
- System libraries (auto-linked): `ws2_32.lib`, `xinput.lib`, `ole32.lib`, `bcrypt.lib`

**Linux:**
- GCC or Clang
- Development headers: `libpthread`, `libm`
- SDL2 development package (`libsdl2-dev` on Debian/Ubuntu) for input/audio

**macOS:**
- Xcode or the Xcode Command Line Tools (Apple Clang)
- CMake, Ninja, Python 3.12 and SDL2:
  `brew install cmake ninja python@3.12 sdl2`
- Optional guest-shader translation: `brew install glslang spirv-cross`

---

## Building the Runtime Library

### Quick Start

```bash
# Clone
git clone https://github.com/sp00nznet/ps3recomp.git
cd ps3recomp

# Configure and build
cmake -B build -G Ninja
cmake --build build
```

### Step by Step

#### 1. Configure

```bash
# Using Ninja (recommended)
cmake -B build -G Ninja

# Using Make
cmake -B build -G "Unix Makefiles"

# Using Visual Studio
cmake -B build -G "Visual Studio 17 2022" -A x64

# Using Xcode
cmake -B build -G Xcode

# With specific build type
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
```

#### 2. Build

```bash
cmake --build build

# Parallel build (if not using Ninja, which is parallel by default)
cmake --build build --parallel

# Build specific target
cmake --build build --target ps3recomp_runtime
```

#### 3. Verify

```bash
# Check that the library was built
ls build/libps3recomp_runtime.a       # Linux/macOS
dir build\ps3recomp_runtime.lib       # Windows (MSVC)
dir build\libps3recomp_runtime.a      # Windows (MinGW)
```

#### 4. Install (Optional)

```bash
cmake --install build --prefix /usr/local
# Installs:
#   /usr/local/lib/libps3recomp_runtime.a
#   /usr/local/include/ps3emu/*.h
```

---

## Build Options

| CMake Option | Default | Description |
|---|---|---|
| `PS3RECOMP_BUILD_TESTS` | `OFF` | Build and register runtime tests |
| `PS3RECOMP_RSX_VULKAN` | `OFF` | Linux, and opt-in on Windows: build the Vulkan RSX backend (early -- see [Graphics Backends](#graphics-backends)) |
| `PS3RECOMP_FFMPEG_RUNTIME` | `OFF` | Decode video (cellVdec: H.264, MPEG-2) and the movies' AC3 sound (cellAdec) through FFmpeg loaded at run time -- see [FFmpeg](#ffmpeg-run-time-loaded-opt-in) |
| `CMAKE_BUILD_TYPE` | — | `Debug`, `Release`, `RelWithDebInfo`, `MinSizeRel` |
| `CMAKE_INSTALL_PREFIX` | platform default | Installation directory |

### FFmpeg (run-time loaded, opt-in)

```bash
# Headers only -- Debian/Ubuntu: libavcodec-dev, Fedora: ffmpeg-free-devel
cmake -S . -B build -G Ninja -DPS3RECOMP_FFMPEG_RUNTIME=ON
```

FFmpeg is never linked. The first `cellVdecOpen` loads libavcodec and
libavutil with `dlopen` / `LoadLibrary` and resolves the few functions the
decoder calls. The library has to be the major version the headers describe
(`libavcodec.so.63` / `avcodec-63.dll` for FFmpeg 9.0), because the decoder
reads `AVFrame` fields and FFmpeg keeps their layout only within a major
version; another major is reported and not used. Ship the matching FFmpeg DLLs
next to a Windows build, or rely on the system's on Linux. When the library is
missing, or `PS3RECOMP_FFMPEG=0` is set, the decoders keep the callback-only
behaviour every build had before. `PS3RECOMP_FFMPEG_AVCODEC` and
`PS3RECOMP_FFMPEG_AVUTIL` name the library files to load instead.

FFmpeg stays a separate library supplied by the user; nothing from it is
compiled into the runtime. If you redistribute FFmpeg DLLs with a port, use an
LGPL-only build: distro and MSYS2 packages are usually built with GPL parts
enabled (`--enable-gpl`), which changes what you may ship.

cellAtrac decodes ATRAC3plus with a vendored FFmpeg decoder
(`third_party/at3_standalone`, LGPL-2.1-or-later, kept as a separable
component), which is compiled into the runtime. For a binary that has to stay
free of LGPL code, configure with `-DPS3RECOMP_ATRAC_LGPL=OFF`: a stub
(`third_party/at3_stub`) replaces it, every ATRAC track fails to open, and the
title sees an ATRAC error. The default is ON.

### Running the Tests

```bash
cmake -S . -B build-tests -G Ninja -DPS3RECOMP_BUILD_TESTS=ON
cmake --build build-tests
ctest --test-dir build-tests --output-on-failure
```

The test build registers the deterministic synchronization stress suite, the
fiber switch test and cellVdec's guest-API test. With
`-DPS3RECOMP_FFMPEG_RUNTIME=ON` and an `ffmpeg` program on `PATH`, it also
generates small H.264 and MPEG-2 streams into the build tree and checks every
decoded picture against FFmpeg's own decode. It can still be configured directly from `tests/sync_stress` when
testing an alternate runtime tree with `PS3RECOMP_TREE_ROOT`.

### Checking the PPU boot scaffold

`runtime/ppu/` is the one part of the runtime no CMake target builds. Those
files `#include "ppu_recomp.h"`, which the lifter generates per game, so
`CMakeLists.txt` excludes them from the library and they are only ever
compiled inside somebody's game port — historically, on Windows.

```bash
python tools/check_ppu_scaffold.py            # check against the baseline
python tools/check_ppu_scaffold.py --verbose  # show the diagnostics
python tools/check_ppu_scaffold.py --update   # re-record after improving it
```

It synthesises a stub `ppu_recomp.h` from the lifter's own `HEADER_PREAMBLE`
— imported from `ppu_lifter.py`, not copied, so it cannot drift from what
games really get — and compiles the scaffold against it. It does not link and
runs nothing; it proves only that every declaration the scaffold reaches for
exists on this platform.

It is a **ratchet** rather than a pass/fail gate:
`tools/ppu_scaffold_baseline.json` records the current error count per
toolchain, and the check fails only if a number goes **up**. A toolchain with
no baseline entry reports its numbers and passes, so a new platform's first CI
run tells you what to record.

Every recorded toolchain is now at **zero** — the whole scaffold compiles under
GCC, Clang and clang-cl — so in practice this is a hard gate: any new error
fails the build.

Compiling is not the same as running. The scaffold is not linked or executed by
anything in this repository (that needs a lifted game). `boot_main.cpp` now
starts its vblank ticker on POSIX too, through the pthread `CreateThread` shim
in `win32_compat.h`; the hang watchdog is still Windows-only. What remains
between "builds" and "runs a title" is booting one.

It compiles the four scaffold translation units. `boot_main.cpp` is excluded:
it also pulls in the per-game SPU recomp header and the generated function
table, which a stub cannot stand in for.

### Compile Definitions

| Definition | Default | Description |
|---|---|---|
| `PS3_MODULE_MAX_FUNCS` | `512` | Maximum functions per HLE module NID table |
| `PS3_MODULE_MAX_VARS` | `64` | Maximum variables per HLE module NID table |

Override at build time:

```bash
cmake -B build -DPS3_MODULE_MAX_FUNCS=1024
```

---

## Graphics Backends

Everything under `libs/video/` is compiled into `ps3recomp_runtime` and the
backend is selected by host platform. The one exception is the Vulkan backend,
which is opt-in on Linux (`-DPS3RECOMP_RSX_VULKAN=ON`) while it grows:

| Host | Backend | Source | Status |
|------|---------|--------|--------|
| Windows | **Direct3D 12** | `libs/video/rsx_d3d12_backend.c` | The reference path. Every in-tree port is developed and tested against it. |
| macOS | Metal | `libs/video/rsx_metal_backend.m` | Linked against Metal / QuartzCore / Foundation / AppKit. |
| Linux | null / headless software | `libs/video/` null path | The default. The guest command stream is executed and validated, but nothing is presented to a window. |
| Windows (opt-in) | Vulkan | `libs/video/rsx_vulkan_backend.c` | Built beside D3D12 with `-DPS3RECOMP_RSX_VULKAN=ON`; D3D12 stays the default and a port selects Vulkan by calling `rsx_vulkan_backend_init`. `vulkan-1.dll` is loaded at run time and the optional window is a plain Win32 one. |
| Linux (opt-in) | Vulkan | `libs/video/rsx_vulkan_backend.c` | Opt-in. With guest programs on (`PS3RECOMP_VK_GUEST_PROGRAMS=1`) it runs the title's shaders on the shared register-file draw engine, as Metal does; without them, the null backend's fixed-function contract. See below. |

So on Windows a plain `cmake --build` already gives you the working renderer --
there is nothing to switch on. If you are bringing up a port and want frames on
screen, build on Windows.

### Exercising the backend without a game

On POSIX hosts the build also produces `ps3recomp_host`, which drives the
`cellGcm` -> RSX -> backend bridge with no lifted game at all. It is how a
backend gets brought up and regression-tested before any title exists:

```bash
cmake --build build --target ps3recomp_host
./build/ps3recomp_host
```

### Present thread (opt-in)

By default a present runs on the thread that walks the FIFO, which then waits
for the window system to hand out a display image; while it waits it applies
no label, report or get/ref update the guest may be polling.
`PS3RECOMP_RSX_PRESENT_THREAD=1` splits a draw-engine present in two
(`libs/video/rsx_present_thread.h`). The presenting thread records and commits
a GPU copy of the frame, present pass included, into one of a few staging
images and returns at once. A present thread of its own then takes the oldest
staged frame, acquires a display image, copies the frame into it and presents
it. The presenting thread never waits for that thread or for a display
image: with every staging slot taken, the oldest staged frame is dropped and
counted.

| Environment variable | Effect |
|---|---|
| `PS3RECOMP_RSX_PRESENT_THREAD=1` | Turn it on (Metal draw engine, windowed or headless). Elsewhere -- the Metal vtable path, host-surface mode, Vulkan, D3D12, live draw -- it says once that it is unsupported and presents as before |
On Vulkan the stage blits the flipped surface into a staging image on its own
command pool and submits it; the walker's next command buffer is ordered after
that copy. The present thread acquires a swapchain image with a finite
timeout, blits the staging image into the offscreen target and the window, and
presents. Like a direct present (`PS3RECOMP_VK_DIRECT_PRESENT`), it reads
nothing back, so `rsx_vulkan_backend_presented_center()` reports no pixel.

| Environment variable | Effect |
|---|---|
| `PS3RECOMP_RSX_PRESENT_THREAD=1` | Turn it on (Metal or Vulkan draw engine, windowed or headless). Elsewhere -- the Metal and Vulkan vtable paths, host-surface mode, a Vulkan run with `PS3RECOMP_VK_DUMP`, D3D12, live draw -- it says once that it is unsupported and presents as before |
| `PS3RECOMP_RSX_PRESENT_THREAD_DEPTH=<n>` | Staging slots, 2 or 3 (default 3) |
| `PS3RECOMP_RSX_PRESENT_THREAD_REPORT_S=<sec>` | Seconds between the counter lines on stderr (default 5; 0 = only the final one at shutdown): staged, presented, dropped, failures, ring occupancy, and stage, acquire and blit times |

### The Vulkan backend (Linux, opt-in)

```bash
# Headers only -- Debian/Ubuntu: libvulkan-dev, Fedora: vulkan-headers
cmake -S . -B build -G Ninja -DPS3RECOMP_RSX_VULKAN=ON
cmake --build build --target ps3recomp_host
./build/ps3recomp_host --draw
```

`libvulkan` is loaded at run time, so building needs only the headers, which
also keeps cross-compiling for aarch64 simple (point
`-DPS3RECOMP_VULKAN_INCLUDE_DIR=` at them if the cross sysroot has none). Only
Vulkan 1.0 entry points are used; it has been run on Mesa's lavapipe and on
NVIDIA's L4T driver (Vulkan 1.2, Tegra X1).

On Windows the same option builds the backend beside D3D12 (clang-cl, with
the Vulkan SDK's headers on the include path or
`-DPS3RECOMP_VULKAN_INCLUDE_DIR=<sdk>/Include`). `ps3recomp_host` is
POSIX-only, so `test_vulkan_backend_smoke` covers the Windows platform layer:
it loads `vulkan-1.dll`, presents a few frames headless (or in the Win32 window
with `PS3RECOMP_VK_WINDOW=1`), shuts down and comes up again.

```bat
cmake -S . -B build -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DPS3RECOMP_RSX_VULKAN=ON
cmake --build build --target test_vulkan_backend_smoke
build\test_vulkan_backend_smoke.exe
```

| Environment variable | Effect |
|---|---|
| `PS3RECOMP_VK_DEVICE=<n>` | Use physical device *n* instead of the first non-CPU one |
| `PS3RECOMP_VK_DUMP=<path>` | Write each presented frame to *path* as a binary PPM |
| `PS3RECOMP_VK_DUMP_EVERY=<n>` | With a dump: write only every *n*th presented frame (default 1). A full-frame write per present slows a running title noticeably |
| `PS3RECOMP_VK_DIRECT_PRESENT=1` | On the draw engine path, present without reading the frame back: one submission blits the flipped surface into the window, waiting for the swapchain image on the GPU, and the CPU waits for nothing (a ring of three presents stays in flight). The presents `PS3RECOMP_VK_DUMP` writes still read back. Off (the default): every present copies the frame to host memory and waits for it, then blits it to the window and waits again |
| `PS3RECOMP_VK_WINDOW=1` | Also show frames in an SDL2 window; if it cannot, the run continues headless and says why |
| `PS3RECOMP_VK_FPS=1` | Once a second, log `[RSX FPS] display=… guest=…`: completed guest presents and accepted window presents, with interval average/p95/max. Window times are host clock readings when `vkQueuePresentKHR` returns, not compositor presentation timestamps (`clock=host_present_call`) |
| `PS3RECOMP_VK_WINDOW=1` | Also show frames in a window (SDL2; Win32 on Windows), resizable, with F11 or Alt+Enter for borderless full screen; if it cannot, the run continues headless and says why |
| `PS3RECOMP_VK_FULLSCREEN=1` | With a window: borderless full screen |
| `PS3RECOMP_VK_HOLD=<sec>` | With a window: keep the last frame up for that long before exiting |

| `PS3RECOMP_VK_GUEST_PROGRAMS=1` | Run the guest's own vertex/fragment programs (needs the translator, below); also makes the draw engine the default path |
| `PS3RECOMP_RSX_ENGINE=dispatch\|vtable` | Pick the draw path explicitly -- the engine's own switch, shared with Metal |
| `RSX_ENGINE_COHERENCE_LOG=<n>` | Log the first *n* syncs between guest memory and the engine's surfaces around NV3089 transfers, with how many non-zero pixels moved |
| `RSX_ENGINE_PASS_DUMP=<dir>` | Capture draws pass by pass into an existing *dir*: each pass's colour targets as PPM, its zeta as PGM, and one line per pass in `passes.txt` (targets, depth range, clears, the first draw's state and textures). Starts after `RSX_ENGINE_PASS_DUMP_AFTER=<sec>` or on the frame after one of `RSX_ENGINE_PASS_DUMP_MINDRAWS=<n>` guest draws, and stops after `RSX_ENGINE_PASS_DUMP_MAX=<n>` passes (default 64). `RSX_ENGINE_PASS_DUMP_DRAWS=1` adds one line per draw to `draws.txt`. Every pass stalls the GPU for its readbacks |
| `RSX_ENGINE_SHADER_DUMP=<dir>` | Write each new pipeline's translated programs to an existing *dir* as `pipe<handle>.vs.hlsl` and `.ps.hlsl`, the handles `passes.txt` names |

Without a GPU, Mesa's lavapipe runs every check, e.g.
`VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json ./build/ps3recomp_host --tex`
(the ICD file name varies by distribution). Without guest programs, the modes
that need them (`--shader`, `--mip`, `--rtt`, `--depthtex`, `--mrt`,
`--mrt-a`, `--cube`) report that and are skipped, as on the null backend.
`--depthbounds` checks the depth bounds test (`SET_DEPTH_BOUNDS_TEST_ENABLE`,
`_MIN`, `_MAX`), which only the draw engine implements, and only on a device
with the `depthBounds` feature; run it with `PS3RECOMP_VK_GUEST_PROGRAMS=1`.
Anywhere else (the fixed-function path, Metal, the null backend, or a device
without the feature, such as lavapipe in Mesa 25) it reports
`skipped, no depth bounds test` and exits 0; the Vulkan workflow turns that
into a notice.

#### Guest programs and the draw engine

The guest's programs go through the shared decompilers to HLSL, then through
glslang to SPIR-V (`libs/video/rsx_shader_spirv.cpp`), so they need glslang's
CMake package at build time; CMake reports whether it found it
(`Vulkan: guest programs available`). On Debian/Ubuntu that is `glslang-dev`
plus `spirv-tools`. glslang must be built **with** SPIRV-Tools: the HLSL path
runs its legalization passes, and a glslang without them emits different --
possibly invalid -- SPIR-V, silently. That matters when cross-compiling glslang
yourself: its `update_glslang_sources.py` fetches the SPIRV-Tools revision it
expects.

```bash
PS3RECOMP_VK_GUEST_PROGRAMS=1 ./build/ps3recomp_host --rtt
```

With guest programs on, the backend runs on the register-file draw engine
(`rsx_draw_engine.h`), as the Metal backend does: the engine owns surfaces,
render-to-texture, MRT, depth textures, cube maps, vertex compaction and pipeline keys,
and every `ps3recomp_host` scene passes. Not handled yet, and logged once when
a title reaches them: vertex-texture units, colour targets other
than RGBA8 and RGBA16F (the FP16 HDR target), depth-only passes, stencil on the vtable path, and depth snapshots on devices
whose depth format is neither `D32_SFLOAT` nor `D32_SFLOAT_S8_UINT`. Everything is submitted synchronously for now:
correct first, fast later.

### `RSX_LIVE_DRAW` is not required

`RSX_LIVE_DRAW=1` selects an **alternative** draw engine
contributed from a downstream fork, not the normal renderer. It is **off by
default** and the D3D12 backend is used instead. You do not need to set it to
get a picture, and setting it changes which draw path executes -- so leave it
unset unless you are specifically working on that engine.

### The RSX code that is *not* in the library

`runtime/ppu/` and `runtime/host/` are deliberately excluded from
`ps3recomp_runtime` (see the `list(FILTER ...)` in the root `CMakeLists.txt`).
They `#include` the lifter-generated `ppu_recomp.h`, which only exists once you
have lifted a specific title, so they are compiled **into your game target**
rather than into the shared library. `templates/project/CMakeLists.txt` shows the arrangement.

---

## Platform-Specific Notes

### Windows

**Configure from a developer environment.** CMake finds the compiler through
the environment, so a plain shell will fail at `project()` with either
"no CMAKE_C_COMPILER could be found" or, if you point it at `clang-cl`,
"the C compiler is not able to compile a simple test program" -- `clang-cl`
needs the MSVC headers and libraries that `vcvars` exports. Either

```bat
:: from a "x64 Native Tools Command Prompt for VS 2022", or after
call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"

cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

or use the Visual Studio generator, which locates the toolchain itself:

```bat
cmake -B build -G "Visual Studio 17 2022" -A x64
cmake --build build --config Release
```

**Both toolchains work.** As of this writing the runtime library builds clean
with either, verified by building `master` both ways (128/128 targets, warnings
only):

| Toolchain | Configure |
|-----------|-----------|
| MSVC (`cl`) | `cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release` |
| Clang (`clang-cl`) | add `-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl`, with LLVM's `bin` on `PATH` |

`clang-cl` is what the in-tree ports are built with, so it is the better-trodden
path for a game target. Older guidance said plain MSVC could not compile the
runtime because of `__builtin_bswap*` and `__attribute__((weak))`; those are
guarded now (see `include/ps3emu/endian.h`) and that is no longer true.

**Link Libraries (auto-linked by CMake):**
- `ws2_32` — Winsock2 for networking (sys_net, cellHttp, cellNet)
- `xinput` — XInput for gamepad (cellPad)
- `ole32` — COM initialization for WASAPI audio (cellAudio)
- `bcrypt` — BCryptGenRandom for cryptographic RNG (cellSsl)

**MSVC Compiler Flags:**
- `/W3` — Warning level 3
- `/wd4100` — Suppress "unreferenced parameter" (common in HLE stubs)
- `/wd4244` — Suppress "conversion" warnings (u64 → u32 in register access)
- `/wd4267` — Suppress "size_t to uint32_t" warnings
- `/wd4996` — Suppress "deprecated" warnings (CRT security warnings)
- `/Zc:__cplusplus` — Report correct C++ standard version

**Definitions:**
- `_CRT_SECURE_NO_WARNINGS` — Suppress MSVC CRT security warnings

> **`dirent.h` is supplied in-tree.** The PPU boot scaffold's filesystem layer
> walks host directories with `opendir`/`readdir`/`closedir`, none of which
> MSVC ships, so game ports used to vendor their own Win32 shim on the include
> path. `runtime/platform/win32_dirent.h` provides one (`FindFirstFileA`
> behind the POSIX names, passing straight through to the system header off
> Windows) — a port carrying its own copy can drop it.

### Linux

Builds and is covered by CI (`.github/workflows/linux.yml`, x86-64, GCC and
Clang, Debug and Release on every push). That workflow builds the runtime
library, runs all eight lifter suites plus the SPU helper tests, and drives
`ps3recomp_host` end to end against the headless software backend.

> **Renderer:** the opt-in Vulkan backend (see [below](#the-vulkan-backend-linux-opt-in)).
> The default is the null backend's headless software path
> (`libs/video/rsx_null_backend.c`), which rasterises into host memory: a
> correctness probe for CI, not a renderer. Running a recompiled title from
> this tree additionally needs the PPU boot scaffold to boot one on POSIX, the
> same gap macOS has.

**Compiler Flags (GCC/Clang):**
- `-Wall -Wextra` — Enable warnings
- `-Wno-unused-parameter` — Suppress for HLE stubs
- `-fno-strict-aliasing` — Required for `be_t<T>` endian conversion through unions

**Link Libraries:**
- `-lpthread` — POSIX threads (linked automatically by most CMake configurations)
- `-lm` — Math library

### macOS

Builds and is covered by CI (`.github/workflows/macos.yml`, arm64, Debug and
Release on every push). That workflow builds the runtime library, runs all
eight lifter test suites — including the 1300+ instruction conformance checks,
which compile and *execute* lifted code — and then runs `ps3recomp_host`
headlessly, asserting the presented pixel matches the guest clear colour and
that an NV4097 triangle covers the centre pixel. A green tick means the
graphics bridge works, not merely that it compiled.

```bash
brew install cmake ninja python@3.12 sdl2
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
PS3RECOMP_METAL_HEADLESS=1 ./build/ps3recomp_host --draw
```

**Window present guard** (`rsx_present_guard.h`): an occluded or minimized window (`NSWindowDidChangeOcclusionStateNotification`) is left out of presents, and a `nextDrawable` that takes longer than `PS3RECOMP_METAL_DRAWABLE_BOUND_MS` (default 100) skips the window, with a probe every 2 s, until a drawable comes back within it. Frames left out are still encoded and committed, at no more than 60 a second. The frames-in-flight wait still waits (it is the GPU's pace) and only says when it overran. `PS3RECOMP_METAL_DRAWABLE_BOUND_MS=0` turns the guard off.

The same workflow boots a synthetic PPU ELF twice: once through
`ps3recomp_boot_smoke`, and once through the unmodified project template. Those
runs cover the loader, HLE dispatch, guest threads, frame clock and Metal
backend from guest code. No retail title has been validated from this tree on
macOS yet; downstream, inFamous runs on macOS/arm64 with patches that are on
their way upstream (#213).

Thanks to [@slushiimusic](https://github.com/slushiimusic), who reported the
original docs-vs-reality gap in
[#94](https://github.com/sp00nznet/ps3recomp/issues/94) and contributed both
the build fix with CI ([#95](https://github.com/sp00nznet/ps3recomp/pull/95))
and the Metal backend ([#96](https://github.com/sp00nznet/ps3recomp/pull/96)).

---

## Compiler Support

### Tested Compilers

| Compiler | Version | Platform | Status |
|----------|---------|----------|--------|
| MSVC | 19.35+ (VS 2022) | Windows | Full support |
| GCC | 12+ | Linux | Full support |
| Clang | 14+ | Linux | Full support |
| Apple Clang | macOS 14 runner toolchain | macOS arm64 | Full support |
| MinGW-w64 | GCC 12+ | Windows | Supported |

### Required C17 Features

- `_Static_assert` / `static_assert`
- Designated initializers
- `__attribute__((aligned))` (GCC/Clang) — used for VMX register alignment

### Required C++20 Features

- `std::is_enum_v`, `std::underlying_type_t` (type traits)
- `constexpr` if
- Designated initializers
- `thread_local` variables
- Lambdas in `constexpr` context

---

## CMake Build System Details

### Source Collection

The CMake build uses `GLOB_RECURSE` to automatically include all `.c` files:

```cmake
# HLE modules — all .c files under libs/
file(GLOB_RECURSE HLE_SOURCES
    "libs/system/*.c"
    "libs/filesystem/*.c"
    "libs/input/*.c"
    "libs/audio/*.c"
    "libs/video/*.c"
    "libs/network/*.c"
    "libs/spurs/*.c"
    "libs/sync/*.c"
    "libs/codec/*.c"
    "libs/font/*.c"
    "libs/misc/*.c"
    "libs/hardware/*.c"
)

# Runtime core
file(GLOB_RECURSE RUNTIME_SOURCES
    "runtime/*.c"
    "runtime/*.cpp"
)
```

**Adding a new module:** Just create a `.c` file in the appropriate `libs/` subdirectory. CMake will pick it up automatically on the next configure.

**Adding a new category:** Add a new `GLOB_RECURSE` pattern for `libs/newcategory/*.c`.

### Include Directories

```cmake
# Public headers (available to downstream projects)
target_include_directories(ps3recomp_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# Private headers (for internal HLE module use)
target_include_directories(ps3recomp_runtime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/system"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/filesystem"
    # ... all libs/ subdirs ...
)
```

### Library Target

The build produces a single **static library**: `ps3recomp_runtime`.

This library contains:
- All HLE module implementations (77+ modules)
- Runtime core (memory, threading, syscalls)
- Module registration framework
- NID lookup tables

---

## Linking Against the Runtime

### From a Game Project

```cmake
# In your game's CMakeLists.txt

# Option 1: Add ps3recomp as a subdirectory
add_subdirectory(path/to/ps3recomp)
target_link_libraries(my_game PRIVATE ps3recomp_runtime)

# Option 2: Find an installed ps3recomp
find_library(PS3RECOMP_LIB ps3recomp_runtime PATHS /usr/local/lib)
find_path(PS3RECOMP_INCLUDE ps3emu/ps3types.h PATHS /usr/local/include)
target_link_libraries(my_game PRIVATE ${PS3RECOMP_LIB})
target_include_directories(my_game PRIVATE ${PS3RECOMP_INCLUDE})

# Option 3: Specify path directly
target_link_libraries(my_game PRIVATE
    /path/to/ps3recomp/build/libps3recomp_runtime.a
)
target_include_directories(my_game PRIVATE
    /path/to/ps3recomp/include
)
```

### Required Link Dependencies

On Windows, your game project must also link:
```cmake
target_link_libraries(my_game PRIVATE
    ws2_32 xinput ole32 bcrypt d3d12 dxgi d3dcompiler uuid
)
```

**Why each library:**
| Library | Required By |
|---------|------------|
| `ws2_32` | sys_net BSD sockets, cellHttp |
| `xinput` | cellPad gamepad input |
| `ole32` | COM initialization (WASAPI audio) |
| `bcrypt` | NID SHA-1 computation |
| `d3d12` | RSX D3D12 backend |
| `dxgi` | Swap chain creation |
| `d3dcompiler` | Runtime HLSL shader compilation |
| `uuid` | COM interface GUIDs |

**Vendored dependencies** (in-tree, no external install needed):
- `stb_image.h` v2.30 — PNG/JPG/GIF decoding for cellPngDec/cellJpgDec/cellGifDec
- `stb_truetype.h` v1.26 — TTF font rendering for cellFont

Both are single-header public domain libraries from [nothings/stb](https://github.com/nothings/stb).

On Linux with SDL2:
```cmake
find_package(SDL2 REQUIRED)
target_link_libraries(my_game PRIVATE
    SDL2::SDL2 pthread m
)
```

---

## Building a Game Project

### Using the Template

```bash
# Copy the template
cp -r ps3recomp/templates/project/ my_game/

# Edit configuration
# - config.toml: reference only, not read by the tools yet
# - CMakeLists.txt: set project name, add ps3recomp path
# - stubs.cpp: add game-specific function overrides

# Run the recompiler (generates C source files)
python ps3recomp/tools/ppu_lifter.py disasm/ --output my_game/recompiled/

# Build
cd my_game
cmake -B build -G Ninja -DPS3RECOMP_DIR=/path/to/ps3recomp
cmake --build build

# Run
./build/my_game
```

### Template Files

| File | Purpose |
|------|---------|
| `main.cpp` | Entry point — initializes runtime subsystems, loads function table, creates main PPU thread |
| `stubs.cpp` | Game-specific NID overrides and custom function implementations |
| `config.toml` | Reference only: not read by the tools yet |
| `CMakeLists.txt` | Build configuration — links against ps3recomp_runtime |

### Configuration Reference (config.toml)

Reference only: no tool or CMake file reads `config.toml` yet, so these settings have no effect. See `templates/project/config.toml` for the full reference with comments. Key sections:

```toml
[input]
elf_path = "EBOOT.ELF"

[output]
output_dir = "recompiled/"
func_prefix = "recomp_"

[modules]
cellSysutil = "hle"    # Use HLE stub
cellGcmSys = "hle"
# Set to "lle" to recompile the actual PRX module code

[memory]
main_ram_mb = 256
vram_mb = 256

[threading]
max_ppu_threads = 64
max_spu_threads = 6

[graphics]
backend = "vulkan"      # "vulkan", "d3d12", "opengl", "null"

[audio]
backend = "sdl"         # "wasapi", "sdl", "null"

[debug]
log_hle_calls = true
log_missing_nids = true
break_on_unimplemented = false
```

---

## Troubleshooting

### "fatal error: 'ps3emu/ps3types.h' file not found"

The include path is not set. Make sure your CMakeLists.txt includes:
```cmake
target_include_directories(my_target PRIVATE /path/to/ps3recomp/include)
```

### "undefined reference to `vm_base`" / "unresolved external symbol vm_base"

`vm_base` is declared `extern` in `vm.h` but must be defined in exactly one translation unit. The runtime's `runtime/memory/vm.c` defines it. Make sure you're linking `ps3recomp_runtime`.

### "undefined reference to `g_ps3_module_registry`"

Same issue — link against `ps3recomp_runtime`.

### MSVC: "C2065: 'be_t': undeclared identifier"

You're compiling a `.c` file that includes `ps3types.h`. The `be_t<T>` template is C++ only. Either:
- Rename the file to `.cpp`
- Only use C-compatible types (`u32`, `u64`, etc.) in C files

### GCC/Clang: "warning: 'u128_t' attribute ignored [-Wattributes]"

The `__attribute__((aligned(16)))` on `u128` in a struct may warn if the alignment exceeds the struct's natural alignment. This is safe to ignore.

### Linking errors with Winsock2 on Windows

Make sure `ws2_32` is in your link libraries. The CMake build does this automatically for `ps3recomp_runtime`, but if you're building separately you need to add it manually.

### "cannot find -lSDL2"

Install SDL2 development package:
- Ubuntu/Debian: `sudo apt install libsdl2-dev`
- Fedora: `sudo dnf install SDL2-devel`
- macOS: `brew install sdl2`
- Windows: Download from libsdl.org, set `SDL2_DIR` in CMake

### Build takes too long

- Use Ninja (`-G Ninja`) instead of Make for better parallelism
- Use ccache: `cmake -B build -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache`
- Use a Release build type (fewer debug symbols): `-DCMAKE_BUILD_TYPE=Release`
