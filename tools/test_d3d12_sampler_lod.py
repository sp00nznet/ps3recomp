"""Exercise the production D3D12 sampler descriptor without a GPU."""
import os, subprocess, tempfile
from pathlib import Path
from msvc_env import environ
if os.name != 'nt':
    print('SKIP: D3D12 sampler descriptors require Windows SDK headers')
    raise SystemExit(0)
root = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix='sampler-lod-') as tmp:
    backend = (root/'libs/video/rsx_d3d12_backend.c').read_text(encoding='utf-8')
    start = backend.index('static void vp_sampler_defaults(void)\n{')
    end = backend.index('\n}', backend.index('static int vp_sampler(', start)) + 2
    (Path(tmp)/'sampler_lookup.inc').write_text(backend[start:end], encoding='utf-8')
    binary = Path(tmp)/'test.exe'
    subprocess.run([os.environ.get('CC', 'clang-cl'), '/nologo', '/W4', '/UNDEBUG',
        '/I'+tmp, '/I'+str(root/'libs/video'), str(root/'libs/video/tests/test_d3d12_sampler.c'),
        '/Fe:'+str(binary)], cwd=tmp, env=environ(), check=True)
    subprocess.run([str(binary)], cwd=tmp, check=True, timeout=30)
    print('PASS sampler key isolation, defaults, full heap, base-only, full-chain, fractional, non-mip and inverted LOD ranges')
