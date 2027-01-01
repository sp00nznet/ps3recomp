# Fragment program source reuse on D3D12

Set `PS3RECOMP_D3D12_FP_SOURCE_CACHE=1` to reuse generated fragment HLSL when multiple graphics pipelines differ in other state. The cache is off by default. Programs over 4096 bytes are translated every time.

The render thread keeps up to 48 entries with less than 64 KiB of source per entry. A hit compares every program byte, including embedded constants, plus length, control and cube mask. Unnormalized coordinate scaling still runs on a private copy. Incomplete programs and debug overrides bypass reuse. The cache owns no Direct3D references.

Build and run the standalone collision, fallback and eviction checks from the repository root.

```bat
cl /std:c17 libs/video/tests/test_d3d12_fp_source.c
test_d3d12_fp_source.exe
```
