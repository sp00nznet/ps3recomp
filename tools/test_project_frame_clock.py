"""Exercise the template's frame clock with a coarse tick and a scripted QPC."""
import os
from pathlib import Path
import subprocess
import tempfile

from msvc_env import environ

root = Path(__file__).resolve().parents[1]
source = (root / "templates/project/main.cpp").read_text(encoding="utf-8")
clock = source[source.index("struct FrameClockMs"):source.index("static DWORD WINAPI frame_clock")]
test = r"""
#include <cassert>
#include <cstring>
using ULONGLONG = unsigned long long;
struct LARGE_INTEGER { long long QuadPart; };
static const char* flag;
static long long hz = 10000000, tick = 9000, stamp = 300;
static bool available = true;
static int calls;
static const char* setting(const char* name) {
    assert(!strcmp(name, "PS3RECOMP_FRAME_QPC"));
    return flag;
}
static bool QueryPerformanceFrequency(LARGE_INTEGER* out) {
    ++calls;
    out->QuadPart = hz;
    return available;
}
static bool QueryPerformanceCounter(LARGE_INTEGER* out) {
    ++calls;
    out->QuadPart = stamp;
    return available;
}
static ULONGLONG GetTickCount64() { return tick; }
#define getenv setting
#define _WIN32_TEST_PATH
""" + clock + r"""
int main() {
    FrameClockMs legacy;
    assert(legacy.now() == 9000 && calls == 0);
    flag = "1";
    FrameClockMs precise;
    stamp += 159999;
    assert(precise.now() == 9015);
    ++stamp;
    assert(precise.now() == 9016);
    stamp += hz * 86400ll * 50;
    assert(precise.now() == 9016ull + 86400000ull * 50);
    available = false;
    assert(precise.now() == 9016ull + 86400000ull * 50);
    tick = 9017ll + 86400000ll * 50;
    assert(precise.now() == (ULONGLONG)tick);
    FrameClockMs unavailable;
    assert(unavailable.now() == (ULONGLONG)tick);
    available = true;
    hz = 0;
    FrameClockMs invalid;
    assert(invalid.now() == (ULONGLONG)tick);
    hz = 1000;
    FrameClockMs backwards;
    --stamp;
    assert(backwards.now() == (ULONGLONG)tick);
    assert(!backwards.hz);
}
"""
with tempfile.TemporaryDirectory(prefix="frame-clock-") as td:
    tmp = Path(td)
    cpp = tmp / "test.cpp"
    exe = tmp / ("test.exe" if os.name == "nt" else "test")
    cpp.write_text(test.replace("#ifdef _WIN32\n", "#ifdef _WIN32_TEST_PATH\n"), encoding="utf-8")
    if os.name == "nt":
        cmd = [os.environ.get("CXX", "clang-cl"), "/nologo", "/std:c++17", "/UNDEBUG", str(cpp), "/Fe:" + str(exe)]
    else:
        cmd = [os.environ.get("CXX", "c++"), "-std=c++17", "-UNDEBUG", str(cpp), "-o", str(exe)]
    subprocess.run(cmd, cwd=tmp, env=environ(), check=True)
    subprocess.run([str(exe)], cwd=tmp, check=True)
print("PASS frame-clock deadlines and tick fallback")
