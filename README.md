# ps3recomp

### *Because the Cell processor deserves a second life*

> Static recompilation runtime libraries for PlayStation 3 titles.
> Turn PS3 binaries into native executables. No emulator required.

**[Join the sp00nznet recomp Discord](https://discord.gg/CRpzGWZFcu)** — the
community hub for sp00nznet's recomp projects, where ps3recomp development
happens in the open. Good place to ask questions, show a port you are working
on, or find out what people are stuck on before you duplicate the effort.

---

## What Is This?

**ps3recomp** is an open-source toolkit that provides the runtime libraries, system stubs, and analysis tools needed to **statically recompile PlayStation 3 games into native PC executables**.

Instead of interpreting or dynamically recompiling PowerPC/SPU instructions at runtime (what emulators like RPCS3 do brilliantly), we take the opposite approach: **translate everything ahead of time** into C/C++ that compiles with your favorite compiler on any modern platform.

This is the same philosophy behind:
- [N64Recomp](https://github.com/N64Recomp/N64Recomp) (N64 -> native)
- [UnleashedRecomp](https://github.com/hedge-dev/UnleashedRecomp) (Xbox 360 -> native)
- [PS2Recomp](https://github.com/ran-j/PS2Recomp) (PS2 -> native)
- [burnout3](https://github.com/sp00nznet/burnout3) (Original Xbox -> native)
- [ReXGlue](https://github.com/rexglue/rexglue-sdk) (Xbox 360 -> native)
- [AnyPS5](https://github.com/boykopovar/AnyPS5) (PS5 -> native)

...but for the PS3's glorious, terrifying **Cell Broadband Engine**.

## Why PS3?

The PlayStation 3 has over **3,000 titles** and some of the most beloved games ever made. RPCS3 has done heroic work making ~70% of the library playable through emulation, but static recompilation offers something different:

- **Native performance** — no runtime translation overhead
- **Lower hardware requirements** — runs on mid-range PCs
- **Moddability** — recompiled C/C++ is infinitely more hackable than PPC binaries
- **Preservation** — native ports survive long after emulators stop being maintained
- **Portability** — the output is C/C++, so it can target any platform a compiler does (see [platform support](#platform-support) for where the runtime actually stands today)

## Platform support

CI builds and tests every row on every pull request: Windows (clang-cl), macOS
arm64, Linux (GCC and Clang), and Linux with the Vulkan backend on lavapipe
under the validation layer. A green check means the runtime built and the tests
passed. It does not mean a game ran; the last row is the only one that claims
that.

| | Windows | macOS (arm64) | Linux |
|---|---|---|---|
| Runtime library builds | yes | yes | yes |
| Lifter test suites + C unit tests | yes | yes | yes |
| Render backend | D3D12 | Metal | Vulkan (opt-in); null (headless, CI) |
| Runs a recompiled game, in this tree | **yes** | **no** | **no** |

**The POSIX boot path runs in CI, but not yet with a retail title in this
tree.** `ps3recomp_boot_smoke` loads a synthetic PPU ELF through
`ppu_loader.cpp`, the HLE dispatch, guest threads, the frame clock and the
renderer. CI also builds and boots that ELF through `templates/project` on
macOS and Linux. That proves the per-game scaffold runs on both hosts; it is
not a compatibility claim for a retail game.

**The renderers are further along than that.** `ps3recomp_host` drives cellGcm
→ RSX → backend end to end with no game. With guest programs on, Metal and
Vulkan both run the title's own shaders on the shared register-file draw
engine. Every `ps3recomp_host` scene passes on both, including render-to-texture,
MRT, depth textures, cube maps and stencil. Linux's default stays the headless
null backend, a CPU triangle filler that CI draws with.

**Downstream, people are already past this.** Twisted Metal's menus run on
Linux/Vulkan, inFamous on macOS, and Killzone 3 under Proton (see
[In the community](#in-the-community)). Those ports carry patches that are
still on their way upstream, which is why the table still says "no".

## The Challenge

The PS3's Cell processor is a beast unlike anything else:

| Component | What It Is | Why It's Hard |
|-----------|-----------|---------------|
| **PPU** | PowerPC 64-bit main CPU | Custom ISA extensions, VMX/AltiVec SIMD |
| **6x SPU** | 128-bit SIMD vector processors | Proprietary ISA, 256KB local store, explicit DMA |
| **Memory** | 256MB XDR RAM | 128-byte alignment requirements, split bus |
| **LV2 Kernel** | Proprietary OS layer | ~300+ system calls, complex threading model |
| **PRX Modules** | Dynamic libraries | 100+ system libraries with intricate interdependencies |

We don't shy away from hard problems. We just break them into smaller ones.

## Architecture

```
ps3recomp/
├── tools/                    # Binary analysis & recompilation pipeline
│   ├── elf_parser.py         # Parse PS3 ELF/SELF/PRX binaries
│   ├── ppu_disasm.py         # PowerPC disassembler with PS3 extensions
│   ├── ppu_lifter.py         # PPU assembly -> C code lifter
│   ├── spu_disasm.py         # SPU instruction set disassembler
│   ├── spu_lifter.py         # SPU assembly -> C code lifter
│   ├── extract_spu_images.py # Extract embedded SPU images from PRX/ELF
│   ├── find_spu_functions.py # SPU function boundary detection
│   ├── wrap_spu_elf.py       # Wrap a raw SPU blob as a loadable ELF
│   ├── prx_analyzer.py       # Analyze PRX imports/exports and NIDs
│   ├── nid_database.py       # Function Name ID (NID) resolver
│   ├── find_functions.py     # Function boundary detection
│   └── generate_stubs.py     # Generate HLE stub skeletons from a NID list
│
├── runtime/                  # Core runtime for recompiled executables
│   ├── ppu/                  # PPU execution context
│   │   ├── ppu_context.h     # Register file, CR, LR, CTR, FPSCR
│   │   ├── ppu_memory.h      # Memory access macros (loads, stores, byte-swap)
│   │   └── ppu_ops.h         # Instruction operation macros
│   ├── spu/                  # SPU execution context
│   │   ├── spu_context.h     # 128×128-bit register file, 256KB local store, image_id
│   │   ├── spu_channels.c    # Channel ops + per-image function-table dispatch
│   │   ├── spu_helpers.h     # SPU intrinsics (incl. float conversions)
│   │   ├── spu_dma.h         # DMA (MFC) transfer engine
│   │   └── tests/            # Self-contained SPU runtime tests
│   ├── memory/               # Memory subsystem
│   │   └── vm.h              # Virtual memory manager (256MB address space)
│   └── syscalls/             # LV2 kernel system call implementations
│       ├── sys_ppu_thread.h  # Thread creation/management
│       ├── sys_mutex.h       # Mutex/cond synchronization
│       ├── sys_memory.h      # Memory allocation/mapping
│       ├── sys_fs.h          # Filesystem operations
│       └── lv2_syscall_table.h # Full syscall dispatch table
│
├── libs/                     # HLE library implementations
│   ├── audio/                # cellAudio, cellAdec, libmixer, libsnd3, libsynth2
│   ├── video/                # cellGcmSys, cellResc, cellVideoOut, cellVpost, cellVdec
│   ├── input/                # cellPad, cellKb, cellMouse
│   ├── hardware/             # cellGem, cellCamera, cellUsbd
│   ├── network/              # cellNetCtl, cellHttp, cellHttps, cellSsl, sceNp*
│   ├── filesystem/           # cellFs, cellGame, cellSaveData, cellStorage
│   ├── system/               # cellSysutil, cellSysmodule, cellRtc, sysPrxForUser
│   ├── spurs/                # cellSpurs, cellFiber, cellSpursJq, cellDaisy (SPU task management)
│   ├── sync/                 # cellSync, cellSync2 (cross-PPU/SPU synchronization)
│   ├── codec/                # cellJpgDec, cellPngDec, cellGifDec, cellPamf, cellDmux, cellAdecAtrac3p, cellAdecCelp8, cellVdecDivx
│   ├── font/                 # cellFont, cellFontFT, cellFreeType, cellL10n
│   └── misc/                 # cellScreenshot, cellSubdisplay, cellImeJp, cellVideoExport, cellMusicExport, cellGameRecording, etc.
│
├── include/ps3emu/           # Public API headers
│   ├── ps3types.h            # Fundamental PS3 types (u8-u128, s8-s64, be_t<>)
│   ├── endian.h              # Big-endian <-> little-endian conversion
│   ├── nid.h                 # NID hashing and lookup
│   ├── module.h              # Module registration framework
│   └── error_codes.h         # PS3 system error codes (CELL_OK, CELL_E*)
│
├── templates/project/        # Starter template for new game ports
│   ├── CMakeLists.txt        # Build system
│   ├── main.cpp              # Application entry point
│   ├── stubs.cpp             # Game-specific function overrides
│   └── config.toml           # Recompiler configuration
│
├── config/                   # Reference configurations
│   └── example.toml          # Example recompilation config
│
└── docs/                     # See the Documentation table below
```

## How It Works

The pipeline follows the same proven approach as our [burnout3](https://github.com/sp00nznet/burnout3) project, adapted for the Cell architecture:

```
   PS3 Game Disc / PKG
         │
         ▼
   ┌─────────────┐
   │  SELF/EBOOT  │  Encrypted PS3 executable
   │  Decryption  │  (requires keys / fSELF)
   └──────┬──────┘
          │
          ▼
   ┌─────────────┐
   │  ELF Parser  │  Extract sections, segments, relocations
   │  + PRX Scan  │  Identify imported NIDs & library deps
   └──────┬──────┘
          │
          ▼
   ┌─────────────┐
   │  PPU Disasm  │  Disassemble PowerPC 64-bit + VMX
   │  + Analysis  │  Function boundaries, jump tables, ABI
   └──────┬──────┘
          │
          ▼
   ┌─────────────┐
   │  PPU Lifter  │  PowerPC → C code generation
   │  + SPU Lift  │  SPU programs → C code generation
   └──────┬──────┘
          │
          ▼
   ┌─────────────┐
   │  Link with   │  ps3recomp runtime + HLE libs
   │  Runtime     │  Provides all PS3 OS services
   └──────┬──────┘
          │
          ▼
   ┌─────────────┐
   │  Compile &   │  MSVC / GCC / Clang
   │  Ship!       │  Native x86-64 executable
   └─────────────┘
```

## SPU Strategy

The SPU is the elephant in the room. Each SPU has its own instruction set, its own 256KB memory, and communicates with the PPU via DMA and mailbox channels. Our approach:

1. **SPU programs are self-contained** — they live in ELF segments loaded to local store (`extract_spu_images.py` pulls them out of PRX/ELF)
2. **Recompile each SPU program separately** — dedicated `spu_disasm.py` + `spu_lifter.py` handle the SPU ISA
3. **SPU local store becomes an array** — 256KB per "virtual SPU"
4. **DMA operations become memcpy** — via the MFC engine (`spu_dma.h`)
5. **Channels become cross-thread message queues** — preserving ordering guarantees
6. **Per-image function-table dispatch** — `image_id` lets multiple SPU programs (e.g. a SPURS kernel, a policy module, and a job) coexist at overlapping local-store addresses

This mirrors how RPCS3 handles SPU but at compile time rather than runtime. The
disassembler, lifter, and runtime are functional and covered by self-contained
tests (`runtime/spu/tests/`: sum, shufb, DMA, brsl-return).

## Module Status

HLE implementations of the PS3 system libraries, written for this project. RPCS3 is a behavioural reference, not a code source. Most modules are complete. The ones still marked Partial are the media decoders (cellVdec, cellAdec, cellDmux, cellAtrac, cellAdecAtrac3p) and cellSpurs. [docs/MODULE_STATUS.md](docs/MODULE_STATUS.md) has one row per module and is the source for the counts.

| Category | Modules | Status |
|----------|---------|--------|
| **Kernel Threading** | sys_ppu_thread, sys_mutex, sys_cond, sys_semaphore, sys_rwlock | ✅ Complete |
| **Kernel Events** | sys_event (queues, ports, flags), sys_timer | ✅ Complete |
| **Kernel Memory** | sys_memory, sys_mmapper (containers, shared mem) | ✅ Complete |
| **Kernel Filesystem** | sys_fs (path mapping, real I/O) | ✅ Complete |
| **Filesystem** | cellFs (real file I/O, dir ops, stat, path translation) | ✅ Complete |
| **Save System** | cellSaveData (callback-driven, PARAM.SFO), cellGame | ✅ Complete |
| **Input** | cellPad (XInput/SDL2), cellKb, cellMouse | ✅ Complete |
| **Audio** | cellAudio (WASAPI/SDL2, mixing thread, multi-port) | ✅ Complete |
| **Video Output** | cellVideoOut (resolution config, 720p default) | ✅ Complete |
| **Codecs** | cellPngDec, cellJpgDec, cellGifDec (stb_image) | ✅ Complete |
| **Font** | cellFont (stb_truetype backend + fallback metrics) | ✅ Complete |
| **Network** | sys_net (BSD sockets, P2P), cellNet, cellNetCtl, cellHttpUtil, cellSsl, sceNp*, sceNpTrophy, sceNpMatching2 + Score over [psnr](docs/ONLINE.md) | ✅ Complete |
| **Hardware** | cellUsbd (USB), cellCamera (PS Eye), cellGem (PS Move) — stub, no devices | ✅ Complete |
| **Sync** | cellSync (atomic spinlocks, LF queue), cellSync2 (OS-backed) | ✅ Complete |
| **System** | cellRtc, cellMsgDialog, cellOskDialog, cellUserInfo, cellGameExec | ✅ Complete |
| **Localization** | cellL10n (UTF-8/16/32/UCS-2, ISO-8859-1, generic converter) | ✅ Complete |
| **Resolution** | cellResc (display modes, scaling, interlace, aspect ratio) | ✅ Complete |
| **Fibers** | cellFiber (PPU fiber scheduler via Windows Fibers/ucontext) | ✅ Complete |
| **AV Config** | cellAvconfExt (audio output info, gamma, sound availability) | ✅ Complete |
| **Input Util** | cellKey2char (HID scancode → Unicode, US-101 layout) | ✅ Complete |
| **Graphics** | cellGcmSys (cmd buffer, IO mapping, tile/zcull, flip handlers, timestamps, FIFO walker + ring recycle), RSX command processor (NV47xx parsing, state tracking, backend callbacks), **live D3D12 backend** (executes the title's real NV4097 vertex/fragment programs — indexed draws, per-draw VP constants + textures, render-to-texture, MRT, FP predication), null backend (Win32 window) | ✅ Complete |
| **SPURS** | cellSpurs (management APIs, event flags, task/workload tracking), cellSpursJq (job queues with wait/signal), cellDaisy (real ring buffer FIFO) | ✅ Complete |
| **Core Runtime** | cellSysutil (BGM, cache, disc), cellSysmodule, sysPrxForUser (real lwmutex/lwcond/threads) | ✅ Complete |
| **Media Pipeline** | cellPamf (PAMF header + stream descriptors), cellDmux (callback sequencing), cellVdec (H.264/MPEG-2 through FFmpeg loaded at run time, opt-in), cellAtrac (ATRAC3plus, all-in-memory), cellAdec (callbacks, no decode yet), cellSail (state machine) | 🔨 Partial |
| **HTTP/HTTPS** | cellHttp (real HTTP/1.1 via native sockets), cellHttps (TLS stub with cert management) | ✅ Complete |
| **Misc/Export** | cellSubdisplay, cellImeJp, cellVideoExport, cellMusicExport, cellPhotoExport/Import, cellGameRecording, cellPrint, cellRemotePlay | ✅ Complete |

Full status tracking: [docs/MODULE_STATUS.md](docs/MODULE_STATUS.md)

## Documentation

We've written extensive docs covering every aspect of the project. Whether you're contributing, porting a game, or just trying to understand how PS3 static recompilation works, there's a doc for you.

| Document | What It Covers |
|----------|---------------|
| **[Getting Started](docs/GETTING_STARTED.md)** | Prerequisites, installation, first recompilation walkthrough |
| **[Architecture](docs/ARCHITECTURE.md)** | Cell processor overview, recomp pipeline stages, memory model, comparison with RPCS3 |
| **[Building](docs/BUILDING.md)** | CMake build system, compiler support, platform-specific notes, troubleshooting |
| **[Game Porting Guide](docs/GAME_PORTING_GUIDE.md)** | Full 12-phase walkthrough for porting a PS3 game — with [flOw case study](docs/GAME_PORTING_GUIDE.md#case-study-flow) |
| **[Custom Modules](docs/CUSTOM_MODULES.md)** | Step-by-step tutorial for writing new HLE modules — NID system, calling convention bridge, patterns |
| **[FAQ & Troubleshooting](docs/FAQ.md)** | Common questions, build errors, runtime crashes, lifter issues, performance tips |
| **[Contributing](CONTRIBUTING.md)** | Development setup, code style, PR guidelines, ways to contribute |
| **[Runtime Reference](docs/RUNTIME.md)** | Virtual memory manager, PPU/SPU execution contexts, type system, endianness, syscall dispatch, DMA engine |
| **[Syscall Reference](docs/SYSCALLS.md)** | All LV2 kernel syscalls: threading, sync, events, timers, memory, filesystem |
| **[NID System](docs/NID_SYSTEM.md)** | How PS3 function linking works, NID computation, module registration framework |
| **[Module Reference](docs/MODULES_REFERENCE.md)** | Detailed documentation for every HLE module — what they do and how they're implemented |
| **[Module Status](docs/MODULE_STATUS.md)** | Quick-reference status table for all modules |
| **[RSX Graphics](docs/RSX_GRAPHICS.md)** | RSX GPU translation architecture: command processor, D3D12 and Metal backends, shader strategy |
| **[Tools Reference](docs/TOOLS.md)** | Every recompiler pipeline tool documented: ELF parser, disassembler, lifter, NID database |
| **[SPU Lifter](docs/SPU_LIFTER.md)** | SPU ISA decoding/lifting, the runtime model (local store, channels, DMA, per-image dispatch), and the SPU tests |
| **[Platform Abstraction](docs/PLATFORM_ABSTRACTION.md)** | How we handle Win32 vs POSIX: threading, sockets, timers, audio, memory, fibers |
| **[SPU Fallback](docs/SPU_FALLBACK.md)** | The PPU-side fallback registry — a hand-written replacement for an SPU job, or a bring-up shim before an image is lifted |
| **[Debug Console](docs/DEBUG_CONSOLE.md)** | Ask a title that is already running what it is doing, without a rebuild |
| **[Runtime Diagnostics](docs/DIAGNOSTICS.md)** | Generated index of every diagnostic environment variable the runtime reads |
| **[Prototype & Debug Builds](docs/PROTO_BUILDS.md)** | Why unencrypted, symbol-bearing prototype builds are the pipeline's ground truth |
| **[Online Play](docs/ONLINE.md)** | Matchmaking, leaderboards and P2P play through a [psnr](https://github.com/sp00nznet/psnr) server — `--psnr host --username NAME` |
| **[Regression Gate](docs/REGRESSION_GATE.md)** | How five ports are checked against recorded goldens before a shared-runtime change lands — and how to tell a real red from the four kinds of measurement artefact |

## Getting Started

**Downloads:** each [release](https://github.com/sp00nznet/ps3recomp/releases/latest)
includes a prebuilt SDK bundle per platform (`ps3recomp-<version>-win-x64.zip`,
`-mac-arm64.zip`, `-linux-x64.zip`) plus `SHA256SUMS.txt`. A bundle contains the
runtime library, its headers, the Python dependency manifest and pipeline, and
the project template with the support sources it builds. Point `PS3RECOMP_DIR`
at the extracted bundle just as you would at a source checkout. `VERSION.txt`
inside it says what that platform can and cannot do yet.

> **Prerequisites (building from source)**: Python 3.10+ (CI uses 3.12), CMake
> 3.20+, Ninja, and a C17/C++20 compiler: clang-cl with Visual Studio 2022 on
> Windows (plain MSVC builds the runtime library, but lifted game code needs
> clang-cl), GCC or Clang on Linux, Apple Clang (Xcode) on macOS. SDL2 is
> required on Linux and macOS. On macOS, install the command-line dependencies
> with `brew install cmake ninja python@3.12 sdl2`. CI builds with the compilers on
> GitHub's `windows-latest`, `ubuntu-latest` and `macos-14` runner images; no
> older compiler version is tested.

```bash
git clone https://github.com/sp00nznet/ps3recomp.git
cd ps3recomp
# macOS (on Linux, use: python3 -m venv .venv)
"$(brew --prefix python@3.12)/bin/python3.12" -m venv .venv
source .venv/bin/activate
python -m pip install -r requirements.txt

# Stage 1: image, OPD function table, TOC and firmware imports
python tools/ppu_loader.py /path/to/EBOOT.ELF -o out/

# Stage 2: lift to C++. --hle-stubs turns each firmware import stub into
# ps3_hle_call(nid); leave it out and the first import call crashes the port.
python tools/ppu_lifter.py /path/to/EBOOT.ELF \
    --functions out/EBOOT.functions.json \
    --hle-stubs out/EBOOT.imports.json \
    --output templates/project/recompiled/

# Stage 3: the NID -> HLE handler table, next to the lifted code
python tools/gen_hle_nids.py --all --out templates/project/recompiled/ppu_hle_nids.cpp

# Build the port from the template (RECOMP_DIR defaults to ./recompiled)
cd templates/project
cmake -B build -G Ninja
cmake --build build
```

See [docs/GETTING_STARTED.md](docs/GETTING_STARTED.md) for the full walkthrough.

## Game Ports Using ps3recomp

*Status as of 2027-01-02. Each port's own README carries the live detail and the run recipe.*

### In game

| Game | Title ID | Status | Repo |
|------|----------|--------|------|
| **The Simpsons Arcade Game** (Konami) | NPUB30563 | **Playable, and playable online.** Boots through the Konami intro and character select into Stage 1, Downtown Springfield, with its ATRAC3plus music (#186) and correct flashes and glyphs (#185). **Two players meet over [psnr](https://github.com/sp00nznet/psnr)** and play a match together: lobby, character select, the host's game setup, then Stage 1 in sync on both machines with each player's input moving their character on both screens — including with one player behind a NAT, through psnr's relay (#200, see [docs/ONLINE.md](docs/ONLINE.md)). A Konami arcade *emulator* EBOOT: the 1991 coin-op ROM lives in `SIMPSONS.SR` and the binary emulates the hardware around it | [sp00nznet/simpsonsarcade-ps3](https://github.com/sp00nznet/simpsonsarcade-ps3) |
| **Tornado Outbreak** (Loose Cannon / Konami) | BLUS30371 | **In game, and the first level can be finished**, at the game's own 30 fps on Vulkan: intro, menus, the farmers' market, the dinosaur park, the world map, saving and loading. The second level loads and plays. The runtime fixes it needed are shared: raw-SPU proxy DMA, vertex-program flow control and GPU resolve copies (#189), and the job chain, flip and batching fixes of v0.22.0 | [sp00nznet/tornado](https://github.com/sp00nznet/tornado) |
| **Twisted Metal** (Eat Sleep Play) | BCUS98106 | **In game on Windows**: the training level, Challenge matches against six opponents on all eight maps, one after the other, and Story mode from its opening movie into its first event. Two players can play in split screen or over a LAN (see [docs/ONLINE.md](docs/ONLINE.md)). 12 to 17 fps in a match on a six-core Ryzen 5 7600X, held back by the SPU jobs' CPU load. [@Kurtisone](https://github.com/Kurtisone) took it through the menus and into a match on Linux, and [@pclapida](https://github.com/pclapida) got the match's picture right on Windows | [sp00nznet/twistedmetal](https://github.com/sp00nznet/twistedmetal) |

<p align="center">
  <img src="https://raw.githubusercontent.com/sp00nznet/simpsonsarcade-ps3/main/docs/media/06-stage1.png" alt="The Simpsons Arcade Game, Stage 1" width="48%">
  <img src="https://raw.githubusercontent.com/sp00nznet/tornado/main/docs/media/hero.gif" alt="Tornado Outbreak in the farmers' market" width="48%">
</p>

### Earlier ports

Not under active development; they are where much of the runtime was first
proven, and several stay in the [regression gate](docs/REGRESSION_GATE.md).

| Game | Title ID | Where it got to | Repo |
|------|----------|-----------------|------|
| **Virtua Fighter 5** (Sega AM2) | BLUS30020 | Renders its NOW LOADING, CRIWARE and AM2 screens; zero SPURS and zero PSN imports | [sp00nznet/vf5](https://github.com/sp00nznet/vf5) |
| **Tokyo Jungle** (Crispy's/SCE Japan) | NPUA80523 | Data install, SPURS jobs, title screen and the main menus | [sp00nznet/tokyojungle](https://github.com/sp00nznet/tokyojungle) |
| **You Don't Know Jack** (Jellyvision/THQ) | BLUS30569 | Menus and answerable quiz questions; movie-backed screens still draw noise | [sp00nznet/youdontknowjack](https://github.com/sp00nznet/youdontknowjack) |
| **flOw** (thatgamecompany) | NPUA80001 | First draws with the real `libsre.prx`; assets load | [sp00nznet/flow](https://github.com/sp00nznet/flow) |
| **Rubber Ducky** (Sony E3 2006 demo) | NPEA00003 | A debug build with full symbols — the lifter's ground truth, not a game target | [sp00nznet/rubberducky](https://github.com/sp00nznet/rubberducky) |

### In the community

Ports other people are running on ps3recomp, whose fixes come back upstream:

- **inFamous** ([@NoahBPeterson](https://github.com/NoahBPeterson)): in game on
  macOS/arm64 at around 13 fps, booting on Sony's own liblv2 and libsre (LLE).
  Its exact SPU float and VMX work landed in v0.15.0 (#286, #287), and
  [@erikomis](https://github.com/erikomis)'s *inFAMOUS 2* bring-up on the same
  branch sent six fixes (#311-#316).
- **Twisted Metal** ([@Kurtisone](https://github.com/Kurtisone)): menus on
  Linux/Vulkan, the deferred renderer's lighting and post-FX included. Most of
  v0.14.0's draw-engine and Vulkan work came out of this port.
- **Killzone 3** ([@undecuple](https://github.com/undecuple)): all nine
  chapters load and run five minutes of scripted play, and one chapter has
  been played by hand to its end (Windows build, run under Proton). Its
  general fixes went upstream through #214 and the PRs that followed it.
- *LittleBigPlanet* ([@sagemono](https://github.com/sagemono)), *Yakuza: Dead
  Souls* ([@canersaka](https://github.com/canersaka)), *God of War II HD* and
  *Ben 10 Omniverse* ([@andrebrumdev](https://github.com/andrebrumdev)), and
  *DBZ Budokai HD* ([@gnome41](https://github.com/gnome41/ps3recomp-dbz-budokai-hd)).
- **Eight native macOS/arm64 Metal ports** ([@erikomis](https://github.com/erikomis)).
  [*Resistance: Fall of Man*](https://github.com/erikomis/resistance-recomp) loads
  all 30 levels and has been played from York to Cheshire.
  [*Resistance 2*](https://github.com/erikomis/resistance2-recomp) is playable into the
  Bay Area, and [*Resistance 3*](https://github.com/erikomis/resistance3-recomp) at
  the start of the campaign. [*inFAMOUS*](https://github.com/erikomis/infamous1-recomp)
  reaches its first tutorial, and New Marais is playable in
  [*inFAMOUS 2*](https://github.com/erikomis/infamous2-recomp).
  [*Afro Samurai*](https://github.com/erikomis/afro-samurai-recomp)'s first level is
  playable. [*Asura's Wrath*](https://github.com/erikomis/asuras-wrath-recomp)
  is in early alpha, and [*PES 2013*](https://github.com/erikomis/pes2013-recomp)
  plays full matches at 60 fps. Status is as each port's README reports it.
- [**Initial D: Extreme Stage**](https://github.com/riverzhou/InitialD)
  ([@riverzhou](https://github.com/riverzhou)): menus and first-person races
  render on Windows, with music, sound effects and saves. Its README reports a
  slow opening movie and some flicker.

Ask in the [Discord](https://discord.gg/CRpzGWZFcu) to get yours listed.

Want to port a game? Start with the [Getting Started](#getting-started) section, check [docs/MODULE_STATUS.md](docs/MODULE_STATUS.md) for system library coverage, and see the [Game Porting Guide](docs/GAME_PORTING_GUIDE.md) for a real-world walkthrough.

## Relationship to Other Projects

| Project | Role |
|---------|------|
| **[RPCS3](https://github.com/RPCS3/rpcs3)** | Our primary reference for HLE module behavior and system call semantics. Standing on the shoulders of giants. |
| **[XenonRecomp](https://github.com/hedge-dev/XenonRecomp)** | PowerPC recompiler for Xbox 360. Same ISA family and the same approach; our lifter is our own. |
| **[N64Recomp](https://github.com/N64Recomp/N64Recomp)** | Pioneered the modern static recomp approach. Our architecture follows the same "recompile to C, link with runtime" philosophy. |
| **[PS2Recomp](https://github.com/ran-j/PS2Recomp)** | Sibling project for PS2. Different ISA (MIPS vs PowerPC) but same spirit. |
| **[ReXGlue](https://github.com/rexglue/rexglue-sdk)** | The closest sibling this project has: a static recompilation SDK for the Xbox 360, turning PowerPC into portable C++ compiled ahead of time rather than interpreted. Same shape as ps3recomp — a toolkit plus a runtime, with game ports built on top — and a generation of Xenon hardware away from Cell. Their release engineering covers five platforms from one reusable build workflow, with nightlies and tagged releases that publish artifacts. |
| **[pcrecomp](https://github.com/sp00nznet/pcrecomp)** | Our PC recompilation toolkit. Shared philosophy of "analyze → disassemble → lift → link → ship". |

## Building Blocks We Leverage

- **RPCS3**: a behavioural reference for HLE modules and syscalls. We read what it does and then write our own. No RPCS3 (GPL) code belongs in this tree.
- **Direct3D 12 / Metal / Vulkan**: RSX graphics translation. D3D12 is the backend that runs games in this tree today. Metal (macOS) and Vulkan (Linux, opt-in, see [docs/BUILDING.md](docs/BUILDING.md#the-vulkan-backend-linux-opt-in)) run guest shaders on the shared draw engine. CI draws with the headless null backend.
- **SDL2**: input and audio off Windows. `cellPad` and `cellAudio` always use their SDL2 backends on non-Windows hosts, so SDL2 is required there; on Windows they use XInput and WASAPI. SDL2 does no windowing here; each graphics backend makes its own.
- **FFmpeg** (optional, loaded at run time): video decode for cellVdec and ATRAC3plus for cellAtrac. It is never linked and never vendored.

## Contributing

This is a massive undertaking and we need help. Here's how to get involved:

- **HLE Module Authors** — Fill in the partial modules (media decode, SPURS edge cases) from documented behaviour
- **PPU/SPU Experts** — Improve the disassembler and lifter accuracy
- **Graphics Engineers** — Bring Metal and Vulkan to D3D12 parity, then run a title on them
- **Game Testers** — Try recompiling titles and report what breaks
- **Documentation** — Help us map out the PS3's system library landscape

See [CONTRIBUTING.md](CONTRIBUTING.md) for guidelines.

Not sure where to start, or want to sanity-check an idea first? Ask in the
[Discord](https://discord.gg/CRpzGWZFcu) — several of the people working on ports
and on the lifter are there.

## Legal

This project does not contain any proprietary Sony code, firmware, encryption keys, or copyrighted material ([docs/FIRMWARE_LLE.md](docs/FIRMWARE_LLE.md) explains how LLE works without shipping firmware). It provides clean-room implementations of system library interfaces based on publicly documented behavior. You must provide your own legally obtained PS3 game files.

Contributors are credited in **[CONTRIBUTORS.md](CONTRIBUTORS.md)**.

## License

MIT License. See [LICENSE](LICENSE) for details.

ps3recomp was created by Ned Heller ([@sp00nznet](https://github.com/sp00nznet)).
Ports, videos and write-ups built on it are welcome. Please name ps3recomp and
link this repository, and keep the copyright notice in LICENSE, which the MIT
licence requires.


## Changelog

### v0.23.0 — *"Sixteen"* (January 2027)

*Sixteen pull requests, thirteen commits that had only been in
[@pclapida](https://github.com/pclapida)'s fork, and three that
[@kannibalk1w1](https://github.com/kannibalk1w1) had in larger pull requests.
With them, our Twisted Metal port plays matches from start to finish on
Windows.*

**Default-behaviour changes**
- **D3D12 live renderer** (*[@pclapida](https://github.com/pclapida)*, from their
  fork; `=0` on a switch goes back):
  - the depth bounds test (`LD_DEPTH_BOUNDS`), and shadow maps read from the
    depth buffer with the hardware comparison (`LD_SHADOW_DEPTH16`);
  - colour target selectors 0 and 2, so a depth-only pass writes no colour
    (`LD_CT_SELECT`);
  - a depth buffer read as packed bytes (`LD_ZETA_AS_ARGB`), and a float read
    from an RGBA8 surface (`LD_X32_SURFACE`);
  - NV3089 copies between main and local memory go through guest memory, so SPU
    jobs see the pixels and what they write is shown (`LD_NV3089_GUEST`);
  - a feedback copy is reused until its surface is written again
    (`LD_FEEDBACK_GEN`), and a display buffer of another size fills the window
    (`LD_PRESENT_STRETCH`).
- **D3D12 live renderer, colours.** 1-D textures are read; they were bound as
  white, which turned *Twisted Metal*'s sky teal and its flames cream. Half-float
  textures keep values past 1.0. Texture gamma, the expansion to -1..1 and the
  sRGB framebuffer write work as in the shared draw engine
  (`LD_COLOR_CONVERT=0`).
- **3-D textures on D3D12 (live renderer) and Vulkan**, as Metal had them, with the
  slice code of *[@erikomis](https://github.com/erikomis)* and
  *[@n0madic](https://github.com/n0madic)*. Read as white, or as their first slice,
  they drew *Twisted Metal*'s explosions as bright squares.
- **Draw engine** (*@kannibalk1w1*): a render
  target starts at the surface clip's origin, which puts right *Tokyo Jungle*'s
  blur (#987, `PS3RECOMP_ENG_CLIP_ORIGIN=0`). A depth-only pass no longer claims
  the surface at a leftover colour address (#990, `PS3RECOMP_ENG_DEPTH_ONLY=0`).
- **Vulkan** (*@kannibalk1w1*): converted vertices stay in a block the GPU keeps,
  as on Metal (#985, `PS3RECOMP_ENG_VCACHE=0`). A draw copies only the vertex
  constant rows its program names, and draws with the same textures share a
  descriptor set (#986, `PS3RECOMP_VK_VS_ROWS=0`, `PS3RECOMP_VK_SETS=0`). A depth
  buffer or shadow map read as a colour texture is converted on the GPU (from
  #938, `PS3RECOMP_VK_DEPTH_AS_COLOR=0`), and released images wait for the open
  batch instead of ending it (from #978, `PS3RECOMP_VK_DEFER_DESTROY=0`).
- **Windows mixes one sound block every 5.33 ms**, on the clock, with the pacer
  *[@mmkzer0](https://github.com/mmkzer0)* wrote for the other hosts (#826). It
  followed the sound device, which takes 10 ms at a time, so a game's audio
  events came in pairs. A game that mixes at each event, as Sony's libmixer does,
  left every second block empty: the movies of *Twisted Metal* crackled.
- **A port keeps its speed when another window is in front.** Windows 11 slows such
  a program down and makes its short waits up to 15 ms long. In a *Twisted Metal*
  match that meant 13.3 fps instead of 16.5, and a fifth of the sound was missing.
  *[@canersaka](https://github.com/canersaka)*'s runner had opted out of this already;
  now the runtime does it for every port.
- **Windows has an on-screen keyboard** (*[@tekulvw](https://github.com/tekulvw)*,
  #750). A game that asks the player for text gets a small dialog on its window,
  with any renderer. A default build used to turn every request down, so no game
  ever got a word from the player (`-DPS3RECOMP_NATIVE_OSK_WINDOWS=OFF`).
- **LAN games work** with `PS3_NET_ONLINE=1`. A game is on one network adapter: the
  one with the route to the internet, or the one `PS3_NET_IP` names. cellNetCtl
  reported the first address of the host name, often a VPN's, and Windows sends a
  broadcast on one adapter, a different one each time, so players in one network
  could not find each other. Two copies of *Twisted Metal* have played a match.
- **The player's name** (`--username`, `PS3_NP_ONLINE_ID`) is the console user's name
  too, so the players of a LAN game are not all called "User".
- **The MFC lookup cache is on** (*@tekulvw*, an
  option since #421). Every DMA register access walked a list under a lock that
  all SPU threads share. In a *Twisted Metal* match: 13.0 fps instead of 11.7
  (`SPU_MFC_LOOKUP_CACHE=0`).

**New**
- **Every SPURS job is found before the first run** (#992). A job sits in an
  executable without an ELF header, so `extract_spu_images.py` missed it, and the
  game waited forever for a job with no lifted code. It now carves them too: 30
  in *Twisted Metal*, five each in *Tokyo Jungle*, *Saints Row 2* and *Afrika*.
- **`SPU_FLOAT_RZ=1` works on x86** (*[@rigaz29](https://github.com/rigaz29)*'s
  #632, extended in #989). SPU single precision runs as host instructions at
  round toward zero, with the results of the exact path: about 0.6 ns an
  operation instead of 3.9 on a Zen 4 with AVX2 and FMA. Off by default.
- **Faster SPU loops** (#997). `--local-regs` keeps the registers of a loop in C
  locals, and `-DPS3RECOMP_SPU_RZ_FIRST=1` inlines only the native float form, for
  a port that always runs with `SPU_FLOAT_RZ=1`. In a *Twisted Metal* level: 16.0
  fps instead of 13.7. Results stay the same, bit for bit.
- **Lifted SPU code compiles to less on x86.** On Windows every float operation
  went through memory for its result, and clang took the pointers of a loop apart
  at each use. In a *Twisted Metal* match: 16.6 fps instead of 14.9.
- **Decoders that jump through registers run faster.** A repeated computed jump
  takes a short way through *@tekulvw*'s dispatch cache, and with
  `--merge-chunks` it does not leave the function at all. *Twisted Metal*'s MP3
  decoder gets a quarter more done.
- **`cellSpurs_set_module_priority()`** lets a port run its sound mixer ahead of
  the job threads. In a *Twisted Metal* match on a busy PC, half a percent of the
  sound was silence with it and five percent without.
- **For titles whose SPU jobs work on the frame** (*@pclapida*):
  `GCM_SEMA_ACQUIRE=2` waits for a semaphore in place. A title can hold the
  walker at a park (#870) or delay a copy until its jobs are done, and present
  every flip.
- **More SPU code is lifted instead of interpreted** (#994): functions reached
  only through a C++ vtable of one or two entries, and the cases of a switch past
  the 32nd. Jobs that take interrupts can be lifted with `--return-entries` under
  `build_spu_workloads.py --images`, too. *Twisted Metal* interpreted up to 2.8
  million SPU steps a second in a level, which broke up its sound; now none.
- **The lifter says when `--code-end` drops real calls** (#991). Nine were missing
  from our *Twisted Metal* port without a word, and a match froze on one of them.
- `PS3RECOMP_VK_KICK=1` hands recorded draws to the GPU without waiting for them
  (*@kannibalk1w1*, from #978, after a patch by
  *[@Deftones565](https://github.com/Deftones565)*).
- `PS3RECOMP_VK_POST_AA=fxaa` smooths the displayed picture (*@kannibalk1w1*,
  #988).
- The D3D12 live renderer fetches a draw's vertices in one vectorised call
  (#996), 17 percent of the command walker's time in *Twisted Metal* instead of
  27. Textures of 16- and 32-bit components decode several times faster in every
  renderer that shares the decoder.
- **Scripted pads for players two to four**: `PAD_FILE2`, `PAD_FILE3` and
  `PAD_FILE4` do for their port what `PAD_FILE` does for the first. The port counts
  as connected, so split screen can be tried without a second controller.

**Fixed**
- **Fragment programs: a source is clamped before its absolute value is taken**, not
  after. `sqrt(saturate(x))` came out infinite for a negative x, on every renderer,
  and *Twisted Metal*'s chrome glowed white.
- **Split screen shows every view.** A clear under a scissor clears only that part,
  on Vulkan and the D3D12 live renderer too; *[@erikomis](https://github.com/erikomis)*
  did it for the shared draw engine and Metal in v0.18.0 (#560). *Twisted Metal*
  blanks the corners that its two views leave free, and both views went with them.
- **Targets that share memory share their pixels** (Vulkan, D3D12 live). A title can
  draw into part of a surface by naming an address inside it, or with a smaller
  clip, and then use the whole. Each was an image of its own: where two players of
  *Twisted Metal* choose their cars, one view came from an older picture and the
  other covered the screen. A texture over part of a target shows that part, no
  longer the whole squeezed into it: the camera of a remote bomb.
- **A mesh of more than 65,536 indices is drawn whole.** libgcm cuts a draw into
  packets of 256, and the D3D12 live renderer and the shared draw engine (Vulkan,
  Metal) kept 256 of them and dropped the rest. *Twisted Metal*'s largest map has
  such meshes.
- **A SPURS task that ended while an SPU was still creating it stopped its creator.**
  It left a state in its exit record that the SPU task library does not accept.
  *Twisted Metal*'s physics tasks create each other: now and then one was stopped
  while it held a lock, and the match froze.
- **A signal to a SPURS task is no longer lost when the task was woken a moment
  before.** Its bit was cleared only once the task's host thread ran again, and a
  second signal sent until then went down with the first. *Twisted Metal* stood
  still in a menu after some thousand frames.
- **A command ring is no longer taken for overrun while the title moves to its next
  block.** The rescue for a ring written past its end read the title's context
  halfway through the change, and ran a whole block again. *Twisted Metal* then
  stood still for 20 seconds up to a minute, in two of five runs.
- **`cellGcmAddressToOffset` refuses a host pointer.** HLE functions take guest
  addresses. A port's own code that passes `&variable` got no result and had a word
  written into the title's memory, somewhere else in every run; in *Twisted Metal* it
  landed in a draw list once. The porting guide, `NID_SYSTEM.md` and
  `CUSTOM_MODULES.md` showed such a call as the pattern to follow, and show the right
  one now.
- **The text conversions of `cellL10n` are found.** The table generator knows an
  export by its `cell` prefix, and these twenty have none, so a game was told "done"
  and kept an empty buffer. *Twisted Metal* lost the name typed for a LAN game.
- **`cellAdecOpenEx` exists, and no decoder has handle 0**, which a game takes for
  "not open". `CellAdecResource` has its fields in the console's order: the size
  first, then the address.
- A stalled SPU list raises one interrupt, not a second empty one (#995).
- `GCM_SEMA_ACQUIRE_MS` bounds each wait, not all of them together (#984). A
  semaphore wait that is passed over is logged once per label: a title can need one
  without a sign of it until much later. *Twisted Metal* hung at the end of any movie
  that was not skipped.
- `build_spu_workloads.py --images --merge-chunks` no longer stops with an error
  (#993).
- Windows builds pass `-ffp-contract=off` in the form clang-cl reads; the plain one
  was ignored. No result changed in the SPU programs compared.

**To pick this up**: lift the SPU images again, with `--merge-chunks --local-regs`,
make the table of HLE functions again (`gen_hle_nids.py --all`), and rebuild the
port. If `extract_spu_images.py` lists `[job]` lines, register them with
`build_spu_workloads.py --images`, and if the PPU lifter warns about `--code-end`,
lift again with the value it names. "Speed" in the
[porting guide](docs/GAME_PORTING_GUIDE.md) has the compiler settings worth trying.

### v0.22.0 — *"Sixty-Seven"* (January 2027)

*67 pull requests from fourteen contributors, seven of them here for the first
time. More than half of the batch is @xuxinsss's work on the D3D12 renderer and
the SPU helpers. The changes that are on by default are marked below.*

**Default-behaviour changes**
- **The RSX's memory copy engine works.** `cellGcmSetTransferData` sends copies
  to NV0039 on FIFO subchannel 1, and every one was read as blend and stencil
  state instead: nothing moved, and the state was damaged. Titles that compact
  their texture memory with it showed wrong textures, and fragment program
  constants that libgcm patches this way never changed. Routing by bound object
  is *[@djrobson5](https://github.com/djrobson5)*'s #815, which also keeps the
  other 2D engines out of the 3D state (*Folklore*'s and *Gran Turismo 5*'s black
  foliage). *[@xuxinsss](https://github.com/xuxinsss)*'s #950 had protected the
  state first, as an opt-in. `GCM_SUBCH1_2D=0` restores the old routing.
- **A guest `longjmp` lands in the frame of its `setjmp`**
  (*[@JonathanDC64](https://github.com/JonathanDC64)*, from their fork). It used
  to return to its own caller, so a script error that a game catches on a PS3
  ran on with the wrong registers. The SDK's pair is in 11 of the 25 titles
  tried here. It is a lifter change, so a port picks it up when it re-lifts.
- **SPURS and lv2**: a PPU push to a SPURS LFQueue reaches the SPU
  (*[@DriifterSelf](https://github.com/DriifterSelf)*, #766), a signal on a
  shared event flag wakes the right task, and a task is told its own id by the
  dispatch that runs it (*[@pclapida](https://github.com/pclapida)*, new, #848).
  Tasksets take a workload id, and `cellSpursRequestIdleSpu` refuses on an
  instance with 32 workloads. lv2 syscall 352 and the page access rights answer
  from the real state. **If your port unpacks Edge Zlib requests itself** because
  the SPU never got them, turn that off: each block would now be unpacked twice,
  which hung *Twisted Metal*.
- **`cellVideoOutGetDeviceInfo` and `cellAudioOutGetDeviceInfo`** fill the
  console's layout (*[@dysasm](https://github.com/dysasm)*, #858), and the
  `cellPamf` stream info is big-endian (*@dysasm*, #862). Titles can now read
  the list of display modes, and some take its largest, so the list ends at
  720p. A port that wants 1080p calls
  `cellVideoOut_set_resolution(CELL_VIDEO_OUT_RESOLUTION_1080)` before the game
  starts.
- **HLE imports that take a float or double** read it from the FP registers
  (*[@arithon-f](https://github.com/arithon-f)*, new, #940), and trophy info
  reaches the guest big-endian (#939).
- **Files and saves**: `cellFsRename` and `cellFsTruncate` work where
  `cellFsOpen` wrote the file. A missing autoload slot is an error, no longer a
  success (*@xuxinsss*, #881), and the code is now the one the SDK documents for
  a callback's "no data": `CELL_SAVEDATA_ERROR_CBRESULT`. *Tokyo Jungle* repeated
  its autoload check forever on any other.
- **Audio**: `cellAudioSetPortLevel` and a port's initial level are honoured,
  and a level of 0 is silence (*[@Pepe424](https://github.com/Pepe424)*, new,
  #964).
- **Every renderer**: the alpha test reads its reference in the colour target's
  format (#966), convolution filters sample linearly (#967), signed 8-bit
  textures stay signed (#969), and draws without a guest program obey the alpha
  test on Vulkan and Metal (#968)
  (*[@locossaurorex](https://github.com/locossaurorex)*, new). Vertex programs
  read the transform branch bits at run time
  (*[@n0madic](https://github.com/n0madic)*, #757), and `INLINE_ARRAY` vertices
  ignore an earlier draw's divider
  (*[@undecuple](https://github.com/undecuple)*, #904).
- **Legacy D3D12** (*@xuxinsss*): the per-draw alpha test (#928),
  `INLINE_ARRAY` draws (#926), strips and fans across index batches (#922), the
  guest's LOD limits (#878), whole mip chains (#959), surface copies in draw
  order (#954), and a texture slot reused only after every row compares equal
  (#918).
- **Network**: the client is now open-net's (*@undecuple*, #965), which began as
  `sp00nznet/psnr`; it works with either server. `cellHttp` takes request
  headers and bodies and drops a header that does not fit (#903).
- **Project template**: each flip is presented once, not twice
  (*[@manueltarouca](https://github.com/manueltarouca)*, new, #974).
- **macOS and Steam Deck**: the main thread pumps window events on macOS
  (*@arithon-f*, #941), and SDL calls share a lock with the Vulkan window, which
  fixes a crash at launch on the Deck
  (*[@kannibalk1w1](https://github.com/kannibalk1w1)*, new, #937).
- **SPU**: a function that runs off the end of its lifted range goes on at the
  next address (*@undecuple*, #936), and a DMA over a thread stack's guard page
  is skipped and logged on Linux and macOS (*@locossaurorex*, #971).
- A FIFO ring recycled while GET is at its start publishes the tail first
  (*@xuxinsss*, #916).
- **The FIFO waits for a hole in a command list.** An SPU job can fill one late.
  After 50 ms the walker used to skip to the write head and lose the rest of the
  frame, which froze *Starhawk*; it now waits up to 10 s. A park that was the
  write head keeps its 50 ms. `GCM_PARK_GRACE_MS` sets both.
- **The SPURS coordinator cannot sleep through a request.** One that arrived
  just as it fell asleep woke nobody and waited for the next timed pass, for up
  to 4 ms with every SPU idle.
- **A SPURS job chain no longer invents completion events.** Before SPU events
  were delivered, the walker sent one of its own for every finished job. Jobs
  have sent theirs for a while now, so a title heard about each job twice and
  reused memory that a job was still working on. Wwise audio froze *Tornado
  Outbreak* this way. The stand-in now only covers a job that could not report.
- **A job chain holds the command behind a job before that job runs**, like the
  PS3's job streamer. A title may refill the list as soon as the last job of a
  round has sent its event (Wwise does). On a busy PC our walker came back too
  late and ran the next round while the game was still writing it: a freeze after
  minutes. Likewise, a Run that arrives after the walker has already taken an
  appended list no longer runs every earlier job again.
- **Vector, byte-reversed and `dcbz` stores respect SPU reservations.** They
  wrote past the lock-line lock, so an SPU could put the old bytes back. Also a
  lifter change: re-lift to get it.
- **Linear textures use one pitch for every mip level.** The smaller levels were
  read from the wrong rows, which showed as stripes on anything drawn small
  (shared draw engine and Metal).
- **A main-memory offset keeps only the address bits the RSX has** (its IO window
  is 512 MB). *Starhawk* writes an index buffer's address where the offset
  belongs; we read the game's own code as indices and drew giant triangles in
  every second frame. Every renderer.
- **A flip to a shrunken copy shows the finished frame** (shared draw engine).
  *Tornado Outbreak* draws at 2560x1440 and scales the result into its display
  buffer; we presented whatever was being drawn at that moment.
- **A vertex colour set to all zeros is transparent**, not opaque black (shared
  draw engine and D3D12 live draw). Zeros used to read as "never written".
  *Tornado Outbreak*'s level-up effect blacked out the screen for good.
- **The picture ends where the video mode does.** A display buffer can be taller
  than the mode. *Starhawk* registers 1280x768 in 720p, and all 768 lines were
  squeezed into the window (Vulkan; Metal still does it).
- **A 1080p title no longer loses the legacy D3D12 device.** A frame without
  draws copied the display buffer 1:1 into the window, and 1080p did not fit. It
  is now scaled. *The Simpsons Arcade Game* runs in 1080p this way.
- **Vulkan draws into the same targets share a render pass** under
  `VK_DRAW_BATCH=1`. Each draw had a pass and a full barrier of its own, and the
  GPU did little else: 2,000 test quads take 4 ms instead of 24. The dialogue
  scenes of *Tornado Outbreak* go from 13-17 to 19-28 fps.
- **Vulkan gives each sampler state its own sampler.** The table held 64, and
  every later state got nearest filtering without mip levels. Border colours are
  honoured too, as they are on Metal.
- **Polygon offset has the guest's depth steps** on the shared draw engine, not
  the host's: shadow maps got a fraction of the bias the title asked for.
- **What the RSX draws into main memory gets there** (shared draw engine, so
  Vulkan and Metal). SPU code that read such a target saw old bytes. It is now
  stored before the RSX releases a label (`RSX_ENGINE_MAIN_TARGETS=0` for the
  old way).
- **The SPU DMA watchdog leaves sleeping SPUs alone.** A task that read one
  header per signal looked stuck after 30 s and was halted, which froze movies
  that play while a game loads.

**Opt-in**
- **D3D12** (*@xuxinsss*): shaders and pipelines kept on disk (#930, #932,
  #956), pooled heaps for compressed textures (#931), reused HLSL (#933), shared
  views and descriptor tables (#925, #960), prepared vertex layouts (#927),
  larger draw and vertex budgets (#915, #952), sampled depth that is still bound
  (#887), and faster target, state and pipeline lookups (#944, #948, #949,
  #958).
- **SPU and VMX** (*@xuxinsss*): vector lookups for `shufb`, `rotqby` and the
  estimates (#945), packed VMX float operations (#942), AVX-512 extended-range
  repair (#963), exact fingerprint reuse (#943), and no clearing of memory a job
  image is about to fill (#962).
- **Input and mods** (*@kannibalk1w1*): a thread for controllers
  (`PS3RECOMP_PAD_THREAD=1`, #979), rumble strength
  (`PS3RECOMP_PAD_RUMBLE=<percent>`, #982), and replacement game files from a
  mods folder (`PS3_MODS_ROOT`, #980).
- **Clocks**: `PS3_CLOCK_STEP_CAP=<ms>` lets a title slow down instead of taking
  large steps (*[@MaChInEgUn3](https://github.com/MaChInEgUn3)*, #911), and
  `PS3RECOMP_FRAME_QPC=1` runs the template's frame clock off the Windows
  performance counter (*@xuxinsss*, #921).
- **SPURS Task2** (`-DPS3RECOMP_SPURS_TASK2=ON`): create with BinInfo, join, and
  taskset teardown (*@xuxinsss*, #786).

**Speed**
- HLE SPURS jobs are staged straight into the context's local store, a 256 KiB
  copy less per job (#917), and read their completion pointer only after a valid
  reply (#914). AVX-512 builds round the SPU's `fma` with lane masks (#920). The
  legacy D3D12 path repeats less work per draw (#919, #923, #924) (*@xuxinsss*).
- `vperm` lifts to two `pshufb` on SSSE3 hosts (*@kannibalk1w1*, #975).
- The shared draw engine does less per draw: a texture's change check is cheaper,
  a fragment program's analysis is kept until its code changes, and floats and
  bytes are fetched a vector at a time on SSE4.1 (*@kannibalk1w1*, three commits
  of #978, which itself stays open).

**Fixes and tools**
- The PPU lifter ends a mid-function tail where its control flow ends, and
  `--insn-patches` can call a port's function right before an instruction. The
  boot harness can run on Vulkan on Windows.
- `SPU_LOCKLINE_STATS=1` names the holder of long lock-line waits
  (*@MaChInEgUn3*, #905). `EVT_PUSH_WATCH`, `SPU_PUTLOG` and `SPU_GETWATCH`
  follow data between SPU and PPU
  (*[@riverzhou](https://github.com/riverzhou)*, new, #934). A port can hook
  trophy unlocks to draw its own pop-up (*@kannibalk1w1*, #976).
- `SPU_PRINTF_TEXT=1` prints what an SPU program passes to `spu_printf`. The
  pass capture's draw log (`RSX_ENGINE_PASS_DUMP_DRAWS=1`) also lists each draw's
  sampler state, program, vertex streams and index array.
- Issue reports that led to fixes: *[@ohkora](https://github.com/ohkora)*
  (#686, LFQueue), *[@erikomis](https://github.com/erikomis)* (#664, syscall 352)
  and *[@ksknsjekss-netizen](https://github.com/ksknsjekss-netizen)* (#875,
  #876, *Dynasty Warriors: Strikeforce*). Restoring the runtime's counters on a
  throw comes from *[@tekulvw](https://github.com/tekulvw)*'s #735.

**Held for the next round**
- A rebase or a small fix first: #750, #751, #769, #773, #853, #859, #898.
- Waiting for a PR they build on: #955, #957 and #961 (on #929, two of whose
  options undo #922 and #928); #884 and #951 (on #883, which needs an off
  switch); #977, #981 and the rest of #978 (on #938, which needs splitting).
- A measurement or a run-time switch: #946, #947, #970.
- Opt-in or a gate A/B: #772, #809, #812, #868, #869, #889, #894, #896. #833
  hangs Tokyo Jungle in `cellSpursJoinJobChain` and #857 leaves VF5 spinning in
  `cellSyncBarrierTryWait`, as in v0.21.0.
- Drafts: #870, #890, #891.
- Covered by something in this release: #735 (by the new `longjmp`) and #953 (by
  #757).

### v0.21.0 — *"Forty-Four"* (December 2026)

*44 pull requests from thirteen contributors. Three of them are here for the
first time, and one more is credited for an issue report. Most of the
batch is opt-in or corrects HLE layouts and codes against the SDK. The
changes that are on by default are marked below.*

**Default-behaviour changes**
- **HLE error codes on the firmware's own bases**
  (*[@dysasm](https://github.com/dysasm)*, new, #855). About 40 modules
  (sysutil, NP, codecs, SPURS, input and network) now return the codes the
  console's modules do.
- **HLE structures in the console's layout and byte order** (*@dysasm*):
  cellSync2, cellDaisy and cellUserInfo (#860); cellGifDec and cellJpgDec
  (#856); cellKb and cellMouse (#865);
  and `cellRtc`, the export callbacks and `cellSheap` on guest addresses (#864).
  `cellMsgDialogProgressBar*` checks the open dialog's bars (#866).
- **cellSaveData** runs the callbacks of `cellSaveDataListAutoSave`
  (*[@petralithic](https://github.com/petralithic)*, new, #873), which had
  answered OK and done nothing. `ListSave2`/`ListLoad2` finish on OK_LAST and
  pass the userdata on, and `AutoSave2` no longer translates its argument twice
  (*@dysasm*, #867).
- **PPU float results that match the console** (#823). `fres` and `frsqrte`
  return the Cell's table estimates, measured on a PS3
  (*[@Simon3Sarkis](https://github.com/Simon3Sarkis)*, new, #852). Negative
  sqrt gives the default QNaN, `fmadds` and its family round once, and `stfs`
  stores the ISA's bit selection
  (*[@MatRanc](https://github.com/MatRanc)*, #844). `mfspr 268/269` read the
  time base (*[@erikomis](https://github.com/erikomis)*, #854). These are
  lifter changes, so a port picks them up when it re-lifts.
- **SPURS and lv2**: a PRX export sees its stack arguments past the eighth
  (*@MatRanc*, #845), and a policy module sees its own EA in `wklCurrentAddr`
  (#846). A SPU group join answers EFAULT for NULL
  outputs and reaps finished host threads (*@petralithic*, #871). Job-guard
  notifies no longer lose credits
  (*[@pedrowallybandeira](https://github.com/pedrowallybandeira)*, #712).
- **Points**: D3D12 draws non-indexed guest points as quads, which it had
  dropped, and Vulkan honours the guest point size and sprite coordinates
  (*[@xuxinsss](https://github.com/xuxinsss)*, #886, #885). D3D12 decodes
  fragment programs past 4 KiB (#879).
- **Metal**: a window nobody can see no longer paces the title
  (*[@tekulvw](https://github.com/tekulvw)*, #808; tune it or turn it off with
  `PS3RECOMP_METAL_DRAWABLE_BOUND_MS`). Repeated draws reuse a converted-vertex
  cache (*[@n0madic](https://github.com/n0madic)*, #718;
  `PS3RECOMP_ENG_VCACHE=0` turns it off).

**Opt-in**
- **Tracing**: `PS3RECOMP_TRACE=<file.json>` writes a per-thread frame
  timeline for Chrome or Perfetto (*@MatRanc*, #650).
  `PS3_CALLTRACE=<file>` writes a differential firmware-call trace, with
  `tools/hle_diff.py` to compare two runs (*@dysasm*, #863).
- **Sync and SPURS**: `PS3_LWCOND_REAL=1`, a real `sys_lwcond` (*@MatRanc*,
  #706). `SPURS_JC_PARALLEL=1` runs a job chain's jobs in parallel up to
  `maxContention` (*@pedrowallybandeira*, #712). `SPURS_LANES=1..6`
  (*[@robbe1912](https://github.com/robbe1912)*, #901), and
  `PS3RECOMP_SPU_JOB_KERNEL_OVERLAY=1` for non-Ver13 job binaries
  (*[@DriifterSelf](https://github.com/DriifterSelf)*, #779).
- **Native OSK on macOS**, a sheet on the Metal window
  (`PS3RECOMP_NATIVE_OSK_MACOS=ON`, *@tekulvw*, #749).
- **Metal**: a persistent `MTLBinaryArchive` pipeline cache under
  `PS3RECOMP_MSL_CACHE`, and `PS3RECOMP_METAL_VSYNC=0` (*@MatRanc*, #895).
- **Lifting**: `SPU_LS_PROBES=0` compiles the local-store diagnostics out of
  lifted SPU code (*[@MaChInEgUn3](https://github.com/MaChInEgUn3)*, #841), and
  `build_spu_workloads.py --code-end-at-word` handles SPU ELFs with trailing
  data (*@DriifterSelf*, #781).

**Speed**
- `spu_shufb` in nine SSE4.1 operations with no byte swaps, proven
  equal to the reference over every selector pair (*@MaChInEgUn3*, #716).
- `spu_drain_call` returns early on a plain return (*@MatRanc*, #888).
  Vulkan's framebuffer cache holds 1024 entries with O(1) lookup (#892), and
  its readback present copies one pixel unless a dump is due (#893).
- On Apple silicon, the clock is read without a hardware divide and
  reservation loss is polled with NEON (*@petralithic*, #877). The lv2 sync
  diagnostic switches are read once (#872).

**Fixes and tools**
- The window-title FPS counts presented frames (*@robbe1912*, #900). The
  Windows Vulkan build links (*@n0madic*, #850), and the project template
  honours the Vulkan option there (*@xuxinsss*, #880). The PM-hop benchmark no
  longer loses a count (#882).
- The cellL10n converters work on big-endian guest memory (*@dysasm*, #861).
  MinGW gets a correctly rounded `fma` (*[@undecuple](https://github.com/undecuple)*,
  #687). The SPU image tools run under `python -I` (*@petralithic*, #874).
  `PS3_SAMPLE` keeps its thread handles and adds `PS3_SAMPLE_RANKS` (*@MaChInEgUn3*,
  #842), and noisy SPURS logs are capped (*@DriifterSelf*, #899).
- Issue reports that led to fixes:
  *[@dean-k-pearce](https://github.com/dean-k-pearce)* (#823, PPU floats) and
  *@erikomis* (#664, libspurs_jq).

**Held for the next round**: rebases or small
fixes on #750, #751, #766, #769, #773, #853, #859, #862, #878, #881, #898;
opt-in or a gate A/B on #757, #772, #786, #809, #812, #868, #869, #883, #887,
#889, #894, #896; drafts #848, #870, #890, #891. #833, #857 and #858 were
pulled after the gate A/B: #833 hangs Tokyo Jungle in `cellSpursJoinJobChain`,
#857 leaves VF5 spinning in `cellSyncBarrierTryWait`, and #858 changes VF5's
boot path (`cellVideoOutGetState` is never called).

### v0.20.0 — *"One Hundred Eleven"* (November 2026)

*111 pull requests from sixteen contributors, merged in #839. Five of them are
here for the first time. Most of the batch is opt-in: new behaviour sits
behind an environment switch or a build option and is off by default. The
changes that are on by default are marked below.*

**Default-behaviour changes**
- **Pad face buttons map by position** (*[@djrobson5](https://github.com/djrobson5)*,
  new, #810). On a Nintendo-layout pad the bottom button is now Cross, not the
  button printed A. Xbox and PlayStation pads are unchanged. Set
  `SDL_GAMECONTROLLER_USE_BUTTON_LABELS=1` for the old mapping.
- **lwmutex unlock hands the lock to the oldest waiter**, as lv2 does
  (*[@zeropaulsy](https://github.com/zeropaulsy)*, new, #822). A thread that
  dropped and retook the lock in a loop always won before.
- **The POSIX cellAudio mixer is paced on the clock**, 187.5 blocks a second,
  with the device queue as a guard (*[@mmkzer0](https://github.com/mmkzer0)*,
  #826). It had run about 5% fast, so music drifted behind the picture.
- **lv2 syscall slots 41/42** (*@mmkzer0*, #794): `sys_ppu_thread_exit` is
  41, and 42 answers `ENOSYS`, per the stock firmware table.
- **On Windows the timebase and system time count from host boot**, not from
  the process's first call (*[@CapTiveEel20](https://github.com/CapTiveEel20)*,
  new, #788). Titles that seed an RNG from the clock no longer get the same
  seed every launch.
- **A draw under a scissor written empty is dropped** (*@djrobson5*, #811),
  not drawn unclipped.
- **Metal writes `[[point_size]]`** (*@djrobson5*, #813), so guest points draw
  at the size the RSX set.

**RSX and graphics**
- **Presenting** (*[@tekulvw](https://github.com/tekulvw)*): one host present
  per executed flip (`PS3RECOMP_RSX_SINGLE_PRESENT=1`, #721), adaptive flip
  pacing (`PS3RECOMP_GCM_FLIP_PACING=adaptive`, #724), direct Vulkan engine
  presents (`PS3RECOMP_VK_DIRECT_PRESENT=1`, #738), and a present thread for
  Metal and Vulkan (`PS3RECOMP_RSX_PRESENT_THREAD=1`, #741, #752) that keeps
  periodic frame dumps (#818). MetalFX spatial upscaling with
  `PS3_UPSCALE=metalfx` (*[@erikomis](https://github.com/erikomis)*, #785).
- **Vulkan**: the backend builds on Windows (*@tekulvw*, #746); unbound engine
  units read as transparent black (#754); the guest's polygon offset is
  applied (*[@MatRanc](https://github.com/MatRanc)*, #702;
  `PS3RECOMP_ENG_POLY_OFFSET=0` turns it off); blend constant factors and
  `SET_BLEND_COLOR` (*[@MaChInEgUn3](https://github.com/MaChInEgUn3)*, #782).
- **D3D12** (*[@DriifterSelf](https://github.com/DriifterSelf)*): the
  fallback projection fires only on an all-zero matrix (#771), slotted-VS FP
  PSO entries survive `vp_gen` bumps (#774), and the offscreen target and
  shader/PSO caches are larger (#780). Immediate vertices render in the live
  backend (*@tekulvw*, #662), fence waits are validated
  (*[@Tzeentchnet](https://github.com/Tzeentchnet)*, #713), and GPU waits give
  up only on a removed device (*[@undecuple](https://github.com/undecuple)*,
  #764).
- **Metal** (*[@n0madic](https://github.com/n0madic)*): a full record array is
  submitted mid-frame instead of dropping the rest, and the cap and the draw
  engine's texture cache size can be set at build time (#719, #798).
- **Draw engine and decompilers**: `RSX_FP_SAFE_DIV=1` guards `DIV`, `RCP` and
  `_rsx_inv_w` against zero-division NaNs (*@DriifterSelf*, #601); `TXD`
  (*@MatRanc*, #701) and the `Y16_X16_FLOAT` remap (#836); CMP (11-11-10)
  vertex components (*@DriifterSelf*, #775). Current-target feedback across
  size aliases (#665), depth-bounds snapshots in one texture with a per-pass
  `PS3RECOMP_ENG_DEPTH_BOUNDS=2` (#755), reused texture register decodes
  (#762) (all *@tekulvw*), and one own-target copy shared across a pass with
  `PS3RECOMP_ENG_FEEDBACK_PER_PASS=1` (*@djrobson5*, #814).
- **GCM**: the interrupt thread gets a guest thread's host stack,
  `cellGcmSetPrepareFlip` returns the buffer id, and an unmap clears a partial
  last page (*@MatRanc*, #698, #703, #704). Get is published before an NV4097
  semaphore release, and `PS3RECOMP_GCM_REPORT_BUSY_SCALE` scales the walker's
  drain time out of report time stamps (*@n0madic*, #797, #753).
  `cellGcmGetLastFlipTime` returns the last completed flip's time
  (*@undecuple*, #783). The FIFO walker can wake on an SPU write of put
  (`PS3RECOMP_GCM_SPU_PUT_KICK=1`, #816) or a PPU store of it
  (`PS3RECOMP_GCM_PPU_PUT_KICK=1`, #817) (*@tekulvw*).
- **Diagnostics** (*@tekulvw*): `PS3RECOMP_VK_FPS=1` (#736),
  `PS3RECOMP_RSX_TARGET_CHURN=1` (#737), `D3D12_DROP_STATS_EVERY` (#747).

**SPU and SPURS**
- **SPURS**: workload `maxContention` from the guest stack (*@MatRanc*, #646),
  the task attribute descriptor form auto-detected (#708), real workload
  shutdown bounded by `SPURS_SHUTDOWN_MS` (#711), `CellSpursQueue` at its SDK
  layout with `cellSpursQueuePopBody` (#832), and job `$sp` word 1 (#829). A
  job chain resumes where it stopped and a Run on a busy chain is kept
  (*[@ohkora](https://github.com/ohkora)*, #784); a chain's jobs see an SPU
  number its priority table allows
  (*[@pedrowallybandeira](https://github.com/pedrowallybandeira)*, new, #803);
  `cellSpursGetJobChainId` (*@DriifterSelf*, #777).
  `SPURS_IDLE_PROBE=0` admits as the real kernel does (*@n0madic*, #756), and
  `sys_spu_thread_write_snr` reaches a SPURS instance's policy contexts (#802).
  The default workload registry holds 4096 entries
  (*[@xuxinsss](https://github.com/xuxinsss)*, #787).
- **SPU**: semantics measured on a console — `fesd` sign, invalid DP words,
  `cflts`/`cfltu` small scales (*@mmkzer0*, #793). The drain resume resolves
  through resident code spans (*@n0madic*, #799), the SPU thread LS window at
  `0xF0000000 + spu_num * 0x100000` is mapped for DMA (#800), and a call
  bracket publishes its return pc for the whole call (#801). A depth-0 restart
  leaves no drain return point (*@tekulvw*, #806).
- **Opt-in wake-ups and counters** (*@tekulvw*): `PS3RECOMP_SPURS_WORKER_WAKE=1`
  (#819), `PS3RECOMP_SPURS_STORE_WAKE=1` (#820),
  `PS3RECOMP_RSX_RELEASE_LINE_WAKE=1` (#729), `PS3RECOMP_SPU_LIVE_HOLDERS=1`
  (#731), `PS3RECOMP_SPU_TASK_POOL=1` (#733), `PS3RECOMP_SPU_PUT_WATCH` (#744).

**lv2, PPU and HLE**
- **lv2**: semaphore and rwlock calls pin their slot, and a destroyed event
  queue waits for calls inside it (*@mmkzer0*, #794); event queues are
  published only once initialised (*@tekulvw*, #804); `sys_gpio_set`/`get`
  and a watchdog guest stack unwind (*@DriifterSelf*, #767); memory containers
  reserve from the default pool (*@MatRanc*, #699); a heap delete frees its
  blocks (*@mmkzer0*, #796).
- **PPU**: the HLE fast path writes the caller's TOC slot (*@tekulvw*, #805);
  reservation contexts register once (*@undecuple*, #758);
  `PS3RECOMP_PPU_RESV_OPEN_COUNT=1` (*@tekulvw*, #732); the HLE in-flight slot
  clears on return (*@DriifterSelf*, #776); `ps3_hle_unresolved` is wired in
  with a first-hit call dump, default unchanged
  (*[@Lincoln16yyy](https://github.com/Lincoln16yyy)*, new, #697). Hardware
  `fmaf()` for VMX on arm64 (*@MatRanc*, #834).
- **Timers**: `PS3_USLEEP_WAIT_US` (*@MaChInEgUn3*, #628) and
  `PS3RECOMP_USLEEP_SPIN_US` (*@tekulvw*, #725) for short sleeps.
- **System**: firmware answers for pad `NO_DEVICE`, the port bound and
  `cellGamePatchCheck` (*@mmkzer0*, #795); `cellGemGetState` answers
  `CELL_GEM_NOT_CONNECTED` and sceNpTrophy reports no disk space needed once
  installed (*@n0madic*, #792, #791); Sail keeps its Start/Stop tokens
  (*@tekulvw*, #663); a native OSK lifecycle with `PS3RECOMP_NATIVE_OSK`
  (#739); `-DPS3RECOMP_FIBER_BACKEND=aarch64` for cellFiber (*@mmkzer0*, #827).

**Filesystem and saves**
- cellFs shares one AIO path and id space (*@MatRanc*, #700), reports failed
  and short writes (#705), and shares one fd space with `sys_fs` (#707);
  `cellGameDeleteGameData` translates its `dirName` (#830).
  `cellFsAllocateFileAreaWithoutZeroFill`, `cellFsReadWithOffset` and
  `cellFsWriteWithOffset` (*@pedrowallybandeira*, #714, #715); `cellFsUnlink`
  deletes (*@tekulvw*, #661). The transient retry skips directories and
  `EINVAL`, and `/dev/null` maps to `NUL` on Windows (*@DriifterSelf*, #768,
  #770).
- `cellSaveDataUserListAutoLoad`/`AutoSave`, and `listParam` in the directory
  list (*@n0madic*, #789, #790).
- `PS3RECOMP_VM_WRITE_WATCH=1` lets host caches prove guest pages unchanged,
  with preservation sessions (*@tekulvw*, #727, #728).

**Tooling, templates and CI**
- Release archives are a self-contained SDK that `PS3RECOMP_DIR` can point at
  (*@Tzeentchnet*, #655).
- For ports (*@tekulvw*): `check_public_tree.py` and `fetch_sdk_pins.py`
  (#726), `ppu_function_splice.py` (#730), `lift_hooks.py` (#743), template
  build extensions and lifecycle callbacks (#742), a 4 GB-aligned POSIX arena
  (#723), glibc static-TLS in thread stack sizes (#720), and regression
  fixtures (#722).
- `PS3RECOMP_SPU_RETURN_ENTRIES` in CMake (*@MatRanc*, #831); SPU
  `run_tests.sh` 11/11 (#709) and a wider `test_ps3_tprof` window for macOS
  (#837); macOS links two syscall tests (*@n0madic*, #717); Windows CI on a
  pinned LLVM 22 clang-cl (*@mmkzer0*, #828).

**Held for the next round**: #718, #745, #807 and #808 need a rebase onto this
batch; #757, #809, #812, #815, #734, #773 and #772 change default behaviour and
wait for a gate A/B.

### v0.19.0 — *"Eighty-One"* (November 2026)

*81 pull requests from fourteen contributors, merged in #696. Six of them are
here for the first time. Most of the batch comes from ports in progress: God
of War HD and Ascension drive the SPURS, GCM and SPU work, a SoulCalibur II HD
port drives the main-memory tiles and the macOS window, and a lv2 conformance
pass brings the sync, event, file and SPU-group syscalls closer to the SDK.*

**RSX and graphics**
- **Tiles over main memory** (*[@n0madic](https://github.com/n0madic)*, #569):
  a tile bound with location MAIN is now tiled for every RSX access, as on the
  hardware, rather than read and written linearly. Block-compressed (DXT) 3D
  textures go up as volumes, in NVIDIA's VTC slice order (#585), and a
  recreated depth target's snapshot is released once (#604).
- **GCM** (*[@rigaz29](https://github.com/rigaz29)*): `GCM_FIFO_SEGMENT=<bytes>`
  hands the command ring out in segments, as libgcm does, so the walker can
  start on a frame while the title is still writing it (#566; unset, nothing
  changes). Offset tables follow later maps and unmaps, a report is held until
  the SPU task round it signals has caught up, FP helpers are emitted on
  branched programs, and X16 and DDX/DDY are handled (#635). The FIFO walker
  decodes the new-style JUMP (*[@undecuple](https://github.com/undecuple)*,
  #675), and the tile and zcull call lines print only in verbose mode (#676).
  The context end sits at the wrap JUMP slot, `begin + size - 4`
  (*[@MatRanc](https://github.com/MatRanc)*, new, #648), and
  `GCM_HANDLER_THREAD=1` delivers handlers from a dedicated thread (#647).
  `cellGcmGetConfiguration` reports 249 MiB of local memory, which fits a
  28-bit heap size field (*[@StepanovGV2021](https://github.com/StepanovGV2021)*,
  new, #660).
- **D3D12** (*[@DriifterSelf](https://github.com/DriifterSelf)*, new):
  descriptor ranges cover all 16 texture units, the offscreen target limit
  goes from 16 to 64, linear texture row pitch is tracked, and
  `D3D12_NO_DBG` turns off the debug layer (#600). `QUAD_STRIP` and `POLYGON`
  draw (#617), and unnormalized texture scaling reaches the fragment-program
  pipeline (#618). Both renderers pick the high-performance adapter, with a
  WARP fallback (*@undecuple*, #669), and a frame with no RSX commands
  presents the CPU-blit scanout (*[@xuxinsss](https://github.com/xuxinsss)*,
  #695).
- **Metal**: `PS3_AA=smaa` (SMAA 1x), `PS3_VIBRANCE` and `PS3_CONTRAST` in the
  present pass, all off by default
  (*[@erikomis](https://github.com/erikomis)*, #470). The depth-bounds test is
  emulated where the backend has none (#694), and the MSL cache names the
  translator by a hash of its sources (*@n0madic*, #609).
- **Vulkan** (*[@tekulvw](https://github.com/tekulvw)*): R32F and RGBA32F
  colour targets (#681), and stale engine releases kept off live objects
  (#682).
- **Draw engine and decompilers**: `SET_ZMIN_MAX_CONTROL`'s depth clamp is
  honoured (*@erikomis*, #693), explicit current vertex colours are preserved
  (*@tekulvw*, #658), missing vertex attribute components expand with
  w = 1.0 (*@DriifterSelf*, #597), and fragment programs honour the
  per-source input precision modifiers (*@undecuple*, #670).

**SPU and SPURS**
- **SPURS** (*@rigaz29*, #629): `CellSpurs2` with 32 workloads,
  `cellSpursInitializeWithAttribute2`, Taskset2 and Task2, and tasks an SPU
  creates. These were faked as `CELL_OK` or stopped at 16 workloads before.
  `argTaskset` is carried through the taskset attribute (*@MatRanc*, #643),
  `maxContention` is clamped and `cellSpursRequestIdleSpu` implemented (#649),
  and `SPURS_IDLE_MAX` caps the kernel's idle back-off, default unchanged
  (*[@MaChInEgUn3](https://github.com/MaChInEgUn3)*, #659).
- **Relocatable lifts** (*@MaChInEgUn3*, #636): `spu_lifter.py --reloc` lifts
  position-independent SPU code once and runs it wherever a title copies it in
  local store.
- **Faster paths**: quadword LS access as one load or store plus a word-swap
  `pshufb` on SSSE3 x86 (`SPU_LS_VEC`, #637); MFC parameter channel writes
  latch without a `mfc_for` lookup (#626); the lock-line spin sleeps after
  about 1 ms (#666), and the holder list is a contiguous, prefetched array
  (#672) (all *@MaChInEgUn3*). NEON `fi` and `cflts` on ARM64 (*@tekulvw*,
  #677) and a four-lane SSE4.1 form of the single-precision helpers (#683).
  The interpreter decodes through one 2048-entry table indexed by
  `insn >> 21`, generated by `tools/gen_spu_interp.py`
  (*[@mmkzer0](https://github.com/mmkzer0)*, new, #688).
- **Channels** (*[@MaxLeiter](https://github.com/MaxLeiter)*, new, #619):
  ordered wakeups, a masked `RdEventStat`, a word-sized SRR0 and an aligned
  atomic LSA. Address-only overlay registries reject unrelated large GETs
  (*@tekulvw*, #654).

**PPU and lv2**
- **Conformance** (*@MaxLeiter*): sync primitives — trylock `EDEADLK`,
  timeouts, rwlock timed locks and destroy rules, lwmutex `EBUSY` (#621);
  event queue destroy honours its mode, and a timed receive runs to an
  absolute deadline (#622); the Windows join no longer frees the slot under
  the exiting thread (#623); SPU thread group destroy, start state and error
  returns (#624); HLE heap `delete_heap` and bounds, and the boot window's
  close quits through `ps3_host_quit` (#625). A contended
  `sys_lwmutex_trylock` returns `CELL_EBUSY`
  (*[@ohkora](https://github.com/ohkora)*, new, #684).
- **Threads** (*@tekulvw*): the executable's primary thread priority is
  honoured (#651), and completed callbacks are told apart from missing
  dispatch (#652). The main thread's stack address and size are filled in
  after it registers (*@xuxinsss*, #596).
- **Lifter and loader**: the module TOC is recovered from the OPD majority
  when there is no `.got` section name (*@xuxinsss*, #691). Per-thread caches
  for HLE NID lookups, profiler breadcrumbs and indirect-call targets, and
  exact VMX converts (*@rigaz29*, #634). `vmaddfp`/`vnmsubfp` without a libm
  call per lane (*@undecuple*, #674).
- `sys_memory_container_get_size` returns the right value, and syscall 350
  is registered (*@MatRanc*, #644).

**HLE libraries**
- **Files**: SDK open flags and error codes in `sys_fs`, and
  `EBADF`/`EMFILE`/`EINVAL`, file times and dot entries in cellFs
  (*@MaxLeiter*, #620). `cellFsAioWrite` (*@MatRanc*, #641) and
  `cellFsFtruncate` on the active fd table (#645). `PS3_DEV_FLASH` may name
  several roots (*@n0madic*, #605).
- **Audio and media**: cellAdec decodes AC3 through the run-time FFmpeg
  loader (*@undecuple*, #671); cellAudio's `AUDIO_WAV` and `AUDIO_PEAK` work
  on the POSIX mix thread, and `AUDIO_RATE` has no holes (*@n0madic*, #606);
  `PS3RECOMP_ATRAC_LGPL=OFF` links a stub in place of the LGPL decoder (#611).
  cellPamf reader calls on an uninitialised reader return `INVALID_ARG`
  (*@ohkora*, #685), and Sail keeps its allocator argument (*@tekulvw*, #653).
- **System and network**: cellGame reports 40 GiB − 256 KiB free above 4 GiB,
  so `hddFreeSizeKB * 1024` cannot wrap (*@erikomis*, #692). cellVideoOut
  reports stereoscopic 3D resolutions unavailable (*@MatRanc*, #642).
  `cellSysutilNpEulaCheck` legacy stub (*@DriifterSelf*, #616). sceNp answers
  presence details and entitlement lists offline (*@tekulvw*, #679);
  sceNpSignaling gives connections for Matching2 room members, with context ids
  from 1 and `ActivateConnection` (*@undecuple*, #690); cellSysutilAvc2
  exports Load, Unload and the setters (#689). cellVoice's port functions cite
  their SDK references (*@tekulvw*, #487).
- **Input**: the keyboard fallback on pad port 0 works on macOS and with SDL
  (*@n0madic*, #612).

**Platforms and build**
- **macOS** (*@n0madic*): a Quit item in the app menu and no alert sound on a
  key press (#613); a resizable window that keeps the aspect ratio, and
  `PS3RECOMP_FULLSCREEN` (#614). Apple Silicon setup docs match CI
  (*[@Tzeentchnet](https://github.com/Tzeentchnet)*, #656), walker profiling is
  bounded by elapsed time (#657), and CI runs on `macos-15` (*@tekulvw*, #680).
- **MinGW**: `ppu_loader` builds with GCC (*@n0madic*, #610); header-defined
  shared data uses `selectany`, and `timespec_get` works on msvcrt
  (*@undecuple*, #668).
- **Linux**: the templates use the Vulkan backend when it is built
  (*@MatRanc*, #640).
- The runtime exports its probed SSE4.1 requirement to consumers (*@tekulvw*,
  #678).

**Tooling and tests**
- `ps3_env_once()` looks an environment switch up once per name, and replaces
  the `getenv` calls on the SPURS job, workload dispatch and cellFs paths
  (*@erikomis*, #515).
- `test_trophy_registration` (#607) and `test_gcm_flip_status` (#608) link and
  run in CI again (*@n0madic*). `sync_stress` takes tick differences modulo
  2^32, so it passes after 24.8 days of host uptime (*@undecuple*, #627).

**Known issue**
- You Don't Know Jack's boot hang from v0.18.0 is unchanged: v0.18.0 and
  this release reach the same point on the regression gate. The other four
  gate ports match v0.18.0 too.

### v0.18.0 — *"One Hundred Fifty-Five"* (October 2026)

*155 pull requests, 152 of them from ten contributors, merged in #594. The biggest batch so
far, and a different shape from the last few: less of it comes from one port
and more of it is platform work that every port gets. D3D12 and Metal both
grow a real pipeline cache, raw SPUs run on macOS and Linux, the SPU helpers
gain SSE4.1/AVX2 and exact NEON paths, and the diagnostics that had crept into
the hot loops are now all behind gates.*

**RSX and graphics**
- **D3D12** (*[@rigaz29](https://github.com/rigaz29)*, new): indexed triangle
  lists are drawn with their own indices (#530); guest depth/stencil state and
  samplers are folded into the guest-FP pipelines (#558), with depth surfaces
  per zeta offset that are readable as textures and FP depth export (#559).
  Guest textures stage through a shared upload ring with least-recently-used
  slots (#579), vertices are converted once per draw (#518), and a small batch
  can be held back across two flips (#583). The texture-slot SRVs that were
  overwriting the SRV heap are gone (#557). New `D3D12_VSYNC=0` (#575) and
  on-demand RenderDoc capture with resources named in guest terms (#561).
  Duplicate clear-presented flips are skipped, and only those
  (*[@Tzeentchnet](https://github.com/Tzeentchnet)*, new, #486).
- **Metal** (*[@erikomis](https://github.com/erikomis)* unless noted): HLSL→MSL
  translations are cached in memory and optionally on disk (#511), a vertex
  program's position invariant compiles (#563), `SET_TEXTURE_BORDER_COLOR` is
  honoured in the sampler (#476), and the staging arena records into a pooled
  `MTLBuffer` (*[@tekulvw](https://github.com/tekulvw)*, #440) with one reused
  buffer for depth readback (#461).
- **Vulkan**: per-target colour mask and blend enable for MRT sets (#516);
  `VK_DRAW_BATCH=1` records engine draws, snapshots, uploads and clears into a
  single submission (*[@MaChInEgUn3](https://github.com/MaChInEgUn3)*, #532),
  with readback staging reused and changed textures refreshed in place (#552).
- **Draw engine**: a scissored `CLEAR_SURFACE` clears only the scissor (#560),
  user clip planes are honoured (#537), and so is the polygon offset (#562). A
  depth read as a texture converts on the GPU, with eviction from full
  surface/zeta tables (*[@n0madic](https://github.com/n0madic)*, #499); a depth
  snapshot is the region the texture names (#507) and a stale one is released
  (#502). A compressed texture is never a render target's output (#508). A
  larger surface is reused only on the same sample grid (*@tekulvw*, #422),
  each texture key remembers where it was last found (#438),
  engine-rewritten textures upload without a full hash (#439), the per-draw
  pipeline key is cheaper (#459), index runs append in one pass (#465), and
  the depth-to-guest row conversion vectorizes (#460).
- **Decompilers and vertex fetch**: shadow compare is `depth FUNC reference`,
  not the reverse (*@n0madic*, #424); 3D texel coordinates divide by depth
  (#482); the vertex program branches on the transform branch bits, with
  leaders up to slot 544 (#485); WPOS counts pixels on antialiased targets
  (#446) and follows the RSX's own window convention — `SET_SHADER_WINDOW`
  origin and pixel centres (*@MaChInEgUn3*, #589). Vertex array addresses wrap
  at 28 bits (#504), frequency 1 under a modulo divider bit is one element for
  the whole draw (*@n0madic*, #547), CMP (11-11-10) attributes decode
  (*@rigaz29*, #529), and a draw's vertices are fetched attribute by attribute
  (*@tekulvw*, #458). `rsx_dispatch` emits an immediate vertex for every
  completing ATTR0 encoding (#463). Linear A8R8G8B8 decodes with one rotation
  per texel (#432), the depth formats present their one channel on every
  crossbar source (*@n0madic*, #501), and the swizzled decode steps the offset
  instead of re-interleaving each texel (*@rigaz29*, #578).
- **GCM FIFO walker** (*@rigaz29* unless noted): NOP runs are passed over and
  3D method runs decoded a command at a time (#554), vertex-program methods
  are taken first with one diagnostic gate per FIFO word (#548), the drain's
  own ring recycle counts as the JUMP to begin (#553), `GCM_PARK_GRACE_MS`
  bounds how long a park may stand (#531), a park is forgotten once the walker
  has left it (*@erikomis*, #541), and a resync replays the label releases it
  skips (#513). GCM handlers run from blocked semaphore waits on Windows
  (#576). A flip in the FIFO restores `ZSTENCIL_CLEAR_VALUE`, and a 0 clear
  value is the near plane (*@n0madic*, #526). `rsx_state` is handed only the
  methods with outside effects under the draw engine (*@tekulvw*, #466), and
  the EA→IO lookup behind the SPU put hook is bounded (#449).

**SPU, SPURS and threads**
- **Raw SPUs run on macOS and Linux** (*@erikomis*, #473), each with its own
  program; `SPU_RunCntl = 0` stops a running one (#505), and raw-SPU images can
  carry a parameter area the loader fills in (#538).
- **Dispatch and residency** (*@tekulvw*): streamed code regions are verified
  once per load and then dispatched by residency (#420), with resident-code
  ownership honoured when the interpreter rejoins lifted code (#419) and a
  per-thread dispatch cache in front of `spu_lifted_lookup`, on by default
  (#481). The interpreter rejoins inside resident regions (*@rigaz29*, #525).
  Indirect-dispatch registry lookups are memoized per thread (#436), as is the
  per-thread MFC engine lookup (#421), and an image's fingerprint is reused
  while its bytes are unchanged (#433).
- **Exact float**: NEON float ops without scalar fix-up lanes (*@tekulvw*,
  #445), and opt-in `SPU_FLOAT_RZ` running single precision natively under a
  round-toward-zero FPCR (#479). SSE4.1 and AVX2 forms of the per-lane integer
  and quadword helpers (*@erikomis*, #512), and AVX2 estimates, interpolation
  and float/int conversions four lanes at a time (*@Kurtisone*, #500).
- **DMA, reservations and coherency** (*@tekulvw*): `GETLLAR` without the
  lock-line lock for registered holders (#441), only the reserved lines of a
  PUT copied under it (#484), a brief spin before parking on the POSIX
  lock-line lock (#443), DMA event producers serialized with reservation-lost
  notifications (#418), a yield before sleeping when a job re-issues the same
  transfer (#448), the overlay-source scan skipped for small GETs no source
  can match (#455), and the parked-task scan bounded on every committed lock
  line (#450). `event_status` updates atomically (*@erikomis*, #492).
- **SPURS**: `WAIT_SIGNAL` wakes on coherent guest writes to the signal bitset
  (#423) and the coordinator wakes when an SPU commits the request line (#478).
- **Interpreter and lifter**: interrupt enable/disable bits are honoured on
  every taken indirect branch (#417); pending interrupts are delivered at
  merged chunk entries (#435); lifted known-target branches tail-call their
  target under `SPU_DIRECT` (*@erikomis*, #510); lifter coverage now verifies
  job-module regions and embedded SPU programs, reports dispatch misses loudly,
  and handles spilled PPU jump tables (#444). The drain shares checkpoints and
  skips calls to inactive guards (#434), resolves its thread-local transfer
  slot once per drain (#452), and runs the per-hop hooks' common case inline
  (*@rigaz29*, #533). Straight quadword load/store sequences run in the SMC
  microstep on a tight loop (*@MaChInEgUn3*, #571), and halt and `iret`
  longjmp without unwinding on 64-bit Windows (#572). The decrementer uses the
  raw monotonic clock on Apple (#451).

**Runtime, HLE and syscalls**
- **New module surface**: `cellVoiceResetPort`, `cellVoiceUpdatePort` and
  `cellVoiceGetSignalState` (*@tekulvw*, #487); `cellSysconfOpen` and
  `cellSysconfAbort` (*@erikomis*, #564); the licence area as system parameter
  `0x0122` (*[@undecuple](https://github.com/undecuple)*, #429);
  `cellPadInfoSensorMode` and `cellPadSetSensorMode` (#565); `ps3_host_quit`,
  so the window's close button and Cmd+Q reach the guest (#544).
- **Offline answers**: `cellSysutilNpEula` answers the PSN terms check through
  its callback (#542), sceNp answers tickets, account region and network time
  as OFFLINE (#543), and the cellNetCtl net-start dialog ends cancelled (#503).
- **Threads and sync**: a thread that has exited is gone, and its id is not
  reused at once (*@undecuple*, #415); a thread made above its creator's
  priority runs until it blocks under `PS3_PRIO_START=1`
  (*@n0madic*, #416); the main thread's stack information is no longer 0 + 0
  (#469); each host thread runs HLE→guest callbacks on a stack of its own
  (#489); `sys_mutex` destroy refuses a mutex that is held or has waiters
  (#490), and `MUTEX_WATCH` names the owner of a lock a thread is stuck on
  (#474). `sysPrxForUser` lwmutex moves to an atomic lock word, with a fast
  path for leaf HLE imports (*@rigaz29*, #577). The runtime's host threads have
  names (#567). lv2 syscall 22 is registered as `_sys_process_exit`
  (*[@xuxinsss](https://github.com/xuxinsss)*, new, #587).
- **Files, audio and media**: cellFs repositions the stream when a fd switches
  between read and write (*[@feanor-noldorin](https://github.com/feanor-noldorin)*,
  new, #456); `ppu_fs` serializes the fd table and reads each slot once
  (*@tekulvw*, #430); cellAudio's WASAPI path keeps 60 ms queued with the
  mixing thread ahead of the guest (#514); cellVdec drains the decoder when a
  sequence goes idle with pictures owed (#471) and never hands out handle 0
  (*@undecuple*, #495). stdout and stderr are buffered and flushed on a timer
  (#524).
- **cellPad**: a controller switched off and on again reopens (#472), XInput
  loads at run time rather than being imported (*@undecuple*, #494), a port
  with no controller reports centred sticks rather than zero (*@Kurtisone*,
  #496), `PAD_FILE` holds survive empty drain reads (*@tekulvw*, #570), and an
  empty XInput slot is polled once a second instead of every frame
  (*@rigaz29*, #581).
- **Clocks and error codes**: one host clock backs `mftb`, system time and
  timers, via `mach_absolute_time` on macOS (#540). GCM error codes move to
  base `0x80210000` and SPURS task codes onto their own `0x80410900`
  (*@undecuple*, #414).
- **PPU lifter and loader** (*@rigaz29*): guest stores inline, to match the
  inline loads (#573), on a cheaper access sequence — memory-model copy, one
  compare, a branch hint (#574); the SPU reserved-line bitmap is tested inline
  on guest stores (#534); the reservation is re-checked once the lock-line lock
  is held (#522).

**Platforms and build**
- **macOS**: one window survives an `exitspawn`, via `tools/host_window` and a
  Metal host-surface mode (*@erikomis*, #509); the guest runs off the main
  thread (#477).
- **POSIX**: the project template backs the whole 32-bit guest space, as on
  Windows (#475).
- **Windows**: the runtime builds with plain MSVC (`cl`), not only clang-cl
  (*@xuxinsss*, #588).
- **CMake**: a build configured without `CMAKE_BUILD_TYPE` is optimised rather
  than left at `-O0` (#506), and the SPU program build can lift with
  `--merge-chunks` (*@rigaz29*, #549).

**Diagnostics — all of it now gated**
- The hot paths stop reading the environment: the GCM FIFO walker no longer
  calls `getenv` per packet (*@tekulvw*, #437), `SPU_PCSAMPLE` is read once
  rather than per DMA (*@Kurtisone*, #243), and the remaining hot debug
  switches are read once (*@rigaz29*, #519, #527).
- Logs and scans become opt-in: the SPURS module-poll log is capped per process
  (#431), the PUT poison scan runs only when it can be reported (#454), the
  closed policy-module DMA trace counter stops advancing (#453), two per-event
  log lines in cellVdec and `spu_channels` are opt-in (*@rigaz29*, #521), and
  the guest load/store watch hooks are gated behind one inlined load
  (*@tekulvw*, #483).
- New samplers and reports: `PS3_TPROF` for SPU and PPU threads (#480),
  `RSX_WALKER_PROF` for the FIFO walker thread (#467), `SPU_IRQWAIT_DIAG` for
  an SPU waiting on an interrupt that never comes (*@erikomis*, #491),
  `SPU_INTERP_STATS` now listing where the interpreter was entered
  (*@rigaz29*, #523), `PS3_SAMPLE_DRAIN=1` to sample only the RSX drain thread
  (#520) with exact attribution under `PS3_SAMPLE_RVAS` and a one-thread fast
  path (#568), and an ftrace span per HLE import call with its own report
  section (#580).

**Tooling and docs**
- `lift_jobmods` lifts each job module at the link base its header names
  (*@erikomis*, #488); `ppu_lifter --insn-patches` lifts patched instructions
  as run-time switches (#539); the twistedmetal regression run removes its FIOS
  file cache first (*@Kurtisone*, #498).
- Docs (*@undecuple*): `SPU_LIFTER.md` refreshed (#425), the SPU workflow added
  to `GETTING_STARTED` and the porting guide's Phase 11 (#426), prerequisites
  made to agree across README, `GETTING_STARTED`, `BUILDING`, `TOOLS` and the
  porting guide (#427), and template paths made to match the CMake with
  `config.toml` marked reference-only (#428). `CITATION.cff` added (#535).

**Housekeeping**
- The five third-party GitHub Actions are pinned to commit SHAs (#590), the
  `release.yml` write token is scoped to the job that publishes rather than
  held by the job that compiles the tree and runs every test script (#592),
  and `.github/CODEOWNERS` records the paths that execute (#593).
- `CMakeLists.txt` said `VERSION 0.11.0`, six releases stale, so every
  configure printed `ps3recomp runtime v0.11.0`. It says `0.18.0` now.
- `runtime/spu/tests/test_spu_int_neon.c` and `test_spu_float_neon.c` run on
  the macOS arm64 job. The integer one had never been compiled by any
  workflow on any platform; neither had been built for NEON on an arm64 host.

**Known issue**
- You Don't Know Jack can hang at boot in a SPURS `EventFlagWait` that no
  workload ever sets. The race is on v0.17.0 too (1 run in 4), but this
  release hits it far more often (4 in 4 on the regression gate). It climbs
  across several merges rather than coming from one PR, and is being chased
  separately.

### v0.17.0 — *"Thirty-Three"* (October 2026)

*33 pull requests from seven contributors, merged in #413. Most of them come
from two new God of War ports (HD and Ascension), plus Killzone 3, Twisted
Metal and SoulCalibur II HD.*

**RSX and graphics**
- God of War HD on D3D12 (*[@rigaz29](https://github.com/rigaz29)*, new):
  depth/stencil-only clears no longer wipe the scene (#393). Indexed strips
  keep their winding (#391). The guest-FP pipeline cache is keyed on the code,
  not the address, which removed a full recompile per draw for programs
  uploaded to a ring (#392). The FP decompiler is told the draw's export width
  (#396). A wrapped command ring no longer overwrites commands the RSX hasn't
  read (#390). `initguid.h` is included in the right place (#389), and new
  `FP_DUMP=<n>` (#398), `PS3_HLE_TOP=<s>` (#397) and `SPU_INTERP_STATS=<s>`
  (#394) diagnostics.
- God of War: Ascension (*[@MaChInEgUn3](https://github.com/MaChInEgUn3)*,
  new): X16 textures present like B8, so the font atlas shows (#384). A
  smaller clip on the same rows reuses the surface (#382). The Vulkan pipeline
  table is as large as the engine's (#378).
- Killzone 3 (*[@undecuple](https://github.com/undecuple)*): texture offsets
  are 31 bits (#408). A texture smaller than the surface it aliases samples
  the surface's top-left (#395). `get` is published past a semaphore RELEASE
  before its label (#401). Main-memory maps take the first free IO pages, and
  are refused before `cellGcmInit` (#410).

**SPU, SPURS and threads**
- The Twisted Metal bring-up runtime is on master, so that port links again
  (*[@Kurtisone](https://github.com/Kurtisone)*, #381).
- Taskset bitsets are updated atomically on task create and exit (#388).
  `cellSpursQueueSize` is answered (#411), and non-joinable PPU threads free
  their slot when they end (#409) (*@undecuple*).
- The identical-transfer DMA halt also waits for wall time and backs off,
  so a job polling an RSX label isn't killed (*@MaChInEgUn3*, #383).
- `cellFiber` is the SDK's scheduler API, replacing the made-up one
  (*[@n0madic](https://github.com/n0madic)*, #400, closes #365).

**Memory, codecs and system**
- LV2 user allocations and mapper reservations are separate domains, and
  loaded ELF segments are never handed out
  (*[@tekulvw](https://github.com/tekulvw)*, #296).
- cellVdec: `QueryAttrEx`/`OpenEx` (#379), and time stamps and frame rate for
  MPEG-2 pictures (#380). WASAPI shared mode converts the 48 kHz stream, so a
  44.1 kHz or 5.1 device isn't silent (#385) (*@MaChInEgUn3*).
- Log caps stop at their limit (`PS3_LOG_FIRST`) instead of wrapping and
  printing on every call (*@n0madic*, #399, closes #364). MinGW builds the
  tests and reads the time zone from the system (#402).
- Lifter: jump-table bounds compares are found beyond the 30-instruction
  window (*@undecuple*, #387). `lift_jobmods --merge-chunks` is passed through
  (#386).
- The project template maps the guest arena with `mmap` on POSIX, so
  `vm_commit` can `mprotect` it
  (*[@arnaudaprahamian](https://github.com/arnaudaprahamian)*, new, #412).
- Docs: stale module counts removed (#405), Killzone 3 entry updated (#407).

Older releases: **[CHANGELOG.md](CHANGELOG.md)**.
