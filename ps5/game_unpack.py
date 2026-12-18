#!/usr/bin/env python3
"""Unified game unpacker for OdysseyPS5.

Supports:
  - .nup   (decrypted Nintendo Unpacked Package — NO prod.keys required!)
           Streams RomFS directly into verified Switch romfs.bin without creating
           a 5+ GiB temporary unpacked folder.
  - .nsp / .nsz / .xci / .xcz (encrypted Switch dumps — requires --keys prod.keys)
           Uses the repository's built-in runtime/nxpkg.c + runtime/nxcrypto.c
           (AES-XTS/CTR + 6-level IVFC hash verification, no external hactool).
  - Extracted directory containing exefs/ + romfs.bin (or exefs/ + romfs/).

Can also be invoked directly for inspection/testing:
  python3 ps5/game_unpack.py <file.nup> --list
  python3 ps5/game_unpack.py <file.nup|.nsp|.xci|dir> --out <dir> [--keys prod.keys]
"""
from __future__ import annotations

import argparse
import io
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable, Iterator

ROOT = Path(__file__).resolve().parent.parent

ODYSSEY_TITLE_ID = 0x0100000000010000
ODYSSEY_V100_BUILD_ID = "3ca12dfaaf9c82da"

ZSTD_MAGIC = b"\x28\xb5\x2f\xfd"
ROMFS_EMPTY = 0xFFFFFFFF
ROMFS_DATA_START = 0x200


# ---------------------------------------------------------------------------
# Zstd compatibility (supports both `zstandard` PyPI pkg and Python 3.14 stdlib)
# ---------------------------------------------------------------------------

class _ZstdStream:
    """Thin streaming decompressor wrapper exposing .decompress(chunk) and .eof."""

    def __init__(self) -> None:
        try:
            import zstandard  # type: ignore

            self._impl = zstandard.ZstdDecompressor().decompressobj()
            self._err = zstandard.ZstdError
            self._mode = "zstandard"
        except ImportError:
            try:
                from compression import zstd as std_zstd  # type: ignore

                self._impl = std_zstd.ZstdDecompressor()
                self._err = std_zstd.ZstdError
                self._mode = "stdlib"
            except ImportError as exc:
                raise SystemExit(
                    "Reading zstd-compressed entries in a .nup requires the 'zstandard' Python package.\n"
                    "Install it with:  pip install zstandard  (or pip install -r requirements.txt)"
                ) from exc

    @property
    def eof(self) -> bool:
        return bool(getattr(self._impl, "eof", False))

    def decompress(self, data: bytes) -> bytes:
        try:
            return self._impl.decompress(data)
        except self._err as exc:
            raise _ZstdDecodeError(str(exc)) from exc


class _ZstdDecodeError(Exception):
    pass


def _zstd_frame_content_size(head: bytes) -> int | None:
    """Return declared uncompressed content size from a zstd frame header, or None."""
    if head[:4] != ZSTD_MAGIC or len(head) < 18:
        return None
    fhd = head[4]
    single = (fhd >> 5) & 1
    at = 5 + (0 if single else 1) + (0, 1, 2, 4)[fhd & 3]
    n = (1 if single else 0, 2, 4, 8)[fhd >> 6]
    if not n or at + n > len(head):
        return None
    size = int.from_bytes(head[at:at + n], "little")
    return size + 256 if n == 2 else size


# ---------------------------------------------------------------------------
# NUP (.nup) package reader
# ---------------------------------------------------------------------------

@dataclass(frozen=True)
class NupFileRecord:
    name_off: int
    name_len: int
    size: int
    data_off: int
    stored_size: int
    codec: int


class NupPackage:
    """Reader for decrypted Nintendo Unpacked Package (.nup) archives."""

    def __init__(self, path: str | Path) -> None:
        self.path = Path(path)
        self.f = self.path.open("rb")
        h = self.f.read(0x80)
        if len(h) != 0x80 or h[:4] != b"NUP\x01":
            self.f.close()
            raise SystemExit(f"{self.path}: not a valid .nup package (magic {h[:4]!r})")

        self.file_size = struct.unpack_from("<Q", h, 0x40)[0]
        physical = os.fstat(self.f.fileno()).st_size
        if self.file_size and physical < self.file_size:
            self.f.close()
            raise SystemExit(
                f"Incomplete .nup file: {self.path} is {physical >> 20} MiB, "
                f"but header declares {self.file_size >> 20} MiB."
            )

        t = self.f.read(0x30)
        if len(t) != 0x30 or t[:4] != b"TOC\x01":
            self.f.close()
            raise SystemExit(f"{self.path}: missing TOC header at 0x80")

        nt, nd, nf, soff, ssz = struct.unpack_from("<IQQQQ", t, 4)
        self.nd = nd
        self.nf = nf
        dirs_at = 0x80 + 0x30 + 0x40 * nt
        files_at = dirs_at + 24 * nd
        kids_at = files_at + 80 * nf
        strings_at = 0x80 + soff

        if strings_at + ssz > physical:
            self.f.close()
            raise SystemExit(f"{self.path}: TOC tables exceed file size")

        self.f.seek(0)
        meta = self.f.read(strings_at + ssz)
        self.strings = meta[strings_at:strings_at + ssz]

        self.titles: list[dict] = []
        for i in range(nt):
            o = 0xB0 + 0x40 * i
            tid, root, exefs, romfs, ver = struct.unpack_from("<QIIII", meta, o)
            self.titles.append({
                "index": i,
                "id": tid,
                "root": root,
                "exefs": exefs,
                "romfs": romfs,
                "version": ver,
            })

        self.dirs: list[tuple[int, int, int, int]] = [
            struct.unpack_from("<4I", meta, dirs_at + 24 * i) for i in range(nd)
        ]
        self.files: list[NupFileRecord] = []
        for i in range(nf):
            at = files_at + 80 * i
            no, nl, size, off, stored = struct.unpack_from("<IIQQQ", meta, at)
            codec = meta[at + 64]
            self.files.append(NupFileRecord(no, nl, size, off, stored, codec))

        nk = (strings_at - kids_at) // 4
        self.kids: tuple[int, ...] = struct.unpack_from(f"<{nk}I", meta, kids_at)

    def close(self) -> None:
        if self.f and not self.f.closed:
            self.f.close()

    def __enter__(self) -> "NupPackage":
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    def name_bytes(self, off: int, length: int) -> bytes:
        return self.strings[off:off + length]

    def name(self, off: int, length: int) -> str:
        return self.strings[off:off + length].decode("utf-8")

    def walk_files(self, dir_idx: int, prefix: str = "") -> Iterator[tuple[str, NupFileRecord]]:
        _, _, first, count = self.dirs[dir_idx]
        for child in self.kids[first:first + count]:
            if child < self.nd:
                cno, cnl = self.dirs[child][:2]
                yield from self.walk_files(child, prefix + self.name(cno, cnl) + "/")
            else:
                rec = self.files[child - self.nd]
                yield prefix + self.name(rec.name_off, rec.name_len), rec

    def _inner_is_zstd(self, rec: NupFileRecord) -> bool:
        self.f.seek(rec.data_off)
        d = _ZstdStream()
        try:
            out = d.decompress(self.f.read(min(rec.size, 1 << 20)))
            return out[:4] == ZSTD_MAGIC
        except _ZstdDecodeError:
            return False

    def is_packed(self, rec: NupFileRecord, fname: str = "") -> bool:
        """True if this .nup entry is wrapped in an outer zstd frame."""
        if rec.codec == 1:
            return True
        if rec.size == 0:
            return False
        if not fname:
            fname = self.name(rec.name_off, rec.name_len)
        self.f.seek(rec.data_off)
        head = self.f.read(18)
        if head[:4] != ZSTD_MAGIC:
            return False
        fcs = _zstd_frame_content_size(head)
        if fname.endswith(".zs") and (fcs is None or fcs == rec.size):
            return fcs == rec.size and self._inner_is_zstd(rec)
        if fcs is not None:
            return fcs == rec.size
        # Older dumper zstd frame without content size: probe decode length
        self.f.seek(rec.data_off)
        d = _ZstdStream()
        got = 0
        left = rec.size
        try:
            while left and got <= rec.size and not d.eof:
                chunk = self.f.read(min(left, 1 << 20))
                if not chunk:
                    break
                left -= len(chunk)
                got += len(d.decompress(chunk))
        except _ZstdDecodeError:
            return False
        return got == rec.size

    def read_bytes(self, rec: NupFileRecord, fname: str = "", max_bytes: int | None = None) -> bytes:
        buf = io.BytesIO()
        if max_bytes is None:
            self.copy_to(rec, buf, fname=fname)
            return buf.getvalue()
        # Fast prefix read (used for NSO build_id probe without reading a 30 MiB binary)
        packed = self.is_packed(rec, fname)
        self.f.seek(rec.data_off)
        if not packed:
            return self.f.read(min(rec.size, max_bytes))
        d = _ZstdStream()
        left = rec.stored_size if rec.codec == 1 else (rec.size + (1 << 16))
        out = bytearray()
        while left and len(out) < max_bytes and not d.eof:
            chunk = self.f.read(min(left, 1 << 16))
            if not chunk:
                break
            left -= len(chunk)
            try:
                out.extend(d.decompress(chunk))
            except _ZstdDecodeError:
                break
        return bytes(out[:max_bytes])

    def copy_to(
        self,
        rec: NupFileRecord,
        out_f,
        fname: str = "",
        on_bytes: Callable[[int], None] | None = None,
    ) -> None:
        packed = self.is_packed(rec, fname)
        self.f.seek(rec.data_off)
        if packed:
            left = rec.stored_size if rec.codec == 1 else (rec.size + (1 << 16))
            d = _ZstdStream()
            got = 0
            while left and not d.eof:
                chunk = self.f.read(min(left, 4 << 20))
                if not chunk:
                    break
                left -= len(chunk)
                try:
                    decoded = d.decompress(chunk)
                except _ZstdDecodeError:
                    break
                if decoded:
                    got += len(decoded)
                    if got > rec.size:
                        raise SystemExit(
                            f"{self.path}: compressed entry {fname!r} expanded past {rec.size} bytes"
                        )
                    out_f.write(decoded)
                    if on_bytes:
                        on_bytes(len(decoded))
            if got != rec.size:
                raise SystemExit(
                    f"{self.path}: compressed entry {fname!r} decoded {got} bytes, expected {rec.size}"
                )
            return

        left = rec.size
        while left:
            chunk = self.f.read(min(left, 4 << 20))
            if not chunk:
                raise SystemExit(f"{self.path}: unexpected EOF reading {fname!r} ({left} bytes left)")
            out_f.write(chunk)
            left -= len(chunk)
            if on_bytes:
                on_bytes(len(chunk))

    def title_main_build_id(self, title: dict) -> str | None:
        exefs_idx = title["exefs"]
        if exefs_idx == ROMFS_EMPTY or exefs_idx >= self.nd:
            return None
        for rel, rec in self.walk_files(exefs_idx):
            if rel == "main":
                hdr = self.read_bytes(rec, fname="main", max_bytes=0x60)
                if len(hdr) >= 0x48 and hdr[:4] == b"NSO0":
                    return hdr[0x40:0x48].hex()
                return None
        return None


# ---------------------------------------------------------------------------
# Pure-Python Switch RomFS writer (exact layout of runtime/romfs_build.c)
# ---------------------------------------------------------------------------

def _romfs_name_hash(parent_off: int, name_bytes: bytes) -> int:
    h = (parent_off ^ 123456789) & 0xFFFFFFFF
    for b in name_bytes:
        h = (((h >> 5) | (h << 27)) & 0xFFFFFFFF) ^ b
    return h


def _romfs_bucket_count(n: int) -> int:
    if n < 3:
        return 3
    if n < 19:
        return n | 1
    c = n
    while c % 2 == 0 or c % 3 == 0 or c % 5 == 0 or c % 7 == 0 or c % 11 == 0 or c % 13 == 0 or c % 17 == 0:
        c += 1
    return c


def _align4(x: int) -> int:
    return (x + 3) & ~3


def _align16(x: int) -> int:
    return (x + 15) & ~15


@dataclass
class _RFile:
    name: bytes
    size: int
    source: object  # Path or NupFileRecord
    parent: "_RDir"
    off: int = 0
    data_off: int = 0


@dataclass
class _RDir:
    name: bytes
    parent: "_RDir | None"
    dirs: list["_RDir"] = field(default_factory=list)
    files: list[_RFile] = field(default_factory=list)
    off: int = 0


def _flatten_romfs(root: _RDir) -> tuple[list[_RDir], list[_RFile]]:
    dirs: list[_RDir] = [root]
    files: list[_RFile] = []

    def walk(d: _RDir) -> None:
        files.extend(d.files)
        dirs.extend(d.dirs)
        for child in d.dirs:
            walk(child)

    walk(root)
    return dirs, files


def _write_romfs_image(
    root: _RDir,
    out_path: Path,
    stream_file: Callable[[_RFile, object, Callable[[int], None]], None],
    label: str = "extract",
) -> int:
    dirs, files = _flatten_romfs(root)
    if not files:
        raise SystemExit("RomFS tree contains no files")

    dsize = 0
    for d in dirs:
        d.off = dsize
        dsize += 0x18 + _align4(len(d.name))

    fsize = 0
    for f in files:
        f.off = fsize
        fsize += 0x20 + _align4(len(f.name))

    data_pos = 0
    total_bytes = 0
    for f in files:
        data_pos = _align16(data_pos)
        f.data_off = data_pos
        data_pos += f.size
        total_bytes += f.size

    nbd = _romfs_bucket_count(len(dirs))
    nbf = _romfs_bucket_count(len(files))
    dbuckets = [ROMFS_EMPTY] * nbd
    fbuckets = [ROMFS_EMPTY] * nbf

    dtab = bytearray(dsize)
    for d in dirs:
        parent_off = d.parent.off if d.parent is not None else 0
        sib_off = ROMFS_EMPTY
        if d.parent is not None:
            idx = d.parent.dirs.index(d)
            if idx + 1 < len(d.parent.dirs):
                sib_off = d.parent.dirs[idx + 1].off
        first_dir = d.dirs[0].off if d.dirs else ROMFS_EMPTY
        first_file = d.files[0].off if d.files else ROMFS_EMPTY
        h = _romfs_name_hash(parent_off, d.name) % nbd
        struct.pack_into("<6I", dtab, d.off, parent_off, sib_off, first_dir, first_file, dbuckets[h], len(d.name))
        dtab[d.off + 0x18:d.off + 0x18 + len(d.name)] = d.name
        dbuckets[h] = d.off

    ftab = bytearray(fsize)
    for f in files:
        parent_off = f.parent.off
        sib_off = ROMFS_EMPTY
        idx = f.parent.files.index(f)
        if idx + 1 < len(f.parent.files):
            sib_off = f.parent.files[idx + 1].off
        h = _romfs_name_hash(parent_off, f.name) % nbf
        struct.pack_into(
            "<IIQQII",
            ftab,
            f.off,
            parent_off,
            sib_off,
            f.data_off,
            f.size,
            fbuckets[h],
            len(f.name),
        )
        ftab[f.off + 0x20:f.off + 0x20 + len(f.name)] = f.name
        fbuckets[h] = f.off

    dhash_off = (ROMFS_DATA_START + data_pos + 3) & ~3
    dmeta_off = dhash_off + 4 * nbd
    fhash_off = dmeta_off + dsize
    fmeta_off = fhash_off + 4 * nbf

    hdr = bytearray(ROMFS_DATA_START)
    struct.pack_into(
        "<10Q",
        hdr,
        0,
        0x50,
        dhash_off,
        4 * nbd,
        dmeta_off,
        dsize,
        fhash_off,
        4 * nbf,
        fmeta_off,
        fsize,
        ROMFS_DATA_START,
    )

    out_path.parent.mkdir(parents=True, exist_ok=True)
    tmp_path = out_path.with_suffix(out_path.suffix + ".tmp")
    done_bytes = 0
    last_pct = -1
    t0 = time.time()

    def on_bytes(n: int) -> None:
        nonlocal done_bytes, last_pct
        done_bytes += n
        pct = int(done_bytes * 100 // total_bytes) if total_bytes else 100
        if pct >= last_pct + 5 or pct == 100:
            if pct != last_pct:
                dt = max(time.time() - t0, 0.01)
                rate = (done_bytes / (1024 * 1024)) / dt
                print(
                    f"\r[{label}] romfs.bin: {pct:3d}% ({done_bytes >> 20}/{total_bytes >> 20} MiB, {rate:.0f} MiB/s)",
                    end="",
                    flush=True,
                )
                last_pct = pct

    try:
        with tmp_path.open("wb") as out_f:
            out_f.write(hdr)
            pos = 0
            for f in files:
                if f.data_off > pos:
                    out_f.write(b"\x00" * (f.data_off - pos))
                stream_file(f, out_f, on_bytes)
                pos = f.data_off + f.size
            tail = dhash_off - ROMFS_DATA_START - pos
            if tail:
                out_f.write(b"\x00" * tail)
            out_f.write(struct.pack(f"<{nbd}I", *dbuckets))
            out_f.write(dtab)
            out_f.write(struct.pack(f"<{nbf}I", *fbuckets))
            out_f.write(ftab)
        os.replace(tmp_path, out_path)
    except Exception:
        tmp_path.unlink(missing_ok=True)
        raise

    print(
        f"\n[{label}] Wrote {out_path} ({len(files)} files, {len(dirs)} dirs, "
        f"{out_path.stat().st_size >> 20} MiB in {time.time() - t0:.1f}s)",
        flush=True,
    )
    return len(files)


def _nup_build_romfs_tree(nup: NupPackage, dir_idx: int, parent: _RDir | None, name: bytes) -> _RDir:
    node = _RDir(name=name, parent=parent)
    _, _, first, count = nup.dirs[dir_idx]
    for child in nup.kids[first:first + count]:
        if child < nup.nd:
            cno, cnl = nup.dirs[child][:2]
            cname = nup.name_bytes(cno, cnl)
            if cname.startswith(b"."):
                continue
            node.dirs.append(_nup_build_romfs_tree(nup, child, node, cname))
        else:
            rec = nup.files[child - nup.nd]
            fname = nup.name_bytes(rec.name_off, rec.name_len)
            if fname.startswith(b"."):
                continue
            node.files.append(_RFile(name=fname, size=rec.size, source=rec, parent=node))
    node.dirs.sort(key=lambda d: d.name)
    node.files.sort(key=lambda f: f.name)
    return node


def build_romfs_from_dir(romfs_dir: Path, out_path: Path) -> int:
    """Pack a loose romfs/ directory into a verified Switch romfs.bin."""
    def scan(p: Path, parent: _RDir | None, name: bytes) -> _RDir:
        node = _RDir(name=name, parent=parent)
        for entry in os.scandir(p):
            if entry.name.startswith("."):
                continue
            bname = entry.name.encode("utf-8")
            if entry.is_dir(follow_symlinks=True):
                node.dirs.append(scan(Path(entry.path), node, bname))
            elif entry.is_file(follow_symlinks=True):
                node.files.append(_RFile(name=bname, size=entry.stat().st_size, source=Path(entry.path), parent=node))
        node.dirs.sort(key=lambda d: d.name)
        node.files.sort(key=lambda f: f.name)
        return node

    root = scan(romfs_dir, None, b"")

    def copy_fs(rf: _RFile, out_f, on_bytes: Callable[[int], None]) -> None:
        src = rf.source
        assert isinstance(src, Path)
        with src.open("rb") as in_f:
            while True:
                chunk = in_f.read(4 << 20)
                if not chunk:
                    break
                out_f.write(chunk)
                on_bytes(len(chunk))

    return _write_romfs_image(root, out_path, copy_fs, label="romfs")


# ---------------------------------------------------------------------------
# NSO verification & high-level extractors
# ---------------------------------------------------------------------------

def read_nso_build_id(main_nso: Path) -> str | None:
    if not main_nso.is_file():
        return None
    with main_nso.open("rb") as f:
        hdr = f.read(0x48)
    if len(hdr) < 0x48 or hdr[:4] != b"NSO0":
        return None
    return hdr[0x40:0x48].hex()


def verify_odyssey_v100(exefs_dir: Path, allow_unknown: bool = False) -> str:
    main_nso = exefs_dir / "main"
    bid = read_nso_build_id(main_nso)
    if bid is None:
        raise SystemExit(f"Invalid or missing NSO binary: {main_nso}")
    if bid != ODYSSEY_V100_BUILD_ID and not allow_unknown:
        raise SystemExit(
            f"Unsupported Super Mario Odyssey build ID: {bid}\n"
            f"OdysseyPS5 requires v1.0.0 (build ID {ODYSSEY_V100_BUILD_ID}).\n"
            "Make sure you supplied the base v1.0.0 dump (not an update like v1.3.0)."
        )
    return bid


def extract_nup(
    nup_path: Path,
    out_dir: Path,
    *,
    force: bool = False,
    allow_unknown: bool = False,
) -> tuple[Path, Path]:
    """Extract ExeFS and stream RomFS directly to romfs.bin from a .nup file."""
    exefs_dir = out_dir / "exefs"
    romfs_bin = out_dir / "romfs.bin"
    stamp = out_dir / ".source.stamp"
    st = nup_path.stat()
    want_stamp = f"nup:{nup_path.resolve()}:{st.st_size}:{int(st.st_mtime)}\n"

    if (
        not force
        and (exefs_dir / "main").is_file()
        and romfs_bin.is_file()
        and stamp.is_file()
        and stamp.read_text(encoding="utf-8") == want_stamp
    ):
        bid = verify_odyssey_v100(exefs_dir, allow_unknown=allow_unknown)
        print(f"[extract] Reusing extracted .nup game data ({exefs_dir}, build {bid})", flush=True)
        return exefs_dir, romfs_bin

    print(f"[extract] Reading .nup package: {nup_path.name} ({st.st_size >> 20} MiB) ...", flush=True)
    with NupPackage(nup_path) as nup:
        candidates: list[tuple[dict, str | None]] = []
        chosen: dict | None = None
        for t in nup.titles:
            if t["exefs"] == ROMFS_EMPTY or t["romfs"] == ROMFS_EMPTY:
                continue
            bid = nup.title_main_build_id(t)
            candidates.append((t, bid))
            if bid == ODYSSEY_V100_BUILD_ID:
                chosen = t
                break

        if chosen is None:
            if allow_unknown and candidates:
                chosen = candidates[0][0]
            else:
                lines = [
                    f"Could not find Super Mario Odyssey v1.0.0 (build ID {ODYSSEY_V100_BUILD_ID}) in {nup_path.name}.",
                    "Titles present in this .nup:",
                ]
                for t, bid in candidates:
                    lines.append(
                        f"  title[{t['index']}]: id={t['id']:016x} ver={t['version']} main_build={bid or 'none'}"
                    )
                if not candidates:
                    lines.append("  (no titles with both ExeFS and RomFS)")
                raise SystemExit("\n".join(lines))

        print(
            f"[extract] Selected title[{chosen['index']}] id={chosen['id']:016x} "
            f"ver={chosen['version']} (Odyssey v1.0.0)",
            flush=True,
        )

        # 1. Extract ExeFS files
        exefs_dir.mkdir(parents=True, exist_ok=True)
        n_exefs = 0
        for rel, rec in nup.walk_files(chosen["exefs"]):
            dst = exefs_dir / rel
            dst.parent.mkdir(parents=True, exist_ok=True)
            with dst.open("wb") as out_f:
                nup.copy_to(rec, out_f, fname=rel)
            n_exefs += 1
        bid = verify_odyssey_v100(exefs_dir, allow_unknown=allow_unknown)
        print(f"[extract] Extracted {n_exefs} ExeFS files -> {exefs_dir} (build {bid})", flush=True)

        # 2. Stream RomFS directly into romfs.bin (no loose temp folder!)
        romfs_root = _nup_build_romfs_tree(nup, chosen["romfs"], None, b"")

        def stream_nup(rf: _RFile, out_f, on_bytes: Callable[[int], None]) -> None:
            rec = rf.source
            assert isinstance(rec, NupFileRecord)
            nup.copy_to(rec, out_f, fname=rf.name.decode("utf-8", errors="replace"), on_bytes=on_bytes)

        _write_romfs_image(romfs_root, romfs_bin, stream_nup, label="extract")

    stamp.write_text(want_stamp, encoding="utf-8")
    return exefs_dir, romfs_bin


def _build_nx_unpack_tool(work_dir: Path, zstd_src: Path | None = None) -> Path:
    cc = shutil.which("clang") or shutil.which("gcc") or shutil.which("cc")
    if not cc:
        raise SystemExit("No host C compiler (clang/gcc) found to build the .nsp/.xci unpacker.")

    tool_dir = work_dir / "tools"
    tool_dir.mkdir(parents=True, exist_ok=True)
    exe = tool_dir / "nx_unpack"
    srcs = [
        ROOT / "ps5" / "nx_unpack.c",
        ROOT / "runtime" / "nxpkg.c",
        ROOT / "runtime" / "nxcrypto.c",
    ]
    deps = srcs + [ROOT / "runtime" / "nxpkg.h", ROOT / "runtime" / "nxcrypto.h"]
    if exe.is_file() and all(exe.stat().st_mtime >= d.stat().st_mtime for d in deps):
        return exe

    # Locate host zstd (system, Homebrew, or bootstrapped zstd source tree)
    zc: list[str] = []
    zl: list[str] = []
    found_zstd = False
    with tempfile.TemporaryDirectory() as td:
        probe = Path(td) / "z.c"
        probe.write_text("#include <zstd.h>\nint main(void){return (int)ZSTD_versionNumber();}\n", encoding="utf-8")
        if subprocess.run([cc, str(probe), "-o", str(Path(td) / "z"), "-lzstd"], capture_output=True).returncode == 0:
            zl = ["-lzstd"]
            found_zstd = True

    if not found_zstd:
        for pre in ("/home/linuxbrew/.linuxbrew", os.path.expanduser("~/.linuxbrew"), "/opt/homebrew", "/usr/local"):
            inc = Path(pre) / "include"
            lib = Path(pre) / "lib" / "libzstd.a"
            if (inc / "zstd.h").is_file() and lib.is_file():
                zc = [f"-I{inc}"]
                zl = [str(lib)]
                found_zstd = True
                break

    if not found_zstd and zstd_src is not None:
        lib_dir = zstd_src / "lib" if (zstd_src / "lib").is_dir() else zstd_src
        z_objs: list[str] = []
        z_obj_dir = tool_dir / "zstd_obj"
        z_obj_dir.mkdir(parents=True, exist_ok=True)
        for sub in ("common", "decompress"):
            for s in sorted((lib_dir / sub).glob("*.c")):
                o = z_obj_dir / (s.stem + ".o")
                if not o.is_file():
                    subprocess.run(
                        [cc, "-O2", "-DZSTD_DISABLE_ASM=1", f"-I{lib_dir}", f"-I{lib_dir / 'common'}", "-c", str(s), "-o", str(o)],
                        check=True,
                    )
                z_objs.append(str(o))
        zc = [f"-I{lib_dir}"]
        zl = z_objs
        found_zstd = True

    if not found_zstd:
        raise SystemExit(
            "Host libzstd not found for building nx_unpack.\n"
            "Install libzstd-dev (Ubuntu/Debian: sudo apt install libzstd-dev) or let build.py fetch zstd."
        )

    cmd = [cc, "-O2", "-Wno-unused-function", f"-I{ROOT / 'runtime'}", *zc, *[str(s) for s in srcs], *zl, "-o", str(exe)]
    print("[extract] Building host Switch package unpacker (nx_unpack) ...", flush=True)
    subprocess.run(cmd, check=True)
    return exe


def extract_nxpkg(
    pkg_path: Path,
    keys_path: Path | None,
    out_dir: Path,
    work_dir: Path,
    *,
    zstd_src: Path | None = None,
    force: bool = False,
    allow_unknown: bool = False,
) -> tuple[Path, Path]:
    """Extract ExeFS + verified RomFS from .nsp/.nsz/.xci/.xcz using prod.keys."""
    exefs_dir = out_dir / "exefs"
    romfs_bin = out_dir / "romfs.bin"
    stamp = out_dir / ".source.stamp"
    st = pkg_path.stat()
    want_stamp = f"nxpkg:{pkg_path.resolve()}:{st.st_size}:{int(st.st_mtime)}\n"

    if (
        not force
        and (exefs_dir / "main").is_file()
        and romfs_bin.is_file()
        and stamp.is_file()
        and stamp.read_text(encoding="utf-8") == want_stamp
    ):
        bid = verify_odyssey_v100(exefs_dir, allow_unknown=allow_unknown)
        print(f"[extract] Reusing extracted {pkg_path.suffix} game data ({exefs_dir}, build {bid})", flush=True)
        return exefs_dir, romfs_bin

    if keys_path is None:
        # Auto-probe common locations next to the package or in ~/.switch
        for guess in (
            pkg_path.parent / "prod.keys",
            Path.home() / ".switch" / "prod.keys",
            ROOT / "prod.keys",
        ):
            if guess.is_file():
                keys_path = guess
                print(f"[extract] Auto-detected keys: {keys_path}", flush=True)
                break
    if keys_path is None or not keys_path.is_file():
        raise SystemExit(
            f"Extracting {pkg_path.name} ({pkg_path.suffix}) requires Switch keys (prod.keys).\n"
            "Pass --keys /path/to/prod.keys  (or use a decrypted .nup file, which needs no keys)."
        )

    exe = _build_nx_unpack_tool(work_dir, zstd_src=zstd_src)
    out_dir.mkdir(parents=True, exist_ok=True)
    subprocess.run([str(exe), str(pkg_path), str(keys_path), str(out_dir)], check=True)
    bid = verify_odyssey_v100(exefs_dir, allow_unknown=allow_unknown)
    print(f"[extract] Verified Odyssey build {bid}", flush=True)
    stamp.write_text(want_stamp, encoding="utf-8")
    return exefs_dir, romfs_bin


def prepare_game_input(
    game_path: Path,
    work_dir: Path,
    *,
    keys_path: Path | None = None,
    zstd_src: Path | None = None,
    force: bool = False,
    allow_unknown: bool = False,
) -> tuple[Path, Path, Path | None]:
    """Resolve any game input (.nup, .nsp/.nsz/.xci/.xcz, or folder) to (exefs_dir, romfs_bin, existing_cache_dir)."""
    game_path = game_path.expanduser().resolve()
    if not game_path.exists():
        raise SystemExit(f"Game input does not exist: {game_path}")

    out_dir = work_dir / "extracted"

    if game_path.is_file():
        ext = game_path.suffix.lower()
        if ext == ".nup":
            exefs_dir, romfs_bin = extract_nup(game_path, out_dir, force=force, allow_unknown=allow_unknown)
            return exefs_dir, romfs_bin, None
        if ext in (".nsp", ".nsz", ".xci", ".xcz"):
            exefs_dir, romfs_bin = extract_nxpkg(
                game_path, keys_path, out_dir, work_dir,
                zstd_src=zstd_src, force=force, allow_unknown=allow_unknown,
            )
            return exefs_dir, romfs_bin, None
        raise SystemExit(
            f"Unsupported game file format: {game_path.name}\n"
            "Supported inputs: .nup, .nsp, .nsz, .xci, .xcz, or an extracted folder."
        )

    # Directory input: accept either <dir>/{exefs, romfs.bin|romfs} or <dir>/extracted/{exefs, romfs.bin|romfs}
    base = game_path
    existing_cache: Path | None = None
    if (game_path / "extracted" / "exefs").is_dir():
        base = game_path / "extracted"
        if (game_path / "cache").is_dir():
            existing_cache = game_path / "cache"
    elif (game_path.parent / "cache").is_dir() and game_path.name == "extracted":
        existing_cache = game_path.parent / "cache"

    exefs_dir = base / "exefs"
    if not (exefs_dir / "main").is_file():
        # Maybe the user pointed directly at exefs/
        if (game_path / "main").is_file():
            exefs_dir = game_path
            base = game_path.parent
        else:
            raise SystemExit(
                f"Could not find exefs/main inside {game_path}.\n"
                "Pass a .nup / .nsp / .xci file, or a folder containing exefs/ and romfs.bin (or romfs/)."
            )

    bid = verify_odyssey_v100(exefs_dir, allow_unknown=allow_unknown)
    romfs_bin = base / "romfs.bin"
    if romfs_bin.is_file():
        print(f"[extract] Using pre-extracted folder: {exefs_dir} + {romfs_bin} (build {bid})", flush=True)
        return exefs_dir, romfs_bin, existing_cache

    romfs_dir = base / "romfs"
    if romfs_dir.is_dir():
        built_romfs = out_dir / "romfs.bin"
        if force or not built_romfs.is_file():
            print(f"[extract] Packing loose romfs/ folder -> {built_romfs} ...", flush=True)
            build_romfs_from_dir(romfs_dir, built_romfs)
        else:
            print(f"[extract] Reusing packed romfs.bin: {built_romfs}", flush=True)
        return exefs_dir, built_romfs, existing_cache

    raise SystemExit(
        f"Found {exefs_dir}, but neither romfs.bin nor romfs/ was found in {base}."
    )


def main() -> None:
    ap = argparse.ArgumentParser(description="Unpack Super Mario Odyssey (.nup/.nsp/.nsz/.xci/.xcz/dir) for OdysseyPS5.")
    ap.add_argument("game", help="Path to .nup, .nsp, .nsz, .xci, .xcz, or extracted folder")
    ap.add_argument("--list", action="store_true", help="List titles in a .nup file and exit")
    ap.add_argument("--out", default=str(ROOT / "build" / "ps5" / "extracted"), help="Output directory")
    ap.add_argument("--keys", help="Path to prod.keys (only for .nsp/.nsz/.xci/.xcz)")
    ap.add_argument("--force", action="store_true")
    ap.add_argument("--allow-unknown-build", action="store_true")
    args = ap.parse_args()

    p = Path(args.game).expanduser().resolve()
    if args.list:
        if p.suffix.lower() != ".nup":
            raise SystemExit("--list is only supported for .nup files.")
        with NupPackage(p) as nup:
            print(f"{p.name}: {len(nup.titles)} title(s), {nup.nd} dirs, {nup.nf} files")
            for t in nup.titles:
                bid = nup.title_main_build_id(t)
                mark = "  <-- Odyssey v1.0.0" if bid == ODYSSEY_V100_BUILD_ID else ""
                print(f"  [{t['index']}] title_id={t['id']:016x} ver={t['version']} build_id={bid or 'none'}{mark}")
        return

    out_dir = Path(args.out).resolve()
    work_dir = out_dir.parent
    prepare_game_input(
        p,
        work_dir,
        keys_path=Path(args.keys).resolve() if args.keys else None,
        force=args.force,
        allow_unknown=args.allow_unknown_build,
    )


if __name__ == "__main__":
    main()
