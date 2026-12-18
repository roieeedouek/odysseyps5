#!/usr/bin/env python3
"""Build cache/shaders.pack for the PS5 port, offline, on a Linux PC.

The PS5 has no shader compiler: runtime/nvn/vulkan/shaders.c is read-only there and every SPIR-V module the game asks
for must already be in cache/shaders.pack (key = stage + GLSL hash, zstd-packed, 'SPK1' records). This script

  1. builds the host tool ps5/offline_shader_packer.c (with runtime/nvn/maxwell/translate.c, romfs_read.c, smaa_data.c),
  2. writes the GLSL that sits in C string literals in the sources (gtao, ASTC decode, gfast merge) as .glsl files,
  3. runs the tool: it translates every Maxwell program of <game>/extracted/romfs.bin and extracted/exefs/* with the
     PS5's guest-heap address, compiles each unique GLSL with glslangValidator (Vulkan 1.3), post-processes the SPIR-V
     as the game does and packs it.

Usage:
  python3 ps5/build_shader_pack.py                      # <game>/cache/shaders.pack, game dir ~/smo
  python3 ps5/build_shader_pack.py --game-dir D         # D/extracted/{romfs.bin,exefs}, writes D/cache/shaders.pack
  python3 ps5/build_shader_pack.py --missed D/cache/missed_shaders --append
                                                        # add what a PS5 run logged as missing (shader_missing)
  python3 ps5/build_shader_pack.py --limit 200 --out /tmp/test.pack     # a quick test
  python3 ps5/build_shader_pack.py --verify D/cache/shaders.pack        # check a pack as the game reads it
  python3 ps5/build_shader_pack.py --write-index D/cache/shaders.pack   # (re)write D/cache/shaders.pack.idx only
A pack run also writes <pack>.idx (header + one 24-byte entry per record): the console reads it in one go at boot instead of
seeking through the whole pack. Copy it to the PS5 next to shaders.pack; a stale one (pack size differs) is ignored.

Needs: a C compiler (clang/gcc), glslangValidator, zstd (libzstd + zstd.h: the distro's, Homebrew's, or --zstd-src
<dir> with the zstd source tree's lib/ folder - e.g. third_party/zstd).
"""
import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
RT = os.path.join(ROOT, "runtime")

# C string literals holding GLSL: (file, variable, stage, output name)
LITERALS = [
    ("runtime/nvn/vulkan/gtao.c", "gtao_cs", "comp", "gtao_cs"),
    ("runtime/nvn/vulkan/gtao.c", "apply_vs", "vert", "gtao_apply_vs"),
    ("runtime/nvn/vulkan/gtao.c", "apply_fs", "frag", "gtao_apply_fs"),
    ("runtime/nvn/vulkan/astc_gpu.c", "astc_glsl", "comp", "astc_decode"),
    ("runtime/nvn/vulkan/exec.c", "src", "comp", "gfast_merge"),  # (the one in the ODYSSEY_GFAST_MERGE block)
]

ESC = {"n": "\n", "t": "\t", "r": "\r", "\\": "\\", '"': '"', "'": "'", "0": "\0", "a": "\a", "b": "\b", "f": "\f", "v": "\v"}


def log(*a):
    print("[shader-pack]", *a, flush=True)


def strip_comments_between(text, i):
    """skip whitespace and comments from i"""
    n = len(text)
    while i < n:
        if text[i].isspace():
            i += 1
        elif text.startswith("//", i):
            i = text.find("\n", i)
            i = n if i < 0 else i
        elif text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = n if j < 0 else j + 2
        else:
            break
    return i


def c_literals(text, var, near=None):
    """The adjacent string literals after `var[] =` / `var =` as one decoded string (or None)."""
    pat = re.compile(r"\b(?:static\s+)?const\s+char\s*(?:\*\s*const\s*|\*\s*)?" + re.escape(var) + r"\s*(?:\[\s*\])?\s*=\s*")
    ms = list(pat.finditer(text))
    if near:  # the declaration after the marker text
        at = text.find(near)
        ms = [m for m in ms if m.start() >= at] if at >= 0 else ms
    if not ms:
        return None
    i = ms[0].end()
    out = []
    while True:
        i = strip_comments_between(text, i)
        if i >= len(text) or text[i] != '"':
            break
        i += 1
        while text[i] != '"':
            c = text[i]
            if c == "\\":
                i += 1
                e = text[i]
                if e == "x":
                    j = i + 1
                    while j < len(text) and text[j] in "0123456789abcdefABCDEF":
                        j += 1
                    out.append(chr(int(text[i + 1:j], 16)))
                    i = j - 1
                elif e in "01234567" and e != "0" or (e == "0" and text[i + 1] in "01234567"):
                    j = i
                    while j < len(text) and j < i + 3 and text[j] in "01234567":
                        j += 1
                    out.append(chr(int(text[i:j], 8)))
                    i = j - 1
                else:
                    out.append(ESC.get(e, e))
            else:
                out.append(c)
            i += 1
        i += 1
    return "".join(out)


def extract_literals(dest):
    os.makedirs(dest, exist_ok=True)
    n = 0
    for f, var, stage, name in LITERALS:
        text = open(os.path.join(ROOT, f), encoding="utf-8", errors="replace").read()
        near = "ODYSSEY_GFAST_MERGE" if name == "gfast_merge" else None
        src = c_literals(text, var, near)
        if not src or "#version" not in src:
            log(f"WARNING: could not extract {var} from {f} (GLSL literal not found); it is not packed")
            continue
        with open(os.path.join(dest, f"{name}.{stage}.glsl"), "w") as o:
            o.write(src)
        n += 1
    log(f"{n} built-in GLSL literals extracted")


def smaa_inc(dest):
    """third_party/smaa/SMAA.hlsl as a C string include (Makefile: smaa_hlsl.inc)"""
    src = open(os.path.join(ROOT, "third_party/smaa/SMAA.hlsl"), "rb").read().replace(b"\r", b"")
    src = bytes(b if b < 128 else ord("?") for b in src)
    lines = src.split(b"\n")
    if lines and lines[-1] == b"":
        lines.pop()
    os.makedirs(dest, exist_ok=True)
    with open(os.path.join(dest, "smaa_hlsl.inc"), "wb") as o:
        for ln in lines:
            o.write(b'"' + ln.replace(b"\\", b"\\\\").replace(b'"', b'\\"') + b'\\n"\n')


def have_zstd(cc, flags):
    with tempfile.TemporaryDirectory() as t:
        c = os.path.join(t, "z.c")
        open(c, "w").write("#include <zstd.h>\nint main(void){return (int)ZSTD_versionNumber();}\n")
        r = subprocess.run([cc, c, "-o", os.path.join(t, "z")] + flags + ["-lzstd"], capture_output=True)
        return r.returncode == 0


def zstd_flags(cc, zstd_src, builddir):
    """compile/link flags for zstd: the system's, Homebrew's, or built from a source tree"""
    if zstd_src is None and have_zstd(cc, []):
        return [], ["-lzstd"]
    for pre in ("/home/linuxbrew/.linuxbrew", os.path.expanduser("~/.linuxbrew"), "/opt/homebrew", "/usr/local"):
        if os.path.exists(os.path.join(pre, "include/zstd.h")):
            lib = os.path.join(pre, "lib/libzstd.a")
            if os.path.exists(lib) and zstd_src is None:
                return ["-I" + os.path.join(pre, "include")], [lib]
    if zstd_src:
        lib = os.path.join(zstd_src, "lib") if os.path.isdir(os.path.join(zstd_src, "lib")) else zstd_src
        if not os.path.isdir(os.path.join(lib, "compress")):
            sys.exit(f"{lib} has no compress/ folder: the packer compresses, it needs the whole zstd lib/ tree")
        srcs = []
        for sub in ("common", "compress", "decompress"):
            d = os.path.join(lib, sub)
            srcs += [os.path.join(d, f) for f in sorted(os.listdir(d)) if f.endswith(".c")]
        objs = []
        os.makedirs(os.path.join(builddir, "zstd"), exist_ok=True)
        for s in srcs:
            o = os.path.join(builddir, "zstd", os.path.basename(s) + ".o")
            if not os.path.exists(o):
                subprocess.run([cc, "-O2", "-DZSTD_DISABLE_ASM=1", "-I" + lib, "-I" + os.path.join(lib, "common"), "-c", s, "-o", o], check=True)
            objs.append(o)
        return ["-I" + lib], objs
    sys.exit("no zstd found: install libzstd-dev (zstd.h + libzstd), or pass --zstd-src <zstd source tree>")


def build_tool(args, builddir):
    cc = args.cc or shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
    if not cc:
        sys.exit("no C compiler found")
    inc = os.path.join(builddir, "inc")
    smaa_inc(inc)
    zc, zl = zstd_flags(cc, args.zstd_src, builddir)
    exe = os.path.join(builddir, "offline_shader_packer")
    srcs = [os.path.join(ROOT, p) for p in ("ps5/offline_shader_packer.c", "runtime/nvn/maxwell/translate.c",
                                             "runtime/romfs_read.c", "runtime/nvn/smaa_data.c")]
    deps = srcs + [os.path.join(RT, "nvn/vulkan", h) for h in ("spv_post.h", "builtin_glsl.h")] + [os.path.join(RT, "nvn/maxwell/shader.h")]
    if os.path.exists(exe) and all(os.path.getmtime(exe) >= os.path.getmtime(d) for d in deps) and not args.rebuild:
        return exe
    cmd = [cc, "-O2", "-pthread", "-Wno-unused-function", "-I" + RT, "-I" + inc, "-I" + os.path.join(ROOT, "third_party/smaa/Textures")]
    cmd += zc + srcs + zl + ["-lm", "-o", exe]
    log("building the packer:", " ".join(os.path.basename(c) if c.startswith("/") else c for c in cmd[:3]), "...")
    subprocess.run(cmd, check=True)
    return exe


def write_index(pack):
    """<pack>.idx for shaders.c pk_load_idx: PackIdxHdr {u32 'SPKI', u32 count, u64 pack_size} + count x PackEnt {u64 key, u64 off,
    u32 packed, u32 words}. Walks the 'SPK1' records exactly as pk_scan does (a damaged/partial tail ends the walk)."""
    size = os.path.getsize(pack)
    ents = []
    off = 0
    with open(pack, "rb") as f:
        while off + 24 <= size:
            hdr = f.read(24)
            if len(hdr) < 24:
                break
            magic, words, key, packed, _check = struct.unpack("<IIQII", hdr)
            if magic != 0x314B5053 or not packed or not words or off + 24 + packed > size:
                break
            ents.append((key, off + 24, packed, words))
            off += 24 + packed
            f.seek(off)
    if off != size:
        log(f"WARNING: {pack}: records end at {off}, file is {size} bytes (partial tail); no index written")
        return False
    if not 0 < len(ents) < 4000000:
        log(f"{pack}: {len(ents)} records, no index written")
        return False
    idx = pack + ".idx"
    tmp = idx + ".tmp"
    with open(tmp, "wb") as o:
        o.write(struct.pack("<IIQ", 0x494B5053, len(ents), size))
        o.write(b"".join(struct.pack("<QQII", *e) for e in ents))
    os.replace(tmp, idx)
    log(f"wrote {idx}: {len(ents)} records, {os.path.getsize(idx)} bytes (pack {size} bytes)")
    return True


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--game-dir", default=os.environ.get("ODYSSEY_GAME_DIR", os.path.expanduser("~/smo")),
                    help="folder with extracted/romfs.bin, extracted/exefs/ (and cache/)")
    ap.add_argument("--romfs")
    ap.add_argument("--exefs")
    ap.add_argument("--out", help="the pack to write (default <game-dir>/cache/shaders.pack)")
    ap.add_argument("--append", action="store_true", help="add to --out instead of replacing it")
    ap.add_argument("--missed", action="append", default=[], help="a folder of GLSL the PS5 logged as missing (cache/missed_shaders)")
    ap.add_argument("--glsl-dir", action="append", default=[], help="more folders of *.glsl to pack")
    ap.add_argument("--jobs", type=int, default=0)
    ap.add_argument("--level", type=int, default=15, help="zstd level (the game's own writes use 3; decode speed is the same)")
    ap.add_argument("--limit", type=int, default=0, help="only the first N game programs (a test)")
    ap.add_argument("--vk12", action="store_true")
    ap.add_argument("--no-scan", action="store_true", help="skip the game files: built-in + --missed/--glsl-dir only")
    ap.add_argument("--glslang", default=shutil.which("glslangValidator") or "glslangValidator")
    ap.add_argument("--cc")
    ap.add_argument("--zstd-src", help="zstd source tree (its lib/ is built here when the system has no libzstd)")
    ap.add_argument("--build-dir", default=os.path.join(ROOT, "build", "shader_packer"))
    ap.add_argument("--rebuild", action="store_true")
    ap.add_argument("--verify", metavar="PACK", help="check a pack as the game reads it, and exit")
    ap.add_argument("--write-index", metavar="PACK", help="(re)write PACK.idx, the console's fast start-up index, and exit")
    ap.add_argument("--heap-base", help="guest heap base the GLSL embeds (hex; default the PS5's HEAP_BASE 0x1240000000)")
    ap.add_argument("--smem", help="compute shared-memory limits, bytes, comma separated (default 32768,65536)")
    ap.add_argument("--data-dir", default=os.path.join(ROOT, "data"), help="shader-variants.bin / shader-fills.bin")
    ap.add_argument("extra", nargs="*", help="more options for the packer itself")
    args = ap.parse_args()

    if args.write_index:
        sys.exit(0 if write_index(args.write_index) else 1)
    os.makedirs(args.build_dir, exist_ok=True)
    exe = build_tool(args, args.build_dir)
    if args.verify:
        sys.exit(subprocess.run([exe, "--verify", args.verify]).returncode)

    game = os.path.abspath(os.path.expanduser(args.game_dir))
    out = args.out or os.path.join(game, "cache", "shaders.pack")
    cmd = [exe, "--romfs", args.romfs or os.path.join(game, "extracted", "romfs.bin"),
           "--exefs", args.exefs or os.path.join(game, "extracted", "exefs"), "--out", out,
           "--variants", os.path.join(args.data_dir, "shader-variants.bin"), "--fills", os.path.join(args.data_dir, "shader-fills.bin"),
           "--glslang", args.glslang, "--level", str(args.level)]
    if args.jobs:
        cmd += ["--jobs", str(args.jobs)]
    if args.limit:
        cmd += ["--limit", str(args.limit)]
    if args.vk12:
        cmd += ["--vk12"]
    if args.append:
        cmd += ["--append"]
    if args.no_scan:
        cmd += ["--no-scan"]
    if args.heap_base:
        cmd += ["--heap-base", args.heap_base]
    if args.smem:
        cmd += ["--smem", args.smem]
    lit = os.path.join(args.build_dir, "literals")
    shutil.rmtree(lit, ignore_errors=True)
    extract_literals(lit)
    for d in [lit] + args.glsl_dir + args.missed:
        if os.path.isdir(d):
            cmd += ["--glsl-dir", d]
        else:
            log(f"note: {d} does not exist, skipped")
    cmd += args.extra
    log("running:", " ".join(cmd))
    t0 = time.time()
    r = subprocess.run(cmd)
    log(f"packer exited {r.returncode} after {time.time() - t0:.0f} s")
    if r.returncode in (0, 3) and os.path.exists(out):
        v = subprocess.run([exe, "--verify", out])
        log(f"verify: {'ok' if v.returncode == 0 else 'DAMAGED RECORDS'}; {out} is {os.path.getsize(out) / 1e6:.1f} MB")
        if v.returncode == 0:
            write_index(out)
        sys.exit(v.returncode or r.returncode)
    sys.exit(r.returncode)


if __name__ == "__main__":
    main()
