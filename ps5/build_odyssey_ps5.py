#!/usr/bin/env python3
"""OdysseyPS5 — Lift, cross-compile, link, sign, and package Super Mario Odyssey (v1.0.0) for PS5."""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import threading
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KIT_ROOT = Path(os.environ.get("PS5_KIT_ROOT", str(Path.home() / "ps5-kit"))).resolve()
KIT_DIR = KIT_ROOT / "kit"
TOOLS_BIN = KIT_ROOT / "tools" / "bin"
CLANG = TOOLS_BIN / "clang"
LLD = TOOLS_BIN / "ld.lld"
LLVM_NM = TOOLS_BIN / "llvm-nm"
PS5_NATIVE_TOOL = TOOLS_BIN / "ps5-native-tool"

# Shared Vulkan / VMA / FFmpeg / Zstd headers (reuse wondersps5's downloaded header cache or local ps5/headers)
WONDERS_HEADERS = Path("/home/roydouek/.t3/projects/wondersps5/build/ps5-headers")
HEADERS_ROOT = Path(os.environ.get("PS5_HEADERS_ROOT", str(WONDERS_HEADERS if WONDERS_HEADERS.is_dir() else ROOT / "build" / "ps5-headers")))
VK_INC = HEADERS_ROOT / "cpm" / "vulkanheaders" / "v1.4.345" / "include"
SPIRV_INC = HEADERS_ROOT / "cpm" / "spirv-headers" / "vulkan-sdk-1.4.341.0" / "include"
VMA_INC = HEADERS_ROOT / "cpm" / "vulkanmemoryallocator" / "v3.3.0" / "include"
FFMPEG_PS5_DIR = ROOT / "build" / "ps5" / "ffmpeg" / "install"
FFMPEG_INC = FFMPEG_PS5_DIR / "include" if (FFMPEG_PS5_DIR / "include" / "libavformat").is_dir() else HEADERS_ROOT / "ffmpeg" / "include"
ZSTD_INC = Path("/home/roydouek/.t3/projects/wondersps5/third_party/zstd/lib")

TITLE_ID = "PPSA99202"
CONCEPT_ID = "99202"
CONTENT_ID = "UP9000-PPSA99202_00-ODYSSEYPS5RECOMP"
TITLE_NAME = "Super Mario Odyssey PS5"

# PS5 64 GiB guest window bases (clear of RADV [8,12) GiB and [256,512) GiB, and PS5 heap [128,144) GiB)
PS5_MAIN_BASE = "0x1000000000"
PS5_SUBSDK0_BASE = "0x1003000000"
PS5_SDK_BASE = "0x1004000000"

MODELS = {
    "base": {
        "name": "PS5 / PS5 Slim",
        "attribute3": 0x140040,  # 120 Hz + VRR capable
        "env": {
            "ODYSSEY_DATA_ROOT": "/data/odyssey-ps5",
            "ODYSSEY_PS5_DISPLAY": "3840x2160",
            "ODYSSEY_PS5_RES": "2160",
            "ODYSSEY_PS5_HZ": "60",
            "ODYSSEY_NATIVE_120": "0",
            "ODYSSEY_NO_PBIN": "1",
            "MESA_SHADER_CACHE_DIR": "/data/odyssey-ps5/cache/mesa-cache",
            "MESA_SHADER_CACHE_MAX_SIZE": "2G",
        },
    },
    "pro": {
        "name": "PS5 Pro",
        "attribute3": 0x8540040,
        "env": {
            "ODYSSEY_DATA_ROOT": "/data/odyssey-ps5",
            "ODYSSEY_PS5_DISPLAY": "3840x2160",
            "ODYSSEY_PS5_HZ": "120",
            "ODYSSEY_NATIVE_120": "1",
            "ODYSSEY_NO_PBIN": "1",
            "MESA_SHADER_CACHE_DIR": "/data/odyssey-ps5/cache/mesa-cache",
            "MESA_SHADER_CACHE_MAX_SIZE": "4G",
        },
    },
}

# Hot runtime translation units compiled at -O3 for Zen 2 120 Hz headroom
RT_HOT_O3 = frozenset({
    "exec.c",
    "textures.c",
    "device.c",
    "shaders.c",
    "astc_gpu.c",
    "cmdbuf.c",
    "objects.c",
    "rqueue.c",
    "tegra.c",
    "translate.c",
    "dispatch.c",
    "kernel.c",
    "odyssey_120.c",
    "audio.c",
    "sdl3_ps5.c",
    "ps5.c",
})

# Desktop-only runtime C sources excluded on PS5
RT_SKIP = frozenset({
    "switch2.c",
    "switch2_win.c",
    "xinput_fallback.c",
    "discord.c",
    "updater.c",
    "smoo_install.c",
    "ptbr_install.c",
    "gamebuild.c",
})

HLE_SKIP = frozenset({
    "dsu.c",
    "manual_http.c",
    "dualsense_haptics.c",
})

# Lifted chunks never compiled above -O0 (LLVM does not finish them otherwise).
GAME_O0 = frozenset({"main_122.c"})
# --game-opt -O2 / hot-O2 (hot-O2: only chunks defining a function of runtime/hle/hot_functions.txt, the rest -O1):
# these two stay -O1 either way - the long tail of the game stage (2026-12-18, this machine, 8 parallel: main_136
# 97 s at -O1 / 344 s at -O2, main_104 94 s / 242 s and 880 MB; all 216 other hot chunks -O2 cleanly, each under 30 s).
GAME_O2_SLOW = frozenset({"main_136.c", "main_104.c"})
HOT_FUNCS = ROOT / "runtime" / "hle" / "hot_functions.txt"
SWITCH_BASE, PS5_BASE = 0x7000000000, 0x1000000000  # (hot_functions.txt holds Switch addresses: rebased per module)


def hot_game_chunks(gen_dir: Path, mods: list[str]) -> set[Path]:
    """Lifted .c files that define at least one hot function (any game build listed for the module)."""
    hot: dict[str, set[str]] = {}
    mod = None
    for line in HOT_FUNCS.read_text(encoding="utf-8").splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[0] == "#" and parts[1] in ("main", "sdk", "subsdk0"):
            mod = parts[1]
            hot.setdefault(mod, set())
        elif mod and parts and not line.startswith("#"):
            hot[mod].add(f"void f_{int(parts[0], 16) - SWITCH_BASE + PS5_BASE:x}(Cpu * __restrict__ c) {{")
    out: set[Path] = set()
    for m in mods:
        names = hot.get(m, set())
        for src in (gen_dir / m).glob("*.c"):
            with src.open(encoding="utf-8", errors="replace") as f:
                if any(line.rstrip() in names for line in f if line.startswith("void f_")):
                    out.add(src)
    return out


VK_SKIP = frozenset({
    "dlss_probe.c",
    "xess_sdk.c",
    "fsr3_sdk.c",
    "sl_glue.cpp",
})


def load_kit() -> dict:
    p = KIT_DIR / "kit.json"
    if not p.is_file():
        raise SystemExit(f"Missing ps5-kit kit.json at {p}")
    return json.loads(p.read_text(encoding="utf-8"))


def expand_kit(items: list[str], extra: dict[str, str] | None = None) -> list[str]:
    vals = {"kit": str(KIT_DIR)}
    if extra:
        vals.update(extra)
    out = []
    for item in items:
        s = item
        for k, v in vals.items():
            s = s.replace("{" + k + "}", v)
        out.append(s)
    return out


def compute_prep_id() -> str:
    h = hashlib.sha256()
    for rel in (
        "runtime/nvn/maxwell/translate.c",
        "runtime/nvn/maxwell/shader.h",
        "runtime/nvn/vulkan/shaders.c",
        "runtime/nvn/vulkan/known_programs.txt",
    ):
        p = ROOT / rel
        if p.is_file():
            h.update(p.read_bytes().replace(b"\r", b""))
    return h.hexdigest()[:12]


def compute_hle_funcs_hash() -> str:
    py = sys.executable
    out = subprocess.check_output([py, str(ROOT / "tools" / "hle_funcs.py"), "--hash", str(ROOT / "runtime")], text=True).strip()
    return out or "0000000000000000"


def ensure_smaa_inc(inc_dir: Path) -> Path:
    out = inc_dir / "smaa_hlsl.inc"
    src = ROOT / "third_party" / "smaa" / "SMAA.hlsl"
    if out.is_file() and out.stat().st_mtime >= src.stat().st_mtime:
        return out
    inc_dir.mkdir(parents=True, exist_ok=True)
    raw = src.read_bytes().replace(b"\r", b"")
    text = "".join(chr(b) if b < 128 else "?" for b in raw)
    parts = text.split("\n")
    if parts and parts[-1] == "":
        parts.pop()
    lines = []
    for line in parts:
        esc = line.replace("\\", "\\\\").replace('"', '\\"')
        lines.append(f'"{esc}\\n"\n')
    out.write_text("".join(lines), encoding="utf-8")
    return out


def compile_one(args: tuple[list[str], Path, Path, bool]) -> tuple[Path, int, str]:
    cmd, src, obj, force = args
    obj.parent.mkdir(parents=True, exist_ok=True)
    dep = obj.with_suffix(".d")
    # (a flags stamp: an object built with other flags - an -O level changed below - is rebuilt, not reused by mtime)
    stamp = obj.with_suffix(".flags")
    want = hashlib.sha1("\0".join(cmd).encode()).hexdigest()
    if not force and obj.is_file() and obj.stat().st_mtime >= src.stat().st_mtime:
        try:
            have = stamp.read_text(encoding="utf-8").strip()
        except OSError:
            have = ""
        if not have or have == want:  # (no stamp: built before stamps existed - kept, as before)
            return src, 0, ""
    full_cmd = cmd + ["-MMD", "-MF", str(dep), "-c", str(src), "-o", str(obj)]
    p = subprocess.run(full_cmd, capture_output=True, text=True)
    out = (p.stdout + p.stderr).strip()
    if p.returncode == 0:
        stamp.write_text(want + "\n", encoding="utf-8")
    return src, p.returncode, out


def run_compile_batch(label: str, jobs: list[tuple[list[str], Path, Path, bool]], max_workers: int) -> list[Path]:
    t0 = time.time()
    failed: list[tuple[Path, str]] = []
    objs = [j[2] for j in jobs]
    done = 0
    total = len(jobs)
    with concurrent.futures.ThreadPoolExecutor(max_workers=max_workers) as ex:
        futs = [ex.submit(compile_one, j) for j in jobs]
        for fut in concurrent.futures.as_completed(futs):
            src, rc, out = fut.result()
            done += 1
            if rc != 0:
                failed.append((src, out))
                rel = src.relative_to(ROOT) if src.is_relative_to(ROOT) else src
                print(f"[{label}] FAIL ({done}/{total}) {rel}:\n{out[:2500]}", flush=True)
            elif done % 20 == 0 or done == total:
                print(f"[{label}] {done}/{total} ({time.time() - t0:.1f}s)", flush=True)
    if failed:
        print(f"[{label}] {len(failed)}/{total} files FAILED.", flush=True)
        sys.exit(1)
    print(f"[{label}] ALL {total} files compiled cleanly in {time.time() - t0:.1f}s!", flush=True)
    return objs


def common_target_flags(kit_data: dict) -> list[str]:
    return expand_kit(kit_data["target_flags"]) + [
        "-march=znver2",
        "-ffp-contract=off",
        "-mcx16",
        "-fno-strict-aliasing",
        "-ffunction-sections",
        "-fdata-sections",
        "-D__PROSPERO__",
        "-D_GNU_SOURCE",
        "-D_DEFAULT_SOURCE",
        "-DNDEBUG",
        "-g0",
    ]


def stage_lift(exefs_dir: Path, gen_dir: Path, force: bool) -> None:
    venv_py = Path("/home/roydouek/.t3/projects/wondersps5/.venv/bin/python")
    py = str(venv_py if venv_py.is_file() else Path(sys.executable))
    mods = [
        ("sdk", exefs_dir / "sdk", PS5_SDK_BASE, True),
        ("main", exefs_dir / "main", PS5_MAIN_BASE, True),
        ("subsdk0", exefs_dir / "subsdk0", PS5_SUBSDK0_BASE, False),
    ]
    for name, nso_path, base, use_hle in mods:
        if not nso_path.is_file():
            if name == "subsdk0":
                continue
            raise SystemExit(f"Missing {nso_path}")
        out_mod = gen_dir / name
        if not force and (out_mod / f"{name}_table.c").is_file():
            print(f"[lift] {name} already lifted in {out_mod}", flush=True)
            continue
        cmd = [py, "-u", str(ROOT / "tools" / "gen.py"), name, str(nso_path), base, str(out_mod), "--simd", "c"]
        if use_hle:
            cmd += ["--hle", str(ROOT / "runtime" / "hle" / "hle_symbols.txt")]
        print(f"[lift] Lifting {name} at {base} ...", flush=True)
        subprocess.run(cmd, cwd=str(ROOT / "tools"), check=True)


def build_runtime(kit_data: dict, work_dir: Path, jobs: int, force: bool) -> list[Path]:
    tf = common_target_flags(kit_data)
    prep_id = compute_prep_id()
    hle_hash = compute_hle_funcs_hash()
    inc_dir = work_dir / "inc"
    ensure_smaa_inc(inc_dir)

    inc_flags = [
        "-I" + str(ROOT / "ps5" / "sdl3_ps5"),
        "-I" + str(ROOT / "runtime"),
        "-I" + str(ROOT / "runtime" / "nvn"),
        "-I" + str(ROOT / "third_party" / "imgui"),
        "-I" + str(ROOT / "third_party" / "imgui" / "backends"),
        "-I" + str(inc_dir),
        "-I" + str(ROOT / "third_party" / "smaa" / "Textures"),
        "-I" + str(ZSTD_INC),
        "-isystem", str(VK_INC),
        "-isystem", str(SPIRV_INC),
        "-isystem", str(VMA_INC),
        "-isystem", str(FFMPEG_INC),
    ]

    c_base = [
        str(CLANG),
        *tf,
        "-std=gnu11",
        "-O2",
        "-Wno-format",
        "-Wno-unused-function",
        "-Wno-deprecated-declarations",
        f'-DPREP_ID="{prep_id}"',
        f'-DTRANSLATOR_ID="{prep_id}"',
        '-DGAMELIB_ID="ps5static"',
        '-DGAMELIB_CFLAGS=""',
        '-DGAMELIB_SHARED=""',
        f"-DHLE_FUNCS_HASH=0x{hle_hash}ull",
        *inc_flags,
    ]
    cxx_base = [
        str(CLANG),
        "-x", "c++",
        *tf,
        "-std=c++17",
        "-O2",
        "-fexceptions",
        "-fcxx-exceptions",
        "-DIMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS=1",
        "-DIMGUI_DISABLE_WIN32_FUNCTIONS=1",
        "-Wno-format",
        "-Wno-unused-function",
        "-Wno-deprecated-declarations",
        *inc_flags,
    ]

    rt_dir = ROOT / "runtime"
    c_srcs: list[Path] = []
    c_srcs += sorted(p for p in rt_dir.glob("*.c") if p.name not in RT_SKIP)
    c_srcs += sorted(p for p in (rt_dir / "hle").glob("*.c") if p.name not in HLE_SKIP)
    c_srcs += sorted((rt_dir / "services").glob("*.c"))
    c_srcs += sorted((rt_dir / "nvn").glob("*.c"))
    c_srcs += sorted((rt_dir / "nvn" / "maxwell").glob("*.c"))
    c_srcs += sorted(p for p in (rt_dir / "nvn" / "vulkan").glob("*.c") if p.name not in VK_SKIP)
    c_srcs += [rt_dir / "platform" / "ps5.c"]
    c_srcs += sorted((ROOT / "ps5" / "sdl3_ps5").glob("*.c"))
    for extra_c in ("ps5_stubs.c", "ps5_vfs_cwd.c"):
        p = ROOT / "ps5" / extra_c
        if p.is_file():
            c_srcs.append(p)

    cxx_srcs: list[Path] = []
    cxx_srcs += sorted(p for p in (rt_dir / "nvn" / "vulkan").glob("*.cpp") if p.name not in VK_SKIP)
    cxx_srcs += sorted((rt_dir / "ui").glob("*.mm"))
    cxx_srcs += [
        ROOT / "third_party" / "imgui" / "imgui.cpp",
        ROOT / "third_party" / "imgui" / "imgui_draw.cpp",
        ROOT / "third_party" / "imgui" / "imgui_tables.cpp",
        ROOT / "third_party" / "imgui" / "imgui_widgets.cpp",
        ROOT / "third_party" / "imgui" / "backends" / "imgui_impl_vulkan.cpp",
        ROOT / "ps5" / "sdl3_ps5" / "imgui_impl_sdl3_ps5.cpp",
    ]

    obj_dir = work_dir / "obj" / "rt"
    c_o3 = [("-O3" if f == "-O2" else f) for f in c_base]
    tasks = []
    for src in c_srcs:
        rel = src.relative_to(ROOT).as_posix().replace("/", "_")[:-2]
        flags = c_o3 if src.name in RT_HOT_O3 else c_base
        tasks.append((flags, src, obj_dir / f"{rel}.o", force))
    for src in cxx_srcs:
        rel = src.relative_to(ROOT).as_posix().replace("/", "_")
        rel = rel.rsplit(".", 1)[0]
        tasks.append((cxx_base, src, obj_dir / f"{rel}.o", force))

    return run_compile_batch("runtime", tasks, jobs)


def available_mb() -> int:
    try:
        for line in open("/proc/meminfo", encoding="utf-8"):
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) // 1024
    except OSError:
        pass
    return 8192


def build_game(kit_data: dict, gen_dir: Path, work_dir: Path, jobs: int, force: bool, game_opt: str = "-O1") -> list[Path]:
    tf = common_target_flags(kit_data)
    gen_flags = [
        str(CLANG),
        *tf,
        "-O1",
        "-Wno-everything",
        "-I" + str(ROOT / "runtime"),
        "-I" + str(ROOT / "ps5" / "sdl3_ps5"),
        "-mllvm", "-rotation-max-header-size=0",
        "-mllvm", "-capture-tracking-max-uses-to-explore=5000",
    ]
    mods = [m for m in ("main", "subsdk0", "sdk") if (gen_dir / m).is_dir() and any((gen_dir / m).glob("*.c"))]
    if not mods:
        raise SystemExit(f"No lifted modules found in {gen_dir}. Run --stage lift first.")

    obj_dir = work_dir / "obj" / "game"
    o0_flags = [("-O0" if f == "-O1" else f) for f in gen_flags]
    o2_flags = [("-O2" if f == "-O1" else f) for f in gen_flags]
    hot = hot_game_chunks(gen_dir, mods) if game_opt == "hot-O2" else None
    tasks: list[tuple[list[str], Path, Path, bool]] = []
    n_o2 = 0
    for m in mods:
        for src in sorted((gen_dir / m).glob("*.c")):
            fl = gen_flags
            if src.name in GAME_O0:
                fl = o0_flags
            elif game_opt != "-O1" and src.name not in GAME_O2_SLOW and (hot is None or src in hot):
                fl = o2_flags
                n_o2 += 1
            tasks.append((fl, src, obj_dir / m / f"{src.stem}.o", force))
    print(f"[game] {game_opt}: {n_o2} chunks at -O2, the rest -O1 ({', '.join(sorted(GAME_O0))} -O0)", flush=True)

    # Static gamelib entry
    mod_macro = " ".join(f"X({m})" for m in mods)
    entry_flags = gen_flags + [
        '-DGAMELIB_ID="ps5static"',
        f"-DGAMELIB_MODULES={mod_macro}",
    ]
    tasks.append((entry_flags, ROOT / "tools" / "gamelib_entry.c", obj_dir / "gamelib_entry.o", force))

    # Compile heaviest files first to optimize tail latency
    tasks.sort(key=lambda t: -(t[1].stat().st_size if t[1].is_file() else 0))
    return run_compile_batch("game", tasks, jobs)


def write_rsp(path: Path, args: list[str]) -> str:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8") as f:
        for a in args:
            escaped = a.replace("\\", "/").replace('"', '\\"')
            f.write(f'"{escaped}"\n')
    return "@" + str(path)


def stage_link(kit_data: dict, work_dir: Path) -> Path:
    link_dir = work_dir / "link"
    link_dir.mkdir(parents=True, exist_ok=True)

    rt_objs = sorted((work_dir / "obj" / "rt").rglob("*.o"))
    game_objs = sorted((work_dir / "obj" / "game").rglob("*.o"))
    if not rt_objs or not game_objs:
        raise SystemExit(f"Missing objects: rt={len(rt_objs)}, game={len(game_objs)}")

    local_syms = list(kit_data.get("local_symbols", [
        "fnmatch", "isatty", "pthread_setname_np", "timegm", "syscall",
        "pipe2", "accept4", "posix_fadvise", "getpwuid", "umask",
    ])) + ["mkostemp", "dl_iterate_phdr"]
    local_map = link_dir / "local.map"
    local_map.write_text("{\n    local:\n        isatty;\n        opendir;\n        access;\n        __wrap_*;\n        odyssey_ps5_*;\n};\n", encoding="utf-8")

    elf = link_dir / "llvm-pie.elf"
    lk = kit_data["link"]
    stubs = [str(KIT_DIR / "lib" / "stubs" / n) for n in ("libSceAgc.so", "libSceAgcDriver.so")]
    sdk_lib = KIT_DIR / "sdk" / "target" / "lib"
    sdk_sos = sorted(str(p) for p in sdk_lib.glob("*.so"))
    if (FFMPEG_PS5_DIR / "lib" / "libavformat.a").is_file():
        static_libs = [
            str(FFMPEG_PS5_DIR / "lib" / "libavformat.a"),
            str(FFMPEG_PS5_DIR / "lib" / "libavcodec.a"),
            str(FFMPEG_PS5_DIR / "lib" / "libswscale.a"),
            str(FFMPEG_PS5_DIR / "lib" / "libavutil.a"),
            str(KIT_DIR / "lib" / "libzstd.a"),
        ]
    else:
        static_libs = [str(KIT_DIR / "lib" / n) for n in ("libavcodec.a", "libswscale.a", "libavutil.a", "libdav1d.a", "libzstd.a")]

    kit_link_flags = [
        f for f in expand_kit(lk["flags"])
        if f not in ("--defsym=opendir=ps5_opendir", "--defsym=access=ps5_access")
    ]
    vcwd_flags = [
        "--defsym=isatty=ps5_isatty",
        "--defsym=opendir=odyssey_ps5_opendir",
        "--defsym=access=odyssey_ps5_access",
        "--wrap=chdir",
        "--wrap=ps5_getcwd",
        "--wrap=open",
        "--wrap=fopen",
        "--wrap=stat",
        "--wrap=lstat",
        "--wrap=mkdir",
        "--wrap=rmdir",
        "--wrap=unlink",
        "--wrap=remove",
        "--wrap=rename",
    ]

    args = (
        ["-m", "elf_x86_64", "-pie", "--eh-frame-hdr", "-z", "max-page-size=0x4000", "-mllvm", "-emulated-tls", "--undefined-version"]
        + ["-T", str(ROOT / "ps5" / "odyssey-ps5.ld"), "-L", str(KIT_DIR / "link" / "native")]
        + kit_link_flags
        + vcwd_flags
        + [
            "--version-script", str(KIT_DIR / "link" / "native" / "app-symbols.map"),
            "--version-script", str(local_map),
            "--exclude-libs=ALL",
            "--gc-sections",
            "-e", "_start",
            f"-Map={link_dir / 'odyssey.map'}",
            "-o", str(elf),
            str(KIT_DIR / "obj" / "app_crt.o"),
        ]
        + [str(p) for p in rt_objs]
        + [str(p) for p in game_objs]
        + static_libs
        + stubs
        + expand_kit(lk["inputs"])
        + ["--as-needed"]
        + sdk_sos
        + ["--hash-style=gnu"]
    )

    t0 = time.time()
    print(f"[link] Linking {len(rt_objs)} rt + {len(game_objs)} game objs ...", flush=True)
    subprocess.run([str(LLD), write_rsp(link_dir / "link.rsp", args)], check=True)

    exported = set((KIT_DIR / "link" / "exported.txt").read_text(encoding="utf-8").split())

    def undefined(kinds: tuple[str, ...]) -> list[str]:
        out = subprocess.run([str(LLVM_NM), "-D", "--undefined-only", str(elf)], capture_output=True, text=True, check=True).stdout
        return sorted({line.split()[1].split("@")[0] for line in out.splitlines() if len(line.split()) == 2 and line.split()[0] in kinds})

    weak = [s for s in undefined(("w", "v")) if s not in exported]
    if weak:
        print(f"[link] Pass 2: binding {len(weak)} undefined weak symbols to 0 ...", flush=True)
        subprocess.run([str(LLD), write_rsp(link_dir / "link2.rsp", args + [f"--defsym={s}=0" for s in weak])], check=True)

    bad_strong = [s for s in undefined(("U",)) if s not in exported]
    if bad_strong:
        print("[link] ERROR: Unexported strong dynamic imports:", " ".join(bad_strong[:40]), flush=True)
        sys.exit(1)

    print(f"[link] Linked cleanly: {elf} ({elf.stat().st_size >> 20} MiB in {time.time() - t0:.1f}s)", flush=True)
    return elf


def stage_package(work_dir: Path, out_dir: Path, model: str) -> Path:
    elf = work_dir / "link" / "llvm-pie.elf"
    if not elf.is_file():
        raise SystemExit("Run --stage link first.")
    app_dir = out_dir / TITLE_ID
    app_dir.mkdir(parents=True, exist_ok=True)
    stub_dir = KIT_DIR / "sdk" / "target" / "lib"
    eboot_elf = work_dir / "link" / "eboot.elf.new"
    eboot_bin = app_dir / "eboot.bin"

    print("[package] Running ps5-native-tool link + FSELF sign ...", flush=True)
    subprocess.run([
        str(PS5_NATIVE_TOOL), "link",
        "--in", str(elf), "--out", str(eboot_elf),
        "--stub-dir", str(stub_dir),
        "--stub", str(KIT_DIR / "lib" / "stubs" / "libSceAgc.so"),
        "--stub", str(KIT_DIR / "lib" / "stubs" / "libSceAgcDriver.so"),
        "--module-sdk", "0x02000009",
        "--companion-sdk", "0x08050001",
        "--file-name", "eboot.elf",
    ], check=True)
    subprocess.run([
        str(PS5_NATIVE_TOOL), "self", "--sign",
        "--in", str(eboot_elf), "--out", str(eboot_bin),
        "--magic", "0x1D3D154F",
    ], check=True)
    insp = subprocess.run([str(PS5_NATIVE_TOOL), "self", "--inspect", "--file", str(eboot_bin)], capture_output=True, text=True, check=True)
    print("[package] FSELF inspect:", insp.stdout.strip().splitlines()[-1] if insp.stdout.strip() else "ok", flush=True)

    (app_dir / "sce_module").mkdir(exist_ok=True)
    (app_dir / "sce_sys").mkdir(exist_ok=True)
    shutil.copy2(KIT_DIR / "title" / "sce_module" / "libc.prx", app_dir / "sce_module" / "libc.prx")

    profile = MODELS[model]
    param_src = KIT_DIR / "title" / "sce_sys" / "param.json"
    j = json.loads(param_src.read_text(encoding="utf-8-sig"))
    j["titleId"] = TITLE_ID
    j["conceptId"] = CONCEPT_ID
    j["contentId"] = CONTENT_ID
    j["attribute3"] = profile["attribute3"]
    j.setdefault("kernel", {})["flexibleMemorySize"] = 754974720
    loc = j.setdefault("localizedParameters", {"defaultLanguage": "en-US"})
    loc["defaultLanguage"] = "en-US"
    loc["en-US"] = {"titleName": TITLE_NAME}
    (app_dir / "sce_sys" / "param.json").write_text(json.dumps(j, indent=2) + "\n", encoding="utf-8", newline="\n")

    # Copy fonts & data assets needed by the runtime UI
    for sub in ("fonts", "data"):
        src_sub = ROOT / sub
        if src_sub.is_dir():
            dst_sub = app_dir / sub
            if dst_sub.exists():
                shutil.rmtree(dst_sub)
            shutil.copytree(src_sub, dst_sub)
    roboto = ROOT / "third_party" / "imgui" / "misc" / "fonts" / "Roboto-Medium.ttf"
    if roboto.is_file():
        shutil.copy2(roboto, app_dir / "Roboto-Medium.ttf")

    # Copy PS5 XMB branding assets (icon0.png, pic0.png, pic1.png)
    for asset_name in ("icon0.png", "pic0.png", "pic1.png"):
        src_asset = ROOT / "assets" / "ps5" / asset_name
        if src_asset.is_file():
            shutil.copy2(src_asset, app_dir / "sce_sys" / asset_name)

    env_lines = [
        f"# OdysseyPS5 ({profile['name']}, {TITLE_ID})\n",
    ] + [f"{k}={v}\n" for k, v in sorted(profile["env"].items())]
    (app_dir / "odyssey_env.txt").write_text("".join(env_lines), encoding="utf-8", newline="\n")

    for sub in ("logs",):
        (app_dir / sub).mkdir(parents=True, exist_ok=True)

    total_mb = sum(p.stat().st_size for p in app_dir.rglob("*") if p.is_file()) >> 20
    print(f"[package] Ready: {app_dir} ({total_mb} MiB total, profile={model}, attribute3={profile['attribute3']:#x})", flush=True)
    return app_dir


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", choices=["lift", "runtime", "game", "link", "package", "all"], default="all")
    ap.add_argument("--exefs", default="/home/roydouek/smo/extracted/exefs")
    ap.add_argument("--gen", default=str(ROOT / "generated-ps5"))
    ap.add_argument("--work", default=str(ROOT / "build" / "ps5"))
    ap.add_argument("--out", default=str(ROOT / "out"))
    ap.add_argument("--model", choices=sorted(MODELS), default="base")
    ap.add_argument("--jobs", type=int, default=max(2, (os.cpu_count() or 4) - 2))
    ap.add_argument("--game-jobs", type=int, default=4)
    ap.add_argument("--game-opt", choices=["-O1", "-O2", "hot-O2"], default="-O1",
                    help="lifted game chunks: -O1 (default); -O2 on all; hot-O2 on chunks with hot functions (GAME_O2_SLOW, GAME_O0 excepted)")
    ap.add_argument("--force", action="store_true")
    args = ap.parse_args()

    kit_data = load_kit()
    work_dir = Path(args.work).resolve()
    gen_dir = Path(args.gen).resolve()
    out_dir = Path(args.out).resolve()

    if args.stage in ("lift", "all"):
        stage_lift(Path(args.exefs).resolve(), gen_dir, args.force)
    if args.stage in ("runtime", "all"):
        build_runtime(kit_data, work_dir, args.jobs, args.force)
    if args.stage in ("game", "all"):
        build_game(kit_data, gen_dir, work_dir, args.game_jobs, args.force, args.game_opt)
    if args.stage in ("link", "all"):
        stage_link(kit_data, work_dir)
    if args.stage in ("package", "all"):
        stage_package(work_dir, out_dir, args.model)


if __name__ == "__main__":
    main()
