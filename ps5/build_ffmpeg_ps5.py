#!/usr/bin/env python3
"""Cross-compile minimal static FFmpeg 7.1.1 (MP4/MOV + H.264/AAC/VP8/VP9 + swscale) for PS5."""
from __future__ import annotations

import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
KIT_ROOT = Path(os.environ.get("PS5_KIT_ROOT", str(Path.home() / "ps5-kit"))).resolve()
KIT_DIR = KIT_ROOT / "kit"
TOOLS_BIN = KIT_ROOT / "tools" / "bin"

SRC_DIR = Path(os.environ.get("ODYSSEY_FFMPEG_SRC", "/home/roydouek/smo/ffmpeg-build/ffmpeg-7.1.1")).resolve()
BUILD_DIR = ROOT / "build" / "ps5" / "ffmpeg" / "obj"
PREFIX_DIR = ROOT / "build" / "ps5" / "ffmpeg" / "install"


def main() -> None:
    if not (SRC_DIR / "configure").is_file():
        raise SystemExit(
            f"Missing FFmpeg source at {SRC_DIR}.\n"
            "Download ffmpeg-7.1.1.tar.xz and extract to /home/roydouek/smo/ffmpeg-build/ffmpeg-7.1.1"
        )

    kit_data = json.loads((KIT_DIR / "kit.json").read_text(encoding="utf-8"))
    tf = [s.replace("{kit}", str(KIT_DIR)) for s in kit_data["target_flags"]]
    # Remove C++-only include flag for C compilation
    c_tf = []
    skip_next = False
    for f in tf:
        if skip_next:
            skip_next = False
            continue
        if f == "-isystem" and False:
            pass
        c_tf.append(f)
    # Strip c++/v1 include pair cleanly
    clean_tf: list[str] = []
    i = 0
    while i < len(c_tf):
        if c_tf[i] == "-isystem" and i + 1 < len(c_tf) and "c++/v1" in c_tf[i + 1]:
            i += 2
            continue
        clean_tf.append(c_tf[i])
        i += 1

    cflags = " ".join(clean_tf + [
        "-march=znver2",
        "-O3",
        "-ffunction-sections",
        "-fdata-sections",
        "-fno-strict-aliasing",
        "-D__PROSPERO__",
        "-D_DEFAULT_SOURCE",
        "-D_BSD_SOURCE",
        "-g0",
    ])

    # Wrapper script for --cc so configure's link tests succeed against PS5 sysroot (or compile-only)
    BUILD_DIR.mkdir(parents=True, exist_ok=True)
    cc_wrap = BUILD_DIR / "ps5-cc.sh"
    ld_lld = TOOLS_BIN / "ld.lld"
    clang = TOOLS_BIN / "clang"
    # Note: configure runs compile+link probes; for link probes we pass --target + sysroot + -fuse-ld=lld + stubs
    # Actually FFmpeg's configure supports --cc with a wrapper that turns link tests into compile-only or links with lld!
    # Even simpler: check if clang can link trivial C test with libkernel + libc stub, or handle -c vs link cleanly.
    sdk_lib = KIT_DIR / "sdk" / "target" / "lib"
    kit_inputs = [s.replace("{kit}", str(KIT_DIR)) for s in kit_data["link"]["inputs"]]
    # Use real PS5 stub libs + kit inputs so configure link probes match real PS5 symbol availability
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
  exec "{clang}" {cflags} "$@"
fi
# Configure link probe: compile any .c inputs first, then link with ld.lld against real PS5 stubs
tmp_objs=()
for s in "${{srcs[@]}}"; do
  to="${{s}}.probe.o"
  "{clang}" {cflags} "${{extra_c[@]}}" -c "$s" -o "$to"
  tmp_objs+=("$to")
done
"{ld_lld}" -m elf_x86_64 -pie --allow-shlib-undefined --undefined-version -e main \\
  -o "${{out:-a.out}}" "${{objs[@]}}" "${{tmp_objs[@]}}" {probe_libs}
rm -f "${{tmp_objs[@]}}"
""",
        encoding="utf-8",
    )
    cc_wrap.chmod(0o755)

    ar = TOOLS_BIN / "llvm-ar"
    ranlib = TOOLS_BIN / "llvm-ranlib"
    nm = TOOLS_BIN / "llvm-nm"
    strip = TOOLS_BIN / "llvm-strip"
    if not ar.is_file():
        ar = Path(shutil.which("llvm-ar") or shutil.which("ar") or "ar")
    if not ranlib.is_file():
        ranlib = Path(shutil.which("llvm-ranlib") or shutil.which("ranlib") or "ranlib")
    if not strip.is_file():
        strip = Path(shutil.which("llvm-strip") or shutil.which("strip") or "true")

    cfg = [
        str(SRC_DIR / "configure"),
        f"--prefix={PREFIX_DIR}",
        "--enable-cross-compile",
        "--target-os=freebsd",
        "--arch=x86_64",
        f"--cc={cc_wrap}",
        f"--ar={ar}",
        f"--ranlib={ranlib}",
        f"--nm={nm}",
        f"--strip={strip}",
        "--enable-static",
        "--disable-shared",
        "--enable-pic",
        "--enable-pthreads",
        "--disable-programs",
        "--disable-doc",
        "--disable-debug",
        "--disable-everything",
        "--disable-network",
        "--disable-autodetect",
        "--disable-asm",
        "--disable-inline-asm",
        "--disable-zlib",
        "--disable-bzlib",
        "--disable-lzma",
        "--disable-iconv",
        "--disable-avdevice",
        "--disable-avfilter",
        "--disable-swresample",
        "--disable-postproc",
        "--enable-swscale",
        "--enable-demuxer=mov,matroska",
        "--enable-decoder=h264,aac,vp8,vp9,av1",
        "--enable-parser=h264,aac,vp8,vp9",
        "--enable-bsf=h264_mp4toannexb,aac_adtstoasc,vp9_superframe_split",
        "--enable-protocol=file",
    ]
    print("[ffmpeg-ps5] Configuring FFmpeg 7.1.1 for x86_64-sie-ps5 ...", flush=True)
    subprocess.run(cfg, cwd=str(BUILD_DIR), check=True)
    jobs = max(2, (os.cpu_count() or 4) - 2)
    print(f"[ffmpeg-ps5] Building with -j{jobs} ...", flush=True)
    subprocess.run(["make", f"-j{jobs}"], cwd=str(BUILD_DIR), check=True)
    subprocess.run(["make", "install"], cwd=str(BUILD_DIR), check=True)
    for lib in ("libavformat.a", "libavcodec.a", "libswscale.a", "libavutil.a"):
        p = PREFIX_DIR / "lib" / lib
        print(f"  {lib}: {p.stat().st_size // 1024} KiB", flush=True)
    print(f"[ffmpeg-ps5] Done! Installed to {PREFIX_DIR}", flush=True)


if __name__ == "__main__":
    main()
