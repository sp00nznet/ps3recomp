/*
 * ps3recomp - replacement files from PS3_MODS_ROOT (runtime/syscalls/vfs_mods.h)
 *
 * A small USRDIR and four mods on disk, read through cellFsOpen / cellFsStat and
 * through the raw sys_fs_open / sys_fs_stat.
 *
 *   tools/test_ppu_fs_mods.py [--exe-out PATH]
 *   test_fs_mods DIR          (DIR: scratch directory)
 */
#include "../../platform/ps3_dev_flash.c"
#include "ppu_fs.cpp"
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

/* ---- link stubs: nothing on the paths this test drives needs more ---- */
extern "C" {
uint8_t* vm_base = nullptr;
uint32_t ppu_vm_size = 0;
void vm_write32(uint64_t a, uint32_t v) { uint32_t be = __builtin_bswap32(v); memcpy(vm_base + a, &be, 4); }
void vm_write64(uint64_t a, uint64_t v) { uint64_t be = __builtin_bswap64(v); memcpy(vm_base + a, &be, 8); }
void ppu_guest_caller(char* out, size_t n) { if (n) out[0] = 0; }
void ydkj_host_bt(const char*) {}
void ps3_hle_register_ctx(uint32_t, const char*, void (*)(ppu_context*)) {}
const char* cellGame_get_hdd_title_id(void) { return nullptr; }
int64_t sys_fs_open(ppu_context*);
int64_t sys_fs_stat(ppu_context*);
int64_t sys_fs_read(ppu_context*);
int64_t sys_fs_close(ppu_context*);
}
ps3_guest_caller_fn g_ps3_guest_caller = nullptr;
const char* edat_resolve(const char* host_path, char*, size_t) { return host_path; }

namespace fs = std::filesystem;
static uint32_t rd32(uint32_t a) { uint32_t v; memcpy(&v, vm_base + a, 4); return __builtin_bswap32(v); }
static uint64_t rd64(uint32_t a) { uint64_t v; memcpy(&v, vm_base + a, 8); return __builtin_bswap64(v); }
static int fails = 0;
#define CHECK(c, ...) do { const bool ok_ = (c); printf(ok_ ? "[PASS] " : "[FAIL] "); printf(__VA_ARGS__); \
                           printf("\n"); if (!ok_) fails++; } while (0)

static void put(const fs::path& p, const char* text) { fs::create_directories(p.parent_path()); std::ofstream(p) << text; }
static std::string get(const fs::path& p)
{
    std::ifstream f(p);
    return std::string(std::istreambuf_iterator<char>(f), {});
}

enum { PATH = 0x100, FD = 0x800, SB = 0x900, BUF = 0xA00, N = 0x880 };
static ppu_context args(const char* rel, uint64_t a4, uint64_t a5)
{
    ppu_context c{};
    snprintf((char*)vm_base + PATH, 512, "/dev_bdvd/PS3_GAME/USRDIR/%s", rel);
    c.gpr[3] = PATH; c.gpr[4] = a4; c.gpr[5] = a5;
    return c;
}
/* What a title reads from the file, "" if the open fails. */
static std::string cellfs(const char* rel)
{
    ppu_context c = args(rel, 0, FD);
    cellFsOpen(&c);
    if ((int32_t)c.gpr[3]) return "";
    const uint32_t fd = rd32(FD);
    ppu_context r{}; r.gpr[3] = fd; r.gpr[4] = BUF; r.gpr[5] = 64; r.gpr[6] = N;
    cellFsRead(&r);
    ppu_context e{}; e.gpr[3] = fd; cellFsClose(&e);
    return std::string((char*)vm_base + BUF, (size_t)rd64(N));
}
static std::string sysfs(const char* rel)
{
    ppu_context c = args(rel, 0, FD);
    if (sys_fs_open(&c)) return "";
    const uint32_t fd = rd32(FD);
    ppu_context r{}; r.gpr[3] = fd; r.gpr[4] = BUF; r.gpr[5] = 64; r.gpr[6] = N;
    sys_fs_read(&r);
    ppu_context e{}; e.gpr[3] = fd; sys_fs_close(&e);
    return std::string((char*)vm_base + BUF, (size_t)rd64(N));
}
static long long cellfs_size(const char* rel)
{
    ppu_context c = args(rel, SB, 0);
    cellFsStat(&c);
    return (int32_t)c.gpr[3] ? -1 : (long long)rd64(SB + 0x24);
}
static long long sysfs_size(const char* rel)
{
    ppu_context c = args(rel, SB, 0);
    return sys_fs_stat(&c) ? -1 : (long long)rd64(SB + 0x24);
}

int main(int argc, char** argv)
{
    if (argc != 2) return 2;
    static uint8_t mem[0x10000];
    vm_base = mem; ppu_vm_size = sizeof mem;
    const fs::path root = fs::path(argv[1]) / "game", mods = fs::path(argv[1]) / "mods";
    const fs::path usr = root / "PS3_GAME/USRDIR";
    put(usr / "data/car.tex", "own car");
    put(usr / "data/road.tex", "own road");
    put(usr / "data/sky.tex", "own sky");
    put(usr / "data/tree.tex", "own tree");
    put(mods / "10-red/data/car.tex", "red");
    put(mods / "10-red/data/road.tex", "red road");
    put(mods / "20-blue/PS3_GAME/USRDIR/DATA/Car.TEX", "blue car");
    put(mods / "20-blue/data/extra.tex", "extra");
    put(mods / "_30-off/data/sky.tex", "off");
    put(mods / ".40-hidden/data/sky.tex", "hidden");
    setenv("PS3_VFS_ROOT", root.string().c_str(), 1);
    const std::string root_path = root.string();
    ppu_vfs_root = root_path.c_str();                /* the boot harness does this */
    setenv("PS3_MODS_ROOT", mods.string().c_str(), 1);

    struct { const char* name; std::string (*read)(const char*); long long (*size)(const char*); }
        apis[] = { { "cellFs", cellfs, cellfs_size }, { "sys_fs", sysfs, sysfs_size } };
    for (auto& a : apis) {
        CHECK(a.read("data/road.tex") == "red road", "%s: a mod's file is read", a.name);
        CHECK(a.size("data/road.tex") == 8, "%s: and its size reported", a.name);
        CHECK(a.read("data/car.tex") == "blue car", "%s: the later mod wins, USRDIR inside, any case", a.name);
        CHECK(a.read("data//car.tex") == "blue car", "%s: a doubled slash is the same file", a.name);
        CHECK(a.read("data/extra.tex") == "extra", "%s: a file only a mod has", a.name);
        CHECK(a.read("data/sky.tex") == "own sky", "%s: mods named _ and . are off", a.name);
        CHECK(a.read("data/tree.tex") == "own tree", "%s: any other file is the title's", a.name);
        CHECK(a.read("data/none.tex").empty() && a.size("data/none.tex") == -1, "%s: a missing file is missing", a.name);
    }

    /* A write goes to the title's file, not the mod's. */
    ppu_context w = args("data/road.tex", CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, FD);
    cellFsOpen(&w);
    CHECK(!(int32_t)w.gpr[3], "cellFs: open for writing");
    ppu_context c{}; c.gpr[3] = rd32(FD); cellFsClose(&c);
    CHECK(get(mods / "10-red/data/road.tex") == "red road" && get(usr / "data/road.tex").empty(),
          "cellFs: writing does not touch the mod");
    w = args("data/tree.tex", CELL_FS_O_WRONLY | CELL_FS_O_CREAT | CELL_FS_O_TRUNC, FD);
    put(mods / "10-red/data/tree.tex", "late");      /* the folder is read once */
    CHECK(cellfs("data/tree.tex") == "own tree", "a file added later is not picked up");
    CHECK(sys_fs_open(&w) == 0, "sys_fs: open for writing");
    c = {}; c.gpr[3] = rd32(FD); sys_fs_close(&c);
    CHECK(get(usr / "data/tree.tex").empty(), "sys_fs: the title's own file is written");
    printf(fails ? "\n%d check(s) FAILED\n" : "\nall checks passed\n", fails);
    return fails ? 1 : 0;
}
