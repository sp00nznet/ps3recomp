# Legacy D3D12 guest shader cache (Windows)

All settings are optional. Set them before starting the program. Choose trusted local directories under your control. Records contain source and executable shader bytecode. Do not accept untrusted packs or commit generated files. Integrity checks detect accidental damage and do not authenticate a pack.

- `PS3RECOMP_D3D12_SHADER_CACHE` names the writable directory for newly compiled variants. The parent must exist.
- `PS3RECOMP_D3D12_INITIAL_CACHE` names the root of a read-only seed pack. Records live in its `dxbc-v2` subdirectory. Keep the writable directory separate.
- `PS3RECOMP_D3D12_DXBC_PRELOAD=1` reads up to 2,048 validated records and 64 MiB of payload on startup, seed first, then local. This trades startup I/O and memory for fewer reads at first use. Entries outside the budget still use disk lookup.
- `PS3RECOMP_D3D12_TRUSTED_DXBC_PRODUCER=<stamp>:<size>` (eight hex digits each) also accepts seed records built by that compiler DLL. It needs `PS3RECOMP_D3D12_DXBC_PRELOAD=1` and does not cover records beyond the preload budget. It selects a compiler and does not authenticate the pack.
- `PS3RECOMP_D3D12_SHADER_CACHE_DISABLE=1` bypasses caching.

With either directory configured, a 128-entry hot cache holds up to 32 MiB of source and bytecode. Keys include source bytes, entry point, profile, flags and the compiler DLL timestamp and image size. Missing, stale or damaged records fall back to the compiler. Pipeline creation stays on demand. No driver cache settings change.

## Optional build step

From a Windows developer prompt at the repository root, build the helper and run it on a locally supplied decrypted input containing big-endian revision 6 Cg programs.

```bat
clang-cl /std:c17 /O2 /Iinclude /Ilibs/video tools/d3d12_precompile_cg.c libs/video/rsx_vp_decompiler.c libs/video/rsx_fp_decompiler.c /Fe:prepare.exe
mkdir seed
prepare.exe input.elf seed\dxbc-v2
set PS3RECOMP_D3D12_INITIAL_CACHE=%CD%\seed
set PS3RECOMP_D3D12_SHADER_CACHE=%CD%\local
set PS3RECOMP_D3D12_DXBC_PRELOAD=1
```

The scanner accepts inputs up to 512 MiB. It bounds program size, checks offsets and limits VP branch expansion to eight distinct bits. Other variants still compile at runtime. When the optional vertex pulling header is present, `PS3RECOMP_D3D12_VERTEX_PULL=1` also generates its indexed vertex shader. When the legacy b1 decompiler is available, set `PS3RECOMP_D3D12_PREPARED_PSO=1` at build time to also generate compatible per-draw constant variants. `FP_CONSTBUF=0` keeps literal-only output. A nonzero exit means the invocation failed or found no matching programs.

## Local regression test

Run `python tools/test_d3d12_precompile_cg.py` from the same developer environment. The test uses temporary directories and synthetic shader inputs.
