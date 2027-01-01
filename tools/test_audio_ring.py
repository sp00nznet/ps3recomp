#!/usr/bin/env python3
"""cellAudio's mixer across ring wraps, port levels and cellAudioSetPortLevel
(libs/audio/tests/test_audio_ring.c, which compiles cellAudio.c in). Needs
mmap and SDL2's headers."""
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
if os.name == 'nt' or not shutil.which('sdl2-config'):
    print('SKIP: the audio ring fixture needs mmap and SDL2')
    raise SystemExit(0)


def sdl(flag):
    return subprocess.run(['sdl2-config', flag], check=True, capture_output=True, text=True).stdout.split()


with tempfile.TemporaryDirectory(prefix='audio-ring-') as tmp:
    binary = Path(tmp) / 'test'
    subprocess.run([os.environ.get('CC', 'cc'), '-std=gnu17', '-O1', '-UNDEBUG',
                    '-ffunction-sections', '-fdata-sections', '-I' + str(root / 'include'),
                    *sdl('--cflags'), '-I' + sdl('--prefix')[0] + '/include',
                    str(root / 'libs/audio/tests/test_audio_ring.c'), *sdl('--libs'),
                    '-Wl,-dead_strip' if sys.platform == 'darwin' else '-Wl,--gc-sections',
                    '-pthread', '-lm', '-o', str(binary)], check=True)
    subprocess.run([str(binary)], timeout=60, check=True)
