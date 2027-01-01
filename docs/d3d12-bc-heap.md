# D3D12 block-compressed texture heaps

Set `PS3RECOMP_D3D12_BC_HEAPS=1` before launching to try placed allocations for small 2D BC1/2/3 textures. The default path still uses committed resources.

The uploader has eight 8 MiB blocks. Only allocations of at most half a block with standard placement alignment qualify. Each block grows monotonically, even when individual textures are evicted. The last resource release retires the heap. Ineligible textures, exhausted space and failed allocations use the normal path. A single live resource can pin a partially occupied block. The limit covers only the pool.

From a Visual Studio x64 developer shell, run the WARP copy and readback test from the repository root.

```bat
cl /std:c17 libs/video/tests/test_d3d12_bc_heap.c d3d12.lib dxgi.lib
test_d3d12_bc_heap.exe
```
