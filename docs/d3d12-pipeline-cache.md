# Background D3D12 pipeline cache

Set `PS3RECOMP_D3D12_PIPELINE_CACHE` to an existing, trusted, writable directory dedicated to this application. Leave it unset to disable persistence. The backend does not create or prune directories. Keep the directory private because its files contain shader code and driver-specific data. The checksum detects accidental corruption and provides no authentication.

Only guest graphics pipelines are eligible. At an in-memory miss the render thread checks one file against the full pipeline key. The driver can reject a matching blob, for example after a driver update. The original description is retried without the blob. Shader compilation and pipeline creation remain on demand.

A worker takes a reference to each new pipeline and waits for 400 ms without new entries before requesting the driver blob and replacing the cache file. The queue admits up to 128 references and 16 MiB of jobs and keys. Driver memory and disk usage are separate. If the queue is full or its thread cannot start the draw proceeds without saving that entry. Backend shutdown drains accepted work before releasing the device. Abrupt exit can lose pending writes.

Run the standalone Windows test from a Visual Studio x64 developer shell at the repository root.

```bat
cl /std:c17 libs/video/tests/test_d3d12_pipeline_cache.c d3d12.lib dxgi.lib d3dcompiler.lib
test_d3d12_pipeline_cache.exe
```
