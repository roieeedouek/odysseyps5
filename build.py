#!/usr/bin/env python3
"""OdysseyPS5 — Single-command PS5 builder for Super Mario Odyssey (v1.0.0).

Builds a ready-to-install PlayStation 5 package (out/PPSA99202 + out/odyssey-ps5)
directly from:
  - a decrypted .nup dump       (NO prod.keys required!)
  - a Switch .nsp/.nsz/.xci/.xcz dump (with --keys prod.keys)
  - an already-extracted folder (exefs/ + romfs.bin or romfs/)

Quick start:
  python3 build.py /path/to/SuperMarioOdyssey.nup
  python3 build.py /path/to/SuperMarioOdyssey.nsp --keys /path/to/prod.keys
  python3 build.py /path/to/extracted --profile 1440p120
  python3 build.py --check
"""
from __future__ import annotations

import argparse
import concurrent.futures
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tarfile
import tempfile
import time
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parent

TITLE_ID = "PPSA99202"
CONCEPT_ID = "99202"
CONTENT_ID = "UP9000-PPSA99202_00-ODYSSEYPS5RECOMP"
TITLE_NAME = "Super Mario Odyssey PS5"

# PS5 64 GiB guest window bases (clear of RADV [8,12) GiB / [256,512) GiB and PS5 heap [128,144) GiB)
PS5_MAIN_BASE = "0x1000000000"
PS5_SUBSDK0_BASE = "0x1003000000"
PS5_SDK_BASE = "0x1004000000"
SWITCH_BASE = 0x7000000000
PS5_BASE = 0x1000000000

# Upstream open-source build dependencies (auto-downloaded into build/ps5/deps/ when absent)
DEPS = {
    "vulkan-headers": {
        "url": "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v1.4.345.tar.gz",
        "check": "include/vulkan/vulkan.h",
    },
    "spirv-headers": {
        "url": "https://github.com/KhronosGroup/SPIRV-Headers/archive/refs/tags/vulkan-sdk-1.4.341.0.tar.gz",
        "check": "include/spirv/unified1/spirv.h",
    },
    "vma": {
        "url": "https://github.com/GPUOpen-LibrariesAndSDKs/VulkanMemoryAllocator/archive/refs/tags/v3.3.0.tar.gz",
        "check": "include/vk_mem_alloc.h",
    },
    "zstd": {
        "url": "https://github.com/facebook/zstd/archive/refs/tags/v1.5.7.tar.gz",
        "check": "lib/zstd.h",
    },
}
FFMPEG_URL = "https://ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz"

MODELS = {
    "base": {
        "name": "PS5 / PS5 Slim",
        "attribute3": 0x140040,  # 120 Hz + VRR capable
        "default_profile": "4k60",
        "mesa_cache_max": "2G",
    },
    "pro": {
        "name": "PS5 Pro",
        "attribute3": 0x8540040,
        "default_profile": "4k120",
        "mesa_cache_max": "4G",
    },
}

PROFILES = {
    "4k60": {
        "desc": "Native 4K @ 60 Hz locked",
        "ODYSSEY_PS5_DISPLAY": "3840x2160",
        "ODYSSEY_PS5_RES": "2160",
        "ODYSSEY_PS5_HZ": "60",
        "ODYSSEY_NATIVE_120": "0",
    },
    "1440p120": {
        "desc": "1440p @ 120 Hz VRR",
        "ODYSSEY_PS5_DISPLAY": "3840x2160",
        "ODYSSEY_PS5_RES": "1440",
        "ODYSSEY_PS5_HZ": "120",
        "ODYSSEY_NATIVE_120": "1",
    },
    "4k120": {
        "desc": "4K @ 120 Hz VRR",
        "ODYSSEY_PS5_DISPLAY": "3840x2160",
        "ODYSSEY_PS5_RES": "2160",
        "ODYSSEY_PS5_HZ": "120",
        "ODYSSEY_NATIVE_120": "1",
    },
}

# Hot runtime translation units compiled at -O3 for Zen 2 120 Hz headroom
RT_HOT_O3 = frozenset({
    "exec.c", "textures.c", "device.c", "shaders.c", "astc_gpu.c", "cmdbuf.c",
    "objects.c", "rqueue.c", "tegra.c", "translate.c", "dispatch.c", "kernel.c",
    "odyssey_120.c", "audio.c", "sdl3_ps5.c", "ps5.c",
})

# Desktop-only runtime sources excluded on PS5
RT_SKIP = frozenset({
    "switch2.c", "switch2_win.c", "xinput_fallback.c", "discord.c",
    "updater.c", "smoo_install.c", "ptbr_install.c", "gamebuild.c",
})
HLE_SKIP = frozenset({"dsu.c", "manual_http.c", "dualsense_haptics.c"})
VK_SKIP = frozenset({"dlss_probe.c", "xess_sdk.c", "fsr3_sdk.c", "sl_glue.cpp"})

# Lifted chunks never compiled above -O0 (LLVM does not finish main_122 at -O1+)
GAME_O0 = frozenset({"main_122.c"})
# Very heavy lifted chunks kept at -O1 even under --game-opt hot-O2 / -O2
GAME_O2_SLOW = frozenset({"main_136.c", "main_104.c"})
HOT_FUNCS = ROOT / "runtime" / "hle" / "hot_functions.txt"


# ---------------------------------------------------------------------------
# Tooling & environment discovery
# ---------------------------------------------------------------------------

class KitPaths:
    def __init__(self, kit_root: Path) -> None:
        self.root = kit_root.expanduser().resolve()
        self.kit = self.root / "kit"
        self.tools = self.root / "tools" / "bin"
        self.clang = self.tools / "clang"
        self.lld = self.tools / "ld.lld"
        self.llvm_nm = self.tools / "llvm-nm"
        self.native_tool = self.tools / "ps5-native-tool"

    def load_json(self) -> dict:
        p = self.kit / "kit.json"
        if not p.is_file():
            raise SystemExit(
                f"Missing ps5-kit at {self.root} (expected {p}).\n"
                "Install ps5-kit to ~/ps5-kit or pass --kit /path/to/ps5-kit (or set PS5_KIT_ROOT)."
            )
        return json.loads(p.read_text(encoding="utf-8"))

    def expand(self, items: list[str], extra: dict[str, str] | None = None) -> list[str]:
        vals = {"kit": str(self.kit)}
        if extra:
            vals.update(extra)
        out = []
        for item in items:
            s = item
            for k, v in vals.items():
                s = s.replace("{" + k + "}", v)
            out.append(s)
        return out


def available_mb() -> int:
    try:
        for line in open("/proc/meminfo", encoding="utf-8"):
            if line.startswith("MemAvailable:"):
                return int(line.split()[1]) // 1024
    except OSError:
        pass
    return 8192


def _python_has_pkgs(py: Path, pkgs: tuple[str, ...]) -> bool:
    code = (
        "import importlib.util, sys\n"
        f"pkgs = {pkgs!r}\n"
        "ok = True\n"
        "for p in pkgs:\n"
        "    if p == 'zstandard':\n"
        "        ok = ok and (importlib.util.find_spec('zstandard') is not None or importlib.util.find_spec('compression.zstd') is not None)\n"
        "    else:\n"
        "        ok = ok and (importlib.util.find_spec(p) is not None)\n"
        "sys.exit(0 if ok else 1)\n"
    )
    try:
        return subprocess.run([str(py), "-c", code], capture_output=True).returncode == 0
    except OSError:
        return False


def resolve_python(work_dir: Path, pkgs: tuple[str, ...], auto_venv: bool = True) -> Path:
    """Find a Python interpreter with the required packages (or auto-create build/ps5/venv)."""
    candidates = [
        Path(sys.executable),
        ROOT / ".venv" / "bin" / "python",
        work_dir / "venv" / "bin" / "python",
    ]
    env_py = os.environ.get("ODYSSEY_PYTHON")
    if env_py:
        candidates.insert(0, Path(env_py))

    for py in candidates:
        if py.is_file() and _python_has_pkgs(py, pkgs):
            return py

    if not auto_venv:
        raise SystemExit(
            f"Missing Python packages: {', '.join(pkgs)}.\n"
            f"Install them with:  pip install -r {ROOT / 'requirements.txt'}"
        )

    venv_dir = work_dir / "venv"
    venv_py = venv_dir / "bin" / "python"
    if not venv_py.is_file():
        print(f"[deps] Creating Python virtualenv at {venv_dir} ...", flush=True)
        subprocess.run([sys.executable, "-m", "venv", str(venv_dir)], check=True)
    print("[deps] Installing Python requirements (capstone, unicorn, lz4, zstandard) ...", flush=True)
    subprocess.run([str(venv_py), "-m", "pip", "install", "-q", "-r", str(ROOT / "requirements.txt")], check=True)
    if not _python_has_pkgs(venv_py, pkgs):
        raise SystemExit(f"Failed to install required Python packages into {venv_dir}")
    return venv_py


# ---------------------------------------------------------------------------
# Dependency auto-bootstrap (zero hardcoded machine paths)
# ---------------------------------------------------------------------------

def _download_and_extract_tar(url: str, dest_dir: Path, label: str) -> None:
    dest_dir.parent.mkdir(parents=True, exist_ok=True)
    tmp_dir = Path(tempfile.mkdtemp(prefix=f"{dest_dir.name}-", dir=str(dest_dir.parent)))
    archive = tmp_dir / Path(url).name
    try:
        print(f"[deps] Downloading {label} ({url}) ...", flush=True)
        req = urllib.request.Request(url, headers={"User-Agent": "OdysseyPS5-Builder/1.1"})
        with urllib.request.urlopen(req, timeout=180) as resp, archive.open("wb") as out_f:
            total = int(resp.headers.get("Content-Length") or 0)
            done = 0
            while True:
                chunk = resp.read(256 * 1024)
                if not chunk:
                    break
                out_f.write(chunk)
                done += len(chunk)
                if total:
                    pct = done * 100 // total
                    print(f"\r[deps]   {label}: {pct:3d}% ({done >> 10} / {total >> 10} KiB)", end="", flush=True)
        if total:
            print("", flush=True)

        extract_root = tmp_dir / "unpack"
        extract_root.mkdir()
        with tarfile.open(archive, "r:*") as tf:
            try:
                tf.extractall(extract_root, filter="data")
            except TypeError:
                tf.extractall(extract_root)

        entries = [p for p in extract_root.iterdir() if p.is_dir()]
        src_root = entries[0] if len(entries) == 1 else extract_root
        if dest_dir.exists():
            shutil.rmtree(dest_dir)
        shutil.move(str(src_root), str(dest_dir))
    finally:
        shutil.rmtree(tmp_dir, ignore_errors=True)


def _find_header_override(name: str, check_rel: str) -> Path | None:
    """Honor explicit PS5_HEADERS_ROOT override if the user provided a pre-populated cache."""
    hdr_root = os.environ.get("PS5_HEADERS_ROOT")
    if not hdr_root:
        return None
    root = Path(hdr_root).expanduser().resolve()
    guesses = {
        "vulkan-headers": [root / "vulkan-headers", root / "cpm" / "vulkanheaders" / "v1.4.345"],
        "spirv-headers": [root / "spirv-headers", root / "cpm" / "spirv-headers" / "vulkan-sdk-1.4.341.0"],
        "vma": [root / "vma", root / "cpm" / "vulkanmemoryallocator" / "v3.3.0"],
        "zstd": [root / "zstd"],
    }
    for cand in guesses.get(name, []):
        if (cand / check_rel).is_file():
            return cand
    return None


def ensure_deps(kit: KitPaths, work_dir: Path, jobs: int, force_ffmpeg: bool = False) -> dict[str, Path]:
    """Ensure Vulkan/SPIRV/VMA/zstd headers and minimal PS5 FFmpeg 7.1.1 exist under build/ps5/."""
    deps_dir = work_dir / "deps"
    resolved: dict[str, Path] = {}

    for name, info in DEPS.items():
        check_rel = info["check"]
        target = deps_dir / name
        if (target / check_rel).is_file():
            resolved[name] = target
            continue
        override = _find_header_override(name, check_rel)
        if override is not None:
            resolved[name] = override
            continue
        _download_and_extract_tar(info["url"], target, name)
        if not (target / check_rel).is_file():
            raise SystemExit(f"Downloaded {name}, but expected file {target / check_rel} is missing.")
        resolved[name] = target

    # Minimal PS5 static FFmpeg 7.1.1 (MP4/MOV + H.264/AAC/VP8/VP9/AV1 + swscale)
    ffmpeg_install = work_dir / "ffmpeg" / "install"
    ffmpeg_libs = ("libavformat.a", "libavcodec.a", "libswscale.a", "libavutil.a")
    if force_ffmpeg or not all((ffmpeg_install / "lib" / lib).is_file() for lib in ffmpeg_libs):
        ffmpeg_src_env = os.environ.get("ODYSSEY_FFMPEG_SRC")
        if ffmpeg_src_env and (Path(ffmpeg_src_env) / "configure").is_file():
            ffmpeg_src = Path(ffmpeg_src_env).resolve()
        else:
            ffmpeg_src = deps_dir / "ffmpeg-7.1.1"
            if not (ffmpeg_src / "configure").is_file():
                _download_and_extract_tar(FFMPEG_URL, ffmpeg_src, "ffmpeg-7.1.1")
        build_ffmpeg_ps5(kit, ffmpeg_src, work_dir / "ffmpeg" / "obj", ffmpeg_install, jobs)
    resolved["ffmpeg"] = ffmpeg_install
    return resolved


def build_ffmpeg_ps5(kit: KitPaths, src_dir: Path, build_dir: Path, prefix_dir: Path, jobs: int) -> None:
    kit_data = kit.load_json()
    tf = kit.expand(kit_data["target_flags"])
    clean_tf: list[str] = []
    i = 0
    while i < len(tf):
        if tf[i] == "-isystem" and i + 1 < len(tf) and "c++/v1" in tf[i + 1]:
            i += 2
            continue
        clean_tf.append(tf[i])
        i += 1

    cflags = " ".join(clean_tf + [
        "-march=znver2", "-O3", "-ffunction-sections", "-fdata-sections",
        "-fno-strict-aliasing", "-D__PROSPERO__", "-D_DEFAULT_SOURCE", "-D_BSD_SOURCE", "-g0",
    ])

    build_dir.mkdir(parents=True, exist_ok=True)
    cc_wrap = build_dir / "ps5-cc.sh"
    sdk_lib = kit.kit / "sdk" / "target" / "lib"
    kit_inputs = kit.expand(kit_data["link"]["inputs"])
    probe_list = [
        str(sdk_lib / "libkernel.so"),
        str(sdk_lib / "libSceLibcInternal.so"),
        *[p for p in kit_inputs if Path(p).is_file() and "libvulkan" not in p],
    ]
    probe_libs = " ".join(f'"{p}"' for p in probe_list)
    cc_wrap.write_text(
        f"""#!/usr/bin/env bash
set -e
is_compile=0
out=""
srcs=()
objs=()
extra_c=()
i=0
args=("$@")
while [ $i -lt ${{#args[@]}} ]; do
  a="${{args[$i]}}"
  case "$a" in
    -c|-E|-S|-M|-MM) is_compile=1 ;;
    -o) out="${{args[$((i+1))]}}"; i=$((i+1)) ;;
    *.c|*.S|*.s) srcs+=("$a") ;;
    *.o|*.a) objs+=("$a") ;;
    -l*|-L*|-Wl,*) ;;
    *) extra_c+=("$a") ;;
  esac
  i=$((i+1))
done
if [ "$is_compile" -eq 1 ]; then
  exec "{kit.clang}" {cflags} "$@"
fi
tmp_objs=()
for s in "${{srcs[@]}}"; do
  to="${{s}}.probe.o"
  "{kit.clang}" {cflags} "${{extra_c[@]}}" -c "$s" -o "$to"
  tmp_objs+=("$to")
done
"{kit.lld}" -m elf_x86_64 -pie --allow-shlib-undefined --undefined-version -e main \\
  -o "${{out:-a.out}}" "${{objs[@]}}" "${{tmp_objs[@]}}" {probe_libs}
rm -f "${{tmp_objs[@]}}"
""",
        encoding="utf-8",
    )
    cc_wrap.chmod(0o755)

    ar = kit.tools / "llvm-ar"
    ranlib = kit.tools / "llvm-ranlib"
    strip = kit.tools / "llvm-strip"
    if not ar.is_file():
        ar = Path(shutil.which("llvm-ar") or shutil.which("ar") or "ar")
    if not ranlib.is_file():
        ranlib = Path(shutil.which("llvm-ranlib") or shutil.which("ranlib") or "ranlib")
    if not strip.is_file():
        strip = Path(shutil.which("llvm-strip") or shutil.which("strip") or "true")

    cfg = [
        str(src_dir / "configure"),
        f"--prefix={prefix_dir}",
        "--enable-cross-compile", "--target-os=freebsd", "--arch=x86_64",
        f"--cc={cc_wrap}", f"--ar={ar}", f"--ranlib={ranlib}", f"--nm={kit.llvm_nm}", f"--strip={strip}",
        "--enable-static", "--disable-shared", "--enable-pic", "--enable-pthreads",
        "--disable-programs", "--disable-doc", "--disable-debug", "--disable-everything",
        "--disable-network", "--disable-autodetect", "--disable-asm", "--disable-inline-asm",
        "--disable-zlib", "--disable-bzlib", "--disable-lzma", "--disable-iconv",
        "--disable-avdevice", "--disable-avfilter", "--disable-swresample", "--disable-postproc",
        "--enable-swscale",
        "--enable-demuxer=mov,matroska",
        "--enable-decoder=h264,aac,vp8,vp9,av1",
        "--enable-parser=h264,aac,vp8,vp9",
        "--enable-bsf=h264_mp4toannexb,aac_adtstoasc,vp9_superframe_split",
        "--enable-protocol=file",
    ]
    print("[deps] Cross-compiling minimal FFmpeg 7.1.1 for PS5 (first-time setup) ...", flush=True)
    subprocess.run(cfg, cwd=str(build_dir), check=True)
    subprocess.run(["make", f"-j{jobs}"], cwd=str(build_dir), check=True)
    subprocess.run(["make", "install"], cwd=str(build_dir), check=True)
    print(f"[deps] FFmpeg installed -> {prefix_dir}", flush=True)


# ---------------------------------------------------------------------------
# Compilation helpers & build stages
# ---------------------------------------------------------------------------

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
    out = subprocess.check_output(
        [sys.executable, str(ROOT / "tools" / "hle_funcs.py"), "--hash", str(ROOT / "runtime")],
        text=True,
    ).strip()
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
    lines = [f'"{line.replace(chr(92), chr(92) * 2).replace(chr(34), chr(92) + chr(34))}\\n"\n' for line in parts]
    out.write_text("".join(lines), encoding="utf-8")
    return out


def common_target_flags(kit: KitPaths, kit_data: dict) -> list[str]:
    return kit.expand(kit_data["target_flags"]) + [
        "-march=znver2", "-ffp-contract=off", "-mcx16", "-fno-strict-aliasing",
        "-ffunction-sections", "-fdata-sections",
        "-D__PROSPERO__", "-D_GNU_SOURCE", "-D_DEFAULT_SOURCE", "-DNDEBUG", "-g0",
    ]


def hot_game_chunks(gen_dir: Path, mods: list[str]) -> set[Path]:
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


def compile_one(args: tuple[list[str], Path, Path, bool]) -> tuple[Path, int, str]:
    cmd, src, obj, force = args
    obj.parent.mkdir(parents=True, exist_ok=True)
    dep = obj.with_suffix(".d")
    stamp = obj.with_suffix(".flags")
    want = hashlib.sha1("\0".join(cmd).encode()).hexdigest()
    if not force and obj.is_file() and obj.stat().st_mtime >= src.stat().st_mtime:
        try:
            have = stamp.read_text(encoding="utf-8").strip()
        except OSError:
            have = ""
        if not have or have == want:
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


def stage_extract(
    game_path: Path,
    work_dir: Path,
    *,
    keys_path: Path | None,
    zstd_src: Path | None,
    auto_venv: bool,
    force: bool,
    allow_unknown: bool,
) -> tuple[Path, Path, Path | None]:
    # For .nup files we may need zstandard; if current interpreter doesn't have it, delegate to venv Python
    if game_path.is_file() and game_path.suffix.lower() == ".nup" and not _python_has_pkgs(Path(sys.executable), ("zstandard",)):
        py = resolve_python(work_dir, ("zstandard",), auto_venv=auto_venv)
        cmd = [str(py), "-u", str(ROOT / "ps5" / "game_unpack.py"), str(game_path), "--out", str(work_dir / "extracted")]
        if force:
            cmd.append("--force")
        if allow_unknown:
            cmd.append("--allow-unknown-build")
        subprocess.run(cmd, check=True)
        return work_dir / "extracted" / "exefs", work_dir / "extracted" / "romfs.bin", None

    sys.path.insert(0, str(ROOT / "ps5"))
    import game_unpack  # type: ignore

    return game_unpack.prepare_game_input(
        game_path,
        work_dir,
        keys_path=keys_path,
        zstd_src=zstd_src,
        force=force,
        allow_unknown=allow_unknown,
    )


def stage_lift(exefs_dir: Path, gen_dir: Path, work_dir: Path, auto_venv: bool, force: bool) -> None:
    mods = [
        ("sdk", exefs_dir / "sdk", PS5_SDK_BASE, True),
        ("main", exefs_dir / "main", PS5_MAIN_BASE, True),
        ("subsdk0", exefs_dir / "subsdk0", PS5_SUBSDK0_BASE, False),
    ]
    need_lift = [
        (name, nso_path, base, use_hle)
        for name, nso_path, base, use_hle in mods
        if nso_path.is_file() and (force or not (gen_dir / name / f"{name}_table.c").is_file())
    ]
    if not need_lift:
        for name, nso_path, _, _ in mods:
            if not nso_path.is_file() and name != "subsdk0":
                raise SystemExit(f"Missing required ExeFS module: {nso_path}")
        print(f"[lift] All NSO modules already lifted in {gen_dir}", flush=True)
        return

    py = resolve_python(work_dir, ("capstone", "unicorn", "lz4"), auto_venv=auto_venv)
    for name, nso_path, base, use_hle in mods:
        if not nso_path.is_file():
            if name == "subsdk0":
                continue
            raise SystemExit(f"Missing required ExeFS module: {nso_path}")
        out_mod = gen_dir / name
        if not force and (out_mod / f"{name}_table.c").is_file():
            print(f"[lift] {name} already lifted in {out_mod}", flush=True)
            continue
        cmd = [str(py), "-u", str(ROOT / "tools" / "gen.py"), name, str(nso_path), base, str(out_mod), "--simd", "c"]
        if use_hle:
            cmd += ["--hle", str(ROOT / "runtime" / "hle" / "hle_symbols.txt")]
        print(f"[lift] Lifting {name} at {base} ...", flush=True)
        subprocess.run(cmd, cwd=str(ROOT / "tools"), check=True)


def stage_shaders(
    exefs_dir: Path,
    romfs_bin: Path,
    work_dir: Path,
    zstd_src: Path | None,
    jobs: int,
    *,
    existing_pack: Path | None,
    existing_cache: Path | None,
    force: bool,
) -> Path:
    # 1. Explicit --shaders-pack reuse
    if existing_pack is not None:
        pack = existing_pack.expanduser().resolve()
        if not pack.is_file():
            raise SystemExit(f"Specified --shaders-pack does not exist: {pack}")
        idx = Path(str(pack) + ".idx")
        if force or not idx.is_file():
            subprocess.run([sys.executable, str(ROOT / "ps5" / "build_shader_pack.py"), "--write-index", str(pack)], check=True)
        print(f"[shaders] Reusing shader pack: {pack} ({pack.stat().st_size >> 20} MiB)", flush=True)
        return pack

    # 2. Pre-existing cache next to extracted game dir (e.g. ~/smo/cache/shaders.pack)
    if not force and existing_cache is not None and (existing_cache / "shaders.pack").is_file():
        pack = existing_cache / "shaders.pack"
        idx = Path(str(pack) + ".idx")
        if not idx.is_file():
            subprocess.run([sys.executable, str(ROOT / "ps5" / "build_shader_pack.py"), "--write-index", str(pack)], check=True)
        print(f"[shaders] Reusing existing shader pack: {pack} ({pack.stat().st_size >> 20} MiB)", flush=True)
        return pack

    # 3. Cached build/ps5/cache/shaders.pack
    pack = work_dir / "cache" / "shaders.pack"
    idx = Path(str(pack) + ".idx")
    if not force and pack.is_file() and pack.stat().st_size > 1_000_000:
        if not idx.is_file():
            subprocess.run([sys.executable, str(ROOT / "ps5" / "build_shader_pack.py"), "--write-index", str(pack)], check=True)
        print(f"[shaders] Reusing cached shader pack: {pack} ({pack.stat().st_size >> 20} MiB)", flush=True)
        return pack

    if not shutil.which("glslangValidator"):
        raise SystemExit(
            "glslangValidator is required to build the offline PS5 shader pack.\n"
            "Install it (Ubuntu/Debian: sudo apt install glslang-tools) or pass --shaders-pack / --skip-shaders."
        )

    pack.parent.mkdir(parents=True, exist_ok=True)
    cmd = [
        sys.executable, "-u", str(ROOT / "ps5" / "build_shader_pack.py"),
        "--romfs", str(romfs_bin),
        "--exefs", str(exefs_dir),
        "--out", str(pack),
        "--jobs", str(jobs),
        "--build-dir", str(work_dir / "shader_packer"),
    ]
    if zstd_src is not None:
        cmd += ["--zstd-src", str(zstd_src)]
    print(f"[shaders] Building offline SPIR-V shader pack -> {pack} (this takes ~4-6 min once) ...", flush=True)
    subprocess.run(cmd, check=True)
    return pack


def stage_runtime(kit: KitPaths, kit_data: dict, deps: dict[str, Path], work_dir: Path, jobs: int, force: bool) -> list[Path]:
    tf = common_target_flags(kit, kit_data)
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
        "-I" + str(deps["zstd"] / "lib"),
        "-isystem", str(deps["vulkan-headers"] / "include"),
        "-isystem", str(deps["spirv-headers"] / "include"),
        "-isystem", str(deps["vma"] / "include"),
        "-isystem", str(deps["ffmpeg"] / "include"),
    ]

    c_base = [
        str(kit.clang), *tf, "-std=gnu11", "-O2",
        "-Wno-format", "-Wno-unused-function", "-Wno-deprecated-declarations",
        f'-DPREP_ID="{prep_id}"', f'-DTRANSLATOR_ID="{prep_id}"',
        '-DGAMELIB_ID="ps5static"', '-DGAMELIB_CFLAGS=""', '-DGAMELIB_SHARED=""',
        f"-DHLE_FUNCS_HASH=0x{hle_hash}ull",
        *inc_flags,
    ]
    cxx_base = [
        str(kit.clang), "-x", "c++", *tf, "-std=c++17", "-O2",
        "-fexceptions", "-fcxx-exceptions",
        "-DIMGUI_DISABLE_DEFAULT_SHELL_FUNCTIONS=1",
        "-DIMGUI_DISABLE_WIN32_FUNCTIONS=1",
        "-Wno-format", "-Wno-unused-function", "-Wno-deprecated-declarations",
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
        rel = src.relative_to(ROOT).as_posix().replace("/", "_").rsplit(".", 1)[0]
        tasks.append((cxx_base, src, obj_dir / f"{rel}.o", force))

    return run_compile_batch("runtime", tasks, jobs)


def stage_game(
    kit: KitPaths,
    kit_data: dict,
    gen_dir: Path,
    work_dir: Path,
    jobs: int,
    force: bool,
    game_opt: str = "-O1",
) -> list[Path]:
    tf = common_target_flags(kit, kit_data)
    gen_flags = [
        str(kit.clang), *tf, "-O1", "-Wno-everything",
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
    print(f"[game] {game_opt}: {n_o2} chunks at -O2, rest -O1 ({', '.join(sorted(GAME_O0))} -O0)", flush=True)

    mod_macro = " ".join(f"X({m})" for m in mods)
    entry_flags = gen_flags + ['-DGAMELIB_ID="ps5static"', f"-DGAMELIB_MODULES={mod_macro}"]
    tasks.append((entry_flags, ROOT / "tools" / "gamelib_entry.c", obj_dir / "gamelib_entry.o", force))
    tasks.sort(key=lambda t: -(t[1].stat().st_size if t[1].is_file() else 0))
    return run_compile_batch("game", tasks, jobs)


def _write_rsp(path: Path, args: list[str]) -> str:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8") as f:
        for a in args:
            escaped = a.replace("\\", "/").replace('"', '\\"')
            f.write(f'"{escaped}"\n')
    return "@" + str(path)


def stage_link(kit: KitPaths, kit_data: dict, deps: dict[str, Path], work_dir: Path) -> Path:
    link_dir = work_dir / "link"
    link_dir.mkdir(parents=True, exist_ok=True)

    rt_objs = sorted((work_dir / "obj" / "rt").rglob("*.o"))
    game_objs = sorted((work_dir / "obj" / "game").rglob("*.o"))
    if not rt_objs or not game_objs:
        raise SystemExit(f"Missing compiled objects: rt={len(rt_objs)}, game={len(game_objs)}")

    local_map = link_dir / "local.map"
    local_map.write_text(
        "{\n    local:\n        isatty;\n        opendir;\n        access;\n        __wrap_*;\n        odyssey_ps5_*;\n};\n",
        encoding="utf-8",
    )

    elf = link_dir / "llvm-pie.elf"
    lk = kit_data["link"]
    stubs = [str(kit.kit / "lib" / "stubs" / n) for n in ("libSceAgc.so", "libSceAgcDriver.so")]
    sdk_sos = sorted(str(p) for p in (kit.kit / "sdk" / "target" / "lib").glob("*.so"))
    ffmpeg_dir = deps["ffmpeg"]
    static_libs = [
        str(ffmpeg_dir / "lib" / "libavformat.a"),
        str(ffmpeg_dir / "lib" / "libavcodec.a"),
        str(ffmpeg_dir / "lib" / "libswscale.a"),
        str(ffmpeg_dir / "lib" / "libavutil.a"),
        str(kit.kit / "lib" / "libzstd.a"),
    ]

    kit_link_flags = [
        f for f in kit.expand(lk["flags"])
        if f not in ("--defsym=opendir=ps5_opendir", "--defsym=access=ps5_access")
    ]
    vcwd_flags = [
        "--defsym=isatty=ps5_isatty",
        "--defsym=opendir=odyssey_ps5_opendir",
        "--defsym=access=odyssey_ps5_access",
        "--wrap=chdir", "--wrap=ps5_getcwd", "--wrap=open", "--wrap=fopen",
        "--wrap=stat", "--wrap=lstat", "--wrap=mkdir", "--wrap=rmdir",
        "--wrap=unlink", "--wrap=remove", "--wrap=rename",
    ]

    args = (
        ["-m", "elf_x86_64", "-pie", "--eh-frame-hdr", "-z", "max-page-size=0x4000", "-mllvm", "-emulated-tls", "--undefined-version"]
        + ["-T", str(ROOT / "ps5" / "odyssey-ps5.ld"), "-L", str(kit.kit / "link" / "native")]
        + kit_link_flags
        + vcwd_flags
        + [
            "--version-script", str(kit.kit / "link" / "native" / "app-symbols.map"),
            "--version-script", str(local_map),
            "--exclude-libs=ALL", "--gc-sections", "-e", "_start",
            f"-Map={link_dir / 'odyssey.map'}", "-o", str(elf),
            str(kit.kit / "obj" / "app_crt.o"),
        ]
        + [str(p) for p in rt_objs]
        + [str(p) for p in game_objs]
        + static_libs + stubs + kit.expand(lk["inputs"]) + ["--as-needed"] + sdk_sos + ["--hash-style=gnu"]
    )

    t0 = time.time()
    print(f"[link] Linking {len(rt_objs)} runtime + {len(game_objs)} game objects ...", flush=True)
    subprocess.run([str(kit.lld), _write_rsp(link_dir / "link.rsp", args)], check=True)

    exported = set((kit.kit / "link" / "exported.txt").read_text(encoding="utf-8").split())

    def undefined(kinds: tuple[str, ...]) -> list[str]:
        out = subprocess.run([str(kit.llvm_nm), "-D", "--undefined-only", str(elf)], capture_output=True, text=True, check=True).stdout
        return sorted({line.split()[1].split("@")[0] for line in out.splitlines() if len(line.split()) == 2 and line.split()[0] in kinds})

    weak = [s for s in undefined(("w", "v")) if s not in exported]
    if weak:
        print(f"[link] Pass 2: binding {len(weak)} undefined weak symbols to 0 ...", flush=True)
        subprocess.run([str(kit.lld), _write_rsp(link_dir / "link2.rsp", args + [f"--defsym={s}=0" for s in weak])], check=True)

    bad_strong = [s for s in undefined(("U",)) if s not in exported]
    if bad_strong:
        print("[link] ERROR: Unexported strong dynamic imports:", " ".join(bad_strong[:40]), flush=True)
        sys.exit(1)

    print(f"[link] Linked cleanly: {elf} ({elf.stat().st_size >> 20} MiB in {time.time() - t0:.1f}s)", flush=True)
    return elf


def _link_or_copy(src: Path, dst: Path) -> None:
    dst.parent.mkdir(parents=True, exist_ok=True)
    if dst.exists() or dst.is_symlink():
        try:
            if dst.stat().st_ino == src.stat().st_ino and dst.stat().st_dev == src.stat().st_dev:
                return
        except OSError:
            pass
        dst.unlink()
    try:
        os.link(src, dst)
    except OSError:
        shutil.copy2(src, dst)


def stage_package(
    kit: KitPaths,
    work_dir: Path,
    out_dir: Path,
    model: str,
    profile_name: str,
    *,
    exefs_dir: Path | None = None,
    romfs_bin: Path | None = None,
    shader_pack: Path | None = None,
) -> tuple[Path, Path | None]:
    elf = work_dir / "link" / "llvm-pie.elf"
    if not elf.is_file():
        raise SystemExit("Run --stage link first.")
    app_dir = out_dir / TITLE_ID
    app_dir.mkdir(parents=True, exist_ok=True)
    stub_dir = kit.kit / "sdk" / "target" / "lib"
    eboot_elf = work_dir / "link" / "eboot.elf.new"
    eboot_bin = app_dir / "eboot.bin"

    print("[package] Running ps5-native-tool link + FSELF sign ...", flush=True)
    subprocess.run([
        str(kit.native_tool), "link",
        "--in", str(elf), "--out", str(eboot_elf),
        "--stub-dir", str(stub_dir),
        "--stub", str(kit.kit / "lib" / "stubs" / "libSceAgc.so"),
        "--stub", str(kit.kit / "lib" / "stubs" / "libSceAgcDriver.so"),
        "--module-sdk", "0x02000009", "--companion-sdk", "0x08050001", "--file-name", "eboot.elf",
    ], check=True)
    subprocess.run([
        str(kit.native_tool), "self", "--sign",
        "--in", str(eboot_elf), "--out", str(eboot_bin), "--magic", "0x1D3D154F",
    ], check=True)
    insp = subprocess.run([str(kit.native_tool), "self", "--inspect", "--file", str(eboot_bin)], capture_output=True, text=True, check=True)
    print("[package] FSELF inspect:", insp.stdout.strip().splitlines()[-1] if insp.stdout.strip() else "ok", flush=True)

    (app_dir / "sce_module").mkdir(exist_ok=True)
    (app_dir / "sce_sys").mkdir(exist_ok=True)
    shutil.copy2(kit.kit / "title" / "sce_module" / "libc.prx", app_dir / "sce_module" / "libc.prx")

    m_cfg = MODELS[model]
    p_cfg = PROFILES[profile_name]
    j = json.loads((kit.kit / "title" / "sce_sys" / "param.json").read_text(encoding="utf-8-sig"))
    j["titleId"] = TITLE_ID
    j["conceptId"] = CONCEPT_ID
    j["contentId"] = CONTENT_ID
    j["attribute3"] = m_cfg["attribute3"]
    j.setdefault("kernel", {})["flexibleMemorySize"] = 754974720
    loc = j.setdefault("localizedParameters", {"defaultLanguage": "en-US"})
    loc["defaultLanguage"] = "en-US"
    loc["en-US"] = {"titleName": TITLE_NAME}
    (app_dir / "sce_sys" / "param.json").write_text(json.dumps(j, indent=2) + "\n", encoding="utf-8", newline="\n")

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

    for asset_name in ("icon0.png", "pic0.png", "pic1.png"):
        src_asset = ROOT / "assets" / "ps5" / asset_name
        if src_asset.is_file():
            shutil.copy2(src_asset, app_dir / "sce_sys" / asset_name)

    env_map = {
        "ODYSSEY_DATA_ROOT": "/data/odyssey-ps5",
        "ODYSSEY_PS5_DISPLAY": p_cfg["ODYSSEY_PS5_DISPLAY"],
        "ODYSSEY_PS5_RES": p_cfg["ODYSSEY_PS5_RES"],
        "ODYSSEY_PS5_HZ": p_cfg["ODYSSEY_PS5_HZ"],
        "ODYSSEY_NATIVE_120": p_cfg["ODYSSEY_NATIVE_120"],
        "ODYSSEY_NO_PBIN": "1",
        "MESA_SHADER_CACHE_DIR": "/data/odyssey-ps5/cache/mesa-cache",
        "MESA_SHADER_CACHE_MAX_SIZE": m_cfg["mesa_cache_max"],
    }
    env_lines = [f"# OdysseyPS5 ({m_cfg['name']}, {p_cfg['desc']}, {TITLE_ID})\n"] + [
        f"{k}={v}\n" for k, v in sorted(env_map.items())
    ]
    (app_dir / "odyssey_env.txt").write_text("".join(env_lines), encoding="utf-8", newline="\n")
    (app_dir / "logs").mkdir(parents=True, exist_ok=True)

    # Stage ready-to-copy PS5 /data/odyssey-ps5/ layout (hardlinked when possible -> 0 extra GiB)
    data_dir: Path | None = None
    if exefs_dir is not None or romfs_bin is not None or shader_pack is not None:
        data_dir = out_dir / "odyssey-ps5"
        if exefs_dir is not None and exefs_dir.is_dir():
            for p in sorted(exefs_dir.iterdir()):
                if p.is_file():
                    _link_or_copy(p, data_dir / "extracted" / "exefs" / p.name)
        if romfs_bin is not None and romfs_bin.is_file():
            _link_or_copy(romfs_bin, data_dir / "extracted" / "romfs.bin")
        if shader_pack is not None and shader_pack.is_file():
            _link_or_copy(shader_pack, data_dir / "cache" / "shaders.pack")
            idx = Path(str(shader_pack) + ".idx")
            if idx.is_file():
                _link_or_copy(idx, data_dir / "cache" / "shaders.pack.idx")

    app_mb = sum(p.stat().st_size for p in app_dir.rglob("*") if p.is_file()) >> 20
    print(f"[package] App ready:  {app_dir} ({app_mb} MiB, {m_cfg['name']} / {p_cfg['desc']})", flush=True)
    if data_dir is not None:
        print(f"[package] Data ready: {data_dir}", flush=True)
    return app_dir, data_dir


def run_check(kit: KitPaths, work_dir: Path) -> int:
    print("OdysseyPS5 environment check:")
    ok = True

    def row(name: str, passed: bool, detail: str) -> None:
        nonlocal ok
        status = "OK" if passed else "MISSING"
        print(f"  [{status:7s}] {name:20s} {detail}")
        if not passed:
            ok = False

    row("ps5-kit", (kit.kit / "kit.json").is_file(), str(kit.root))
    row("ps5 clang", kit.clang.is_file(), str(kit.clang))
    row("ps5-native-tool", kit.native_tool.is_file(), str(kit.native_tool))
    cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
    row("host C compiler", bool(cc), cc or "install clang or gcc")
    glslang = shutil.which("glslangValidator")
    row("glslangValidator", bool(glslang), glslang or "install glslang-tools (for offline shader pack)")

    py_ok = False
    py_note = "will auto-bootstrap into build/ps5/venv on first run"
    for cand in (Path(sys.executable), ROOT / ".venv" / "bin" / "python", work_dir / "venv" / "bin" / "python"):
        if cand.is_file() and _python_has_pkgs(cand, ("capstone", "unicorn", "lz4", "zstandard")):
            py_ok = True
            py_note = str(cand)
            break
    print(f"  [{'OK' if py_ok else 'AUTO':7s}] {'python packages':20s} {py_note}")

    ffmpeg_ok = (work_dir / "ffmpeg" / "install" / "lib" / "libavformat.a").is_file()
    print(f"  [{'OK' if ffmpeg_ok else 'AUTO':7s}] {'PS5 FFmpeg 7.1.1':20s} {'cached' if ffmpeg_ok else 'auto-downloaded & built on first run'}")
    deps_cached = all((work_dir / "deps" / k / v["check"]).is_file() or _find_header_override(k, v["check"]) for k, v in DEPS.items())
    print(f"  [{'OK' if deps_cached else 'AUTO':7s}] {'SDK/Vulkan headers':20s} {'cached' if deps_cached else 'auto-downloaded on first run'}")
    return 0 if ok else 1


def main(argv: list[str] | None = None) -> None:
    ap = argparse.ArgumentParser(
        prog="build.py",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    ap.add_argument("game_pos", nargs="?", metavar="GAME",
                    help="Path to Super Mario Odyssey v1.0.0 (.nup, .nsp, .nsz, .xci, .xcz, or extracted folder)")
    ap.add_argument("--game", dest="game_opt_path", metavar="PATH",
                    help="Same as positional GAME argument")
    ap.add_argument("--keys", metavar="PATH",
                    help="Path to prod.keys (only needed for .nsp/.nsz/.xci/.xcz; NOT needed for .nup)")
    ap.add_argument("--model", choices=sorted(MODELS), default="base",
                    help="Target console model: base (PS5/Slim, default) or pro (PS5 Pro)")
    ap.add_argument("--profile", choices=sorted(PROFILES),
                    help="Display/FPS preset: 4k60 (base default), 1440p120, or 4k120 (pro default)")
    ap.add_argument("--kit", default=os.environ.get("PS5_KIT_ROOT", str(Path.home() / "ps5-kit")),
                    help="Path to ps5-kit directory (default: $PS5_KIT_ROOT or ~/ps5-kit)")
    ap.add_argument("--stage", choices=["all", "extract", "deps", "lift", "shaders", "runtime", "game", "link", "package"],
                    default="all", help="Build stage to run (default: all)")
    ap.add_argument("--shaders-pack", metavar="PACK",
                    help="Reuse an existing shaders.pack instead of compiling all ~27k shaders offline")
    ap.add_argument("--skip-shaders", action="store_true",
                    help="Skip offline shader pack build (only if shaders.pack is already on your PS5)")
    ap.add_argument("--game-opt", choices=["-O1", "hot-O2", "-O2"], default="-O1",
                    help="Optimization level for lifted game chunks (default: -O1)")
    ap.add_argument("--jobs", type=int, default=max(2, (os.cpu_count() or 4) - 2),
                    help="Parallel compile jobs for runtime/FFmpeg/shaders")
    ap.add_argument("--game-jobs", type=int, default=max(2, min(6, available_mb() // 1500)),
                    help="Parallel compile jobs for heavy lifted game chunks")
    ap.add_argument("--gen", default=str(ROOT / "generated-ps5"), help="Lifted C output directory")
    ap.add_argument("--work", default=str(ROOT / "build" / "ps5"), help="Build/cache working directory")
    ap.add_argument("--out", default=str(ROOT / "out"), help="Final PS5 package output directory")
    ap.add_argument("--deploy", metavar="PS5_IP",
                    help="After packaging, upload app & game data to PS5 via PS5Upload MCP")
    ap.add_argument("--launch", action="store_true", help="With --deploy, launch PPSA99202 after upload")
    ap.add_argument("--check", action="store_true", help="Check prerequisites and exit")
    ap.add_argument("--force", action="store_true", help="Rebuild even if outputs are up to date")
    ap.add_argument("--no-auto-venv", action="store_true", help="Do not auto-create build/ps5/venv for Python deps")
    ap.add_argument("--allow-unknown-build", action="store_true", help="Skip Odyssey v1.0.0 build ID check")
    args = ap.parse_args(argv)

    kit = KitPaths(Path(args.kit))
    work_dir = Path(args.work).expanduser().resolve()
    gen_dir = Path(args.gen).expanduser().resolve()
    out_dir = Path(args.out).expanduser().resolve()

    if args.check:
        sys.exit(run_check(kit, work_dir))

    game_raw = args.game_opt_path or args.game_pos
    profile_name = args.profile or MODELS[args.model]["default_profile"]
    need_game = args.stage in ("all", "extract", "lift", "shaders")
    if need_game and not game_raw:
        ap.error("Provide a game dump (.nup, .nsp, .nsz, .xci, .xcz, or extracted folder), e.g.:\n"
                 "  python3 build.py /path/to/SuperMarioOdyssey.nup\n"
                 "  python3 build.py /path/to/SuperMarioOdyssey.nsp --keys prod.keys")

    t_start = time.time()
    deps: dict[str, Path] | None = None
    kit_data: dict | None = None

    # Ensure deps early when needed (also provides zstd source for nx_unpack / shader packer)
    is_nxpkg_input = bool(game_raw and Path(game_raw).suffix.lower() in (".nsp", ".nsz", ".xci", ".xcz"))
    if args.stage in ("all", "deps", "runtime", "link", "shaders") or (args.stage == "extract" and is_nxpkg_input):
        if args.stage in ("all", "deps", "runtime", "link"):
            kit_data = kit.load_json()
            deps = ensure_deps(kit, work_dir, args.jobs, force_ffmpeg=(args.force and args.stage == "deps"))
        else:
            # Lightweight zstd source fetch only (for host nx_unpack / offline_shader_packer)
            zstd_dir = work_dir / "deps" / "zstd"
            if not (zstd_dir / "lib" / "zstd.h").is_file():
                override = _find_header_override("zstd", "lib/zstd.h")
                if override:
                    zstd_dir = override
                else:
                    _download_and_extract_tar(DEPS["zstd"]["url"], zstd_dir, "zstd")
            deps = {"zstd": zstd_dir}

    exefs_dir: Path | None = None
    romfs_bin: Path | None = None
    existing_cache: Path | None = None
    shader_pack: Path | None = None

    if game_raw and args.stage in ("all", "extract", "lift", "shaders", "package"):
        exefs_dir, romfs_bin, existing_cache = stage_extract(
            Path(game_raw),
            work_dir,
            keys_path=Path(args.keys).expanduser().resolve() if args.keys else None,
            zstd_src=deps["zstd"] if deps and "zstd" in deps else None,
            auto_venv=not args.no_auto_venv,
            force=args.force and args.stage in ("extract", "all"),
            allow_unknown=args.allow_unknown_build,
        )

    if args.stage in ("all", "lift"):
        assert exefs_dir is not None
        stage_lift(exefs_dir, gen_dir, work_dir, auto_venv=not args.no_auto_venv, force=args.force)

    if args.stage in ("all", "shaders") and not args.skip_shaders:
        assert exefs_dir is not None and romfs_bin is not None
        shader_pack = stage_shaders(
            exefs_dir,
            romfs_bin,
            work_dir,
            deps["zstd"] if deps and "zstd" in deps else None,
            args.jobs,
            existing_pack=Path(args.shaders_pack) if args.shaders_pack else None,
            existing_cache=existing_cache,
            force=args.force,
        )
    elif args.shaders_pack:
        shader_pack = Path(args.shaders_pack).expanduser().resolve()

    if args.stage in ("all", "runtime"):
        assert kit_data is not None and deps is not None
        stage_runtime(kit, kit_data, deps, work_dir, args.jobs, args.force)

    if args.stage in ("all", "game"):
        kit_data = kit_data or kit.load_json()
        stage_game(kit, kit_data, gen_dir, work_dir, args.game_jobs, args.force, args.game_opt)

    if args.stage in ("all", "link"):
        kit_data = kit_data or kit.load_json()
        assert deps is not None
        stage_link(kit, kit_data, deps, work_dir)

    if args.stage in ("all", "package"):
        app_dir, data_dir = stage_package(
            kit, work_dir, out_dir, args.model, profile_name,
            exefs_dir=exefs_dir, romfs_bin=romfs_bin, shader_pack=shader_pack,
        )
        elapsed = time.time() - t_start
        print(f"\n=== OdysseyPS5 build complete in {elapsed:.1f}s ===", flush=True)
        print(f"  1. Copy {app_dir}  ->  /data/homebrew/{TITLE_ID}  (on your PS5)", flush=True)
        if data_dir is not None:
            print(f"  2. Copy {data_dir}  ->  /data/odyssey-ps5  (on your PS5)", flush=True)
        if args.deploy:
            deploy_cmd = [
                sys.executable, "-u", str(ROOT / "ps5" / "deploy_ps5.py"),
                "--console", args.deploy,
                "--upload-dir", str(app_dir), f"/data/homebrew/{TITLE_ID}",
            ]
            if data_dir is not None:
                deploy_cmd += ["--upload-dir", str(data_dir), "/data/odyssey-ps5"]
            if args.launch:
                deploy_cmd += ["--launch", TITLE_ID]
            subprocess.run(deploy_cmd, check=True)


if __name__ == "__main__":
    main()
