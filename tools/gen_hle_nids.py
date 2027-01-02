#!/usr/bin/env python3
"""
Generate the HLE NID -> handler registration unit from the /* NID: 0x.. */
annotations in the HLE library sources.

For each annotated function it emits a `ps3_hle_register(nid, "name", name)`
call inside `ppu_hle_register_all()` (the strong override of the weak default
in ppu_hle.cpp). The matching library headers are #included so the symbols are
declared.

Usage:
    python gen_hle_nids.py --out gen/ppu_hle_nids.cpp cellGcmSys [cellSysutil ...]
    (lib names resolve to libs/**/<name>.c and the sibling <name>.h)
"""
import argparse
import glob
import os
import sys
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from nid_database import compute_nid

# Non-static, top-level definitions of exported-looking functions. The NID is
# COMPUTED from the name (the firmware-correct algorithm in nid_database.py),
# not read from a /* NID */ comment -- computation matches the real imports far
# better and needs no manual annotation.
_DEF = r"^(?!static)([A-Za-z_][\w \t\*]*?)\b(%s)\s*\(([^;]*?)\)\s*\{"
DEF_RE = re.compile(_DEF % r"_?(?:cell|sys|sce|_sys)\w+", re.M)
# cellL10n exports its converters without a prefix. Not l10n_convert and
# l10n_convert_str: ours take other arguments than the console's.
_L10N = r"(?:UTF8|UTF16|UTF32|UCS2|SJIS)s?"
L10N_RE = re.compile(_DEF % f"{_L10N}to{_L10N}", re.M)


def _parse_fp_signature(ret_raw, params_raw):
    """Return (ret_kind, param_kinds) if the signature has any by-value float or
    double parameter (up to PPC64 ELFv1 register slots r3..r10 / f1..f13), else None."""
    params_clean = re.sub(r"/\*.*?\*/", "", params_raw, flags=re.S)
    params_clean = re.sub(r"//[^\n]*", "", params_clean).strip()
    if not params_clean or params_clean == "void":
        return None
    kinds = []
    has_fp = False
    gpr_idx = 3
    fpr_idx = 1
    for part in params_clean.split(","):
        p = " ".join(part.split())
        if not p or p == "...":
            return None
        # Strip trailing parameter name if present; pointers keep '*'
        if "*" in p:
            kind = "ptr"
            gpr_idx += 1
        elif re.match(r"^(?:const\s+)?float(?:\s+\w+)?$", p):
            kind = "float"
            has_fp = True
            gpr_idx += 1
            fpr_idx += 1
        elif re.match(r"^(?:const\s+)?double(?:\s+\w+)?$", p):
            kind = "double"
            has_fp = True
            gpr_idx += 1
            fpr_idx += 1
        elif re.match(r"^(?:const\s+)?(?:u64|s64|uint64_t|int64_t|size_t|unsigned\s+long\s+long|long\s+long)\b", p):
            kind = "u64"
            gpr_idx += 1
        else:
            kind = "u32"
            gpr_idx += 1
        kinds.append(kind)
    if not has_fp or gpr_idx > 11 or fpr_idx > 14:
        return None
    ret = " ".join(re.sub(r"/\*.*?\*/", "", ret_raw, flags=re.S).split())
    if "*" in ret:
        ret_kind = "ptr"
    elif ret == "void":
        ret_kind = "void"
    elif ret in ("float", "double"):
        ret_kind = ret
    elif ret in ("u64", "s64", "uint64_t", "int64_t", "size_t"):
        ret_kind = "u64"
    else:
        ret_kind = "s32"
    return (ret_kind, kinds)


def scan_with_sigs(c_path):
    txt = open(c_path, encoding="latin1").read()
    out = []
    is_l10n = os.path.basename(c_path) == "cellL10n.c"
    for m in (L10N_RE if is_l10n else DEF_RE).finditer(txt):
        ret_raw, name, params_raw = m.group(1), m.group(2), m.group(3)
        fp_sig = _parse_fp_signature(ret_raw, params_raw)
        out.append((compute_nid(name), name, fp_sig))
    return out


def scan(c_path):
    return [(nid, name) for nid, name, _ in scan_with_sigs(c_path)]


def discover_all():
    """Every PRX-style HLE module compiled into the runtime lib.

    The registration table must cover EVERY library the runtime implements:
    an unregistered import silently fakes CELL_OK (see the note below), and a
    hand-passed module list is the single point where a whole library gets
    dropped by accident -- exactly what happened when gen/ppu_hle_nids.cpp was
    regenerated with only cellFs/cellGcmSys/cellSysmodule and LBP then called
    cellSysutilCheckCallback unregistered, faked it, and diverged at boot. So
    `--all` is the canonical invocation; discover the same dirs CMakeLists.txt
    globs into ps3recomp_runtime, and take the cell*/sce*/sys* file names."""
    dirs = ["system", "filesystem", "input", "audio", "video", "network",
            "spurs", "sync", "codec", "font", "misc", "hardware"]
    names = set()
    for d in dirs:
        for p in glob.glob(os.path.join(ROOT, "libs", d, "*.c")):
            n = os.path.splitext(os.path.basename(p))[0]
            if re.match(r"^(cell|sce|sys)", n) and not re.match(r"^(test_|validate_)", n):
                names.add(n)
    return sorted(names)


_C_TYPE = {
    "ptr": "void*",
    "u32": "uint32_t",
    "s32": "int32_t",
    "u64": "uint64_t",
    "float": "float",
    "double": "double",
    "void": "void",
}


def _emit_fp_wrapper(name, fp_sig):
    ret_kind, kinds = fp_sig
    ret_c = _C_TYPE[ret_kind]
    args = []
    gpr_idx = 3
    fpr_idx = 1
    for kind in kinds:
        if kind == "float":
            args.append(f"(float)ctx->fpr[{fpr_idx}]")
            fpr_idx += 1
            gpr_idx += 1  # PPC64 ELFv1: FP args consume a GPR parameter slot
        elif kind == "double":
            args.append(f"(double)ctx->fpr[{fpr_idx}]")
            fpr_idx += 1
            gpr_idx += 1
        elif kind == "ptr":
            args.append(f"(void*)(uintptr_t)ctx->gpr[{gpr_idx}]")
            gpr_idx += 1
        elif kind == "u64":
            args.append(f"ctx->gpr[{gpr_idx}]")
            gpr_idx += 1
        else:
            args.append(f"(uint32_t)ctx->gpr[{gpr_idx}]")
            gpr_idx += 1
    call = f"{name}({', '.join(args)})"
    if ret_kind == "void":
        body = f"    {call};\n"
    elif ret_kind in ("float", "double"):
        body = f"    ctx->fpr[1] = (double){call};\n"
    elif ret_kind == "ptr":
        body = f"    ctx->gpr[3] = (uint64_t)(uintptr_t){call};\n"
    elif ret_kind == "u64":
        body = f"    ctx->gpr[3] = {call};\n"
    else:
        body = f"    ctx->gpr[3] = (uint64_t)(int64_t){call};\n"
    return f"static void _hle_fp_{name}(ppu_context* ctx) {{\n{body}}}\n"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("libs", nargs="*",
                    help="Module (file) names to register; omit with --all.")
    ap.add_argument("--all", action="store_true",
                    help="Register EVERY PRX module compiled into the runtime "
                         "(the canonical invocation -- can't silently drop a "
                         "library the way a hand-typed list can).")
    ap.add_argument("--out", default="ppu_hle_nids.cpp")
    args = ap.parse_args()

    if args.all:
        args.libs = discover_all() + list(args.libs)
    if not args.libs:
        ap.error("no modules given; pass module names or --all")

    regs, seen, nlibs, missing = [], set(), 0, []
    for lib in args.libs:
        cs = glob.glob(os.path.join(ROOT, "libs", "**", lib + ".c"), recursive=True)
        if not cs:
            missing.append(lib); continue
        nlibs += 1
        for nid, name, fp_sig in scan_with_sigs(cs[0]):
            if nid in seen:
                continue
            seen.add(nid)
            regs.append((nid, name, fp_sig))

    # A name that resolves to no .c file used to print a warning and carry on.
    # That is the worst possible outcome: every NID in that module stays
    # unregistered, so the dispatcher's unresolved path answers CELL_OK with
    # untouched out-params and the title runs on fabricated success. It is also
    # silent -- the warning scrolls past in the build noise. The trap is that
    # these are PRX names, while the files are named after the LIBRARY:
    # `sys_io` is cellMouse.c + cellKb.c, `sys_fs` is cellFs.c, and so on. LBP
    # shipped six such names (sys_io, sys_fs, sys_net, sceNp2,
    # cellSysutilAvconfExt, cellDiscGame) and silently faked all of them --
    # cellMouseInit/cellMouseGetInfo/cellKbInit were fully implemented and never
    # registered. Fail loudly instead, and suggest the file that probably meant.
    if missing:
        have = sorted(os.path.splitext(os.path.basename(p))[0]
                      for p in glob.glob(os.path.join(ROOT, "libs", "**", "*.c"),
                                         recursive=True))
        print("error: these module names match no libs/**/<name>.c, so every NID "
              "they export would go unregistered and silently fake CELL_OK:",
              file=sys.stderr)
        for lib in missing:
            near = [h for h in have if lib.lower() in h.lower()
                    or h.lower() in lib.lower()]
            hint = f"  did you mean: {', '.join(near)}" if near else \
                   "  no similar file -- implement it or drop it from the list"
            print(f"  {lib}.c NOT FOUND\n{hint}", file=sys.stderr)
        sys.exit(1)

    has_savedata = any(name == 'cellSaveDataListAutoLoad' for _, name, _ in regs)
    has_fp = any(fp_sig is not None for _, _, fp_sig in regs)

    os.makedirs(os.path.dirname(os.path.abspath(args.out)), exist_ok=True)
    with open(args.out, "w") as f:
        f.write("/* Auto-generated by gen_hle_nids.py -- do not edit. */\n")
        if has_fp:
            f.write('#include <stdint.h>\n')
            f.write('#include "ppu_context.h"\n')
        f.write('extern "C" void ps3_hle_register(unsigned int nid, const char* name, void* handler);\n')
        if has_fp or has_savedata:
            if not has_fp:
                f.write('struct ppu_context;\n')
            f.write('extern "C" void ps3_hle_register_ctx(unsigned, const char*, void (*)(ppu_context*));\n')
        # Forward-declare every handler ourselves (extern "C", all libs/*.c are C)
        # instead of #including module headers: some functions are defined in the
        # .c but not declared in the .h, and we only need the address for the
        # registration table. This keeps the unit self-contained.
        f.write("extern \"C\" {\n")
        for _nid, name, fp_sig in regs:
            if fp_sig is not None:
                ret_kind, kinds = fp_sig
                plist = ", ".join(_C_TYPE[k] for k in kinds)
                f.write(f"    {_C_TYPE[ret_kind]} {name}({plist});\n")
            else:
                f.write(f"    void {name}(void);\n")
        if has_savedata:
            f.write("    void ps3_savedata_list_auto_load(ppu_context*);\n")
        f.write("}\n")
        for _nid, name, fp_sig in regs:
            if fp_sig is not None:
                f.write(_emit_fp_wrapper(name, fp_sig))
        f.write('extern "C" void ppu_hle_register_all(void) {\n')
        for nid, name, fp_sig in regs:
            if fp_sig is not None:
                f.write(f'    ps3_hle_register_ctx(0x{nid:08X}u, "{name}", _hle_fp_{name});\n')
            else:
                f.write(f'    ps3_hle_register(0x{nid:08X}u, "{name}", (void*){name});\n')
        if has_savedata:
            f.write('    ps3_hle_register_ctx(0x21425307u, "cellSaveDataListAutoLoad", ps3_savedata_list_auto_load);\n')
        f.write("}\n")
    print(f"wrote {args.out}: {len(regs)} NID handlers from {nlibs} module(s)")


if __name__ == "__main__":
    main()
