#!/usr/bin/env python3
"""OdysseyPS5 — PS5 hardware launch / log / telemetry / A-B benchmark harness (via PS5Upload MCP).

  ps5_bench.py --status                       console UI state + is PPSA99202 / eboot.bin running (pid, memory)
  ps5_bench.py --stop                         stop the running title (games_stop)
  ps5_bench.py --launch [--wait N]            launch, watch liveness for N s, then print the log tail
  ps5_bench.py --log [--tail N] [--save F]    read the game log, print the tail and a telemetry summary
  ps5_bench.py --set-env KEY=VAL [KEY=VAL..]  edit odyssey_env.txt on the console (KEY= or KEY=- removes a key)
  ps5_bench.py --show-env                     print odyssey_env.txt

Several actions can be combined and run in a fixed order: set-env, stop, launch, status, log
(e.g. `--set-env ODYSSEY_NO_GPL=1 --stop --launch --wait 60`).
"""
from __future__ import annotations

import argparse
import base64
import json
import re
import statistics
import sys
import time
import urllib.request
from pathlib import Path

MCP_URL = "http://172.27.208.1:19113/mcp"
DEFAULT_CONSOLE = "10.0.0.20"
TITLE_ID = "PPSA99202"
APP_DIR = f"/data/homebrew/{TITLE_ID}"
LOG_FILE = f"{APP_DIR}/logs/odyssey_ps5.log"
ENV_FILE = f"{APP_DIR}/odyssey_env.txt"
READ_CHUNK = 256 * 1024
EXE_NAMES = ("eboot.bin",)


class Ps5Mcp:
    """Minimal MCP-over-HTTP client (same pattern as deploy_ps5.py)."""

    def __init__(self, url: str = MCP_URL, console: str = DEFAULT_CONSOLE, timeout: float = 120):
        self.url, self.console, self.timeout = url, console, timeout
        self.sid: str | None = None
        self.req_id = 0
        self._raw("initialize", {"protocolVersion": "2024-11-05", "capabilities": {},
                                 "clientInfo": {"name": "odysseyps5-bench", "version": "1.0"}})
        self._raw("notifications/initialized", {}, notify=True)

    def _raw(self, method: str, params: dict | None = None, notify: bool = False) -> dict:
        headers = {"Content-Type": "application/json", "Accept": "application/json, text/event-stream"}
        if self.sid:
            headers["Mcp-Session-Id"] = self.sid
        body: dict = {"jsonrpc": "2.0", "method": method}
        if not notify:
            self.req_id += 1
            body["id"] = self.req_id
        if params is not None:
            body["params"] = params
        req = urllib.request.Request(self.url, data=json.dumps(body).encode(), headers=headers)
        with urllib.request.urlopen(req, timeout=self.timeout) as resp:
            self.sid = resp.headers.get("Mcp-Session-Id") or self.sid
            txt = resp.read().decode("utf-8", errors="replace").strip()
        if not txt:
            return {}
        if txt.startswith("{"):
            return json.loads(txt)
        for line in reversed(txt.splitlines()):
            if line.startswith("data: "):
                return json.loads(line[6:])
        return {"raw": txt}

    def call(self, tool: str, **args) -> dict:
        args.setdefault("console", self.console)
        res = self._raw("tools/call", {"name": tool, "arguments": args})
        r = res.get("result") or {}
        sc = r.get("structuredContent")
        if sc is None:
            txt = "".join(c.get("text", "") for c in r.get("content", []) if isinstance(c, dict))
            try:
                sc = json.loads(txt)
            except ValueError:
                sc = {"error": txt or res.get("error") or res}
        if r.get("isError") and "error" not in sc:
            sc = {"error": str(sc)}
        return sc

    # ---- file helpers -------------------------------------------------
    def stat(self, path: str) -> dict | None:
        r = self.call("files_stat", path=path)
        return None if r.get("error") else r

    def read_range(self, path: str, offset: int, n: int) -> bytes:
        r = self.call("files_read", path=path, offset=offset, max_bytes=min(n, READ_CHUNK))
        if r.get("error"):
            raise FileNotFoundError(str(r["error"]))
        if "text" in r and r.get("encoding") != "base64":
            return r["text"].encode("utf-8", errors="replace")
        return base64.b64decode(r.get("base64", ""))

    def read_file(self, path: str) -> bytes | None:
        """whole file (paged), or None if it doesn't exist"""
        st = self.stat(path)
        if st is None:
            return None
        size, off, out = int(st.get("size", 0)), 0, b""
        while off < size:
            b = self.read_range(path, off, size - off)
            if not b:
                break
            out += b
            off += len(b)
        return out

    def read_tail(self, path: str, nbytes: int = 2 * 1024 * 1024) -> bytes | None:
        st = self.stat(path)
        if st is None:
            return None
        size = int(st.get("size", 0))
        off, out = max(0, size - nbytes), b""
        while off + len(out) < size:
            b = self.read_range(path, off + len(out), size - off - len(out))
            if not b:
                break
            out += b
        if off:  # drop the partial first line
            out = out.split(b"\n", 1)[-1]
        return out

    def write_text(self, path: str, text: str) -> dict:
        return self.call("files_write", path=path, text=text)


# ---------------------------------------------------------------- status
def find_title_procs(mcp: Ps5Mcp) -> list[dict]:
    """processes of PPSA99202. Every PS5 game's process is called eboot.bin, so match on the title id;
    the name is only a fallback for an app process that reports no title id."""
    procs = mcp.call("processes_list").get("processes") or []
    return [p for p in procs
            if p.get("title_id") == TITLE_ID
            or (p.get("kind") == "app" and not p.get("title_id")
                and (str(p.get("name", "")).lower() in EXE_NAMES or str(p.get("comm", "")).lower() in EXE_NAMES))]


def cmd_status(mcp: Ps5Mcp) -> bool:
    ui = mcp.call("console_ui_state")
    if ui.get("error"):
        print(f"console_ui_state: ERROR {ui['error']}")
    else:
        fg = ui.get("foreground_user") or {}
        focus = ui.get("focus") or {}
        print(f"console {mcp.console}: home_screen={ui.get('home_screen')} "
              f"running_game={ui.get('running_game')} user={fg.get('name')}")
        print(f"  focus: title_id={focus.get('title_id')} pid={focus.get('pid')} app_id={focus.get('app_id')}")
    pl = mcp.call("processes_list")
    if pl.get("error"):
        print(f"processes_list: ERROR {pl['error']}")
        return False
    procs = pl.get("processes") or []
    apps = [p for p in procs if p.get("kind") == "app"]
    print(f"processes: {len(procs)} total, {len(apps)} app(s)")
    for p in apps:
        print(f"  app  pid={p.get('pid'):<5} {p.get('title_id') or '-':<10} {p.get('name'):<24} "
              f"{p.get('memory_mib')} MiB  threads={p.get('threads')}")
    ours = find_title_procs(mcp)
    if ours:
        for p in ours:
            print(f"{TITLE_ID}: RUNNING  pid={p.get('pid')} name={p.get('name')} "
                  f"mem={p.get('memory_mib')} MiB threads={p.get('threads')}")
    else:
        others = [p.get("title_id") for p in apps if p.get("title_id")]
        print(f"{TITLE_ID} / eboot.bin: not running" + (f" (another title is running: {', '.join(others)})" if others else ""))
    inst = mcp.call("games_installed")
    titles = inst.get("titles") or []
    mine = [t for t in titles if t.get("title_id") == TITLE_ID]
    print(f"{TITLE_ID} installed/registered: {'yes ' + str(mine[0].get('title_name') or '') if mine else 'no'}"
          if titles else f"{TITLE_ID} installed: unknown (games_installed returned nothing)")
    return bool(ours)


# ---------------------------------------------------------------- stop / launch
def cmd_stop(mcp: Ps5Mcp) -> None:
    if not find_title_procs(mcp):
        print(f"{TITLE_ID} is not running; nothing to stop")
        return
    r = mcp.call("games_stop", title_id=TITLE_ID)
    print(f"games_stop: {json.dumps(r)[:300]}")
    for _ in range(15):
        time.sleep(1)
        if not find_title_procs(mcp):
            print(f"{TITLE_ID} stopped")
            return
    print(f"WARNING: {TITLE_ID} still present after 15 s")


def print_tail(mcp: Ps5Mcp, n: int) -> None:
    data = mcp.read_tail(LOG_FILE)
    if data is None:
        print(f"[log] {LOG_FILE} does not exist (yet)")
        return
    lines = data.decode("utf-8", errors="replace").splitlines()
    print(f"[log] last {min(n, len(lines))} of {len(lines)} line(s) of {LOG_FILE}:")
    print("\n".join(lines[-n:]))


def cmd_launch(mcp: Ps5Mcp, wait: int, tail: int) -> bool:
    r = mcp.call("games_launch", title_id=TITLE_ID)
    print(f"games_launch: {json.dumps(r)[:300]}")
    if r.get("error"):
        return False
    t0, seen, alive = time.time(), False, False
    while time.time() - t0 < wait:
        time.sleep(2)
        ours = find_title_procs(mcp)
        alive = bool(ours)
        if alive and not seen:
            seen = True
            print(f"  +{time.time() - t0:5.1f}s process up: pid={ours[0].get('pid')} mem={ours[0].get('memory_mib')} MiB")
        elif seen and not alive:
            print(f"  +{time.time() - t0:5.1f}s process GONE (crash or clean exit)")
            break
    if alive:
        ours = find_title_procs(mcp)
        print(f"  +{time.time() - t0:5.1f}s still alive: pid={ours[0].get('pid')} mem={ours[0].get('memory_mib')} MiB")
    elif not seen:
        print(f"  process never appeared within {wait}s")
    print_tail(mcp, tail)
    return alive


# ---------------------------------------------------------------- log + telemetry
CATEGORIES = [
    ("boot",    re.compile(r"\bboot(ed|ing)?\b|startup|init(ialized)? (done|complete)|game (start|ready)|first frame", re.I)),
    ("display", re.compile(r"display|video ?out|resolution|\b\d{3,4}x\d{3,4}\b|\b(60|120)\s?hz\b|refresh|swapchain|vrr|hdr", re.I)),
    ("gpu",     re.compile(r"\bgpu\b|vulkan|vk_|gpl|pipeline|device|driver|queue family", re.I)),
    ("shader",  re.compile(r"shader|spirv|spv|glsl|pipeline cache|pack", re.I)),
    ("dmem",    re.compile(r"dmem|direct ?mem|vmem|heap|sceKernelAllocateDirectMemory|memory (used|usage)|\bmib\b|\bmb\b", re.I)),
    ("fps",     re.compile(r"\bfps\b|frame ?time|frametime|\bms/frame\b|frame_ms|pacing|present(ed)? \d+|interp", re.I)),
    ("error",   re.compile(r"\b(error|fail(ed|ure)?|fatal|abort|assert|crash|segv|sigsegv|sigabrt|panic|exception|unhandled|timeout|oom|out of memory|device lost)\b", re.I)),
]
# Benign lines that merely contain an error-ish word: "[am] ... (unhandled, ok)" (an HLE'd service command the game
# tolerates) and "[ipc] STUB ... -> ok" (a stubbed IPC call that answered success). Not counted as errors.
RE_BENIGN_ERR = re.compile(r"\(unhandled, ok\)|\bSTUB\b.*->\s*ok\b", re.I)
RE_FPS = re.compile(r"(\d+(?:\.\d+)?)\s*fps", re.I)
RE_MS = re.compile(r"(?:frame ?time|ms/frame|frame_ms|dt)\s*[=:]?\s*(\d+(?:\.\d+)?)\s*ms|(\d+(?:\.\d+)?)\s*ms/frame", re.I)
RE_MISS = re.compile(r"(?:shader )?(?:cache )?miss(?:es|ed)?\D{0,12}(\d+)|(\d+)\s*(?:shader )?(?:cache )?miss", re.I)
RE_PACK = re.compile(r"(\d+)\s*(?:shader )?packs?\b|packs?\D{0,12}(\d+)", re.I)
RE_TS = re.compile(r"^\s*\[?\s*(\d+(?:\.\d+)?)\s*\]?")


def summarize(text: str, max_per_cat: int = 6) -> None:
    lines = text.splitlines()
    print(f"\n== OdysseyPS5 telemetry summary ({len(lines)} log lines) ==")
    buckets: dict[str, list[str]] = {name: [] for name, _ in CATEGORIES}
    for ln in lines:
        for name, rx in CATEGORIES:
            if rx.search(ln):
                if name == "error" and RE_BENIGN_ERR.search(ln):
                    continue
                buckets[name].append(ln.strip())
    first_ts = last_ts = None
    for ln in lines:
        m = RE_TS.match(ln)
        if m:
            first_ts = float(m.group(1)) if first_ts is None else first_ts
            last_ts = float(m.group(1))
    if first_ts is not None and last_ts is not None and last_ts > first_ts:
        print(f"log timestamps: {first_ts:g} .. {last_ts:g} (span {last_ts - first_ts:.1f})")
    fps = [float(m.group(1)) for ln in buckets["fps"] for m in [RE_FPS.search(ln)] if m]
    fps = [f for f in fps if 0 < f < 1000]
    if fps:
        s = sorted(fps)
        print(f"FPS samples: n={len(fps)} mean={statistics.mean(fps):.1f} min={s[0]:.1f} "
              f"p5={s[max(0, int(len(s) * .05) - 0)]:.1f} median={statistics.median(fps):.1f} max={s[-1]:.1f} last={fps[-1]:.1f}")
    ms = []
    for ln in buckets["fps"]:
        m = RE_MS.search(ln)
        if m:
            ms.append(float(m.group(1) or m.group(2)))
    if ms:
        s = sorted(ms)
        print(f"frametime ms: n={len(ms)} mean={statistics.mean(ms):.2f} p50={statistics.median(ms):.2f} "
              f"p95={s[min(len(s) - 1, int(len(s) * .95))]:.2f} max={s[-1]:.2f}")
    misses = [int(next(g for g in m.groups() if g)) for ln in buckets["shader"] for m in [RE_MISS.search(ln)] if m]
    if misses:
        print(f"shader cache misses: last={misses[-1]} max={max(misses)} ({len(misses)} report line(s))")
    packs = [int(next(g for g in m.groups() if g)) for ln in buckets["shader"] for m in [RE_PACK.search(ln)] if m]
    if packs:
        print(f"shader packs: {packs[-1]} (last reported)")
    for name, _ in CATEGORIES:
        b = buckets[name]
        if not b:
            print(f"\n[{name}] (no matching lines)")
            continue
        shown = b if len(b) <= max_per_cat else b[:max_per_cat // 2] + ["..."] + b[-(max_per_cat - max_per_cat // 2):]
        print(f"\n[{name}] {len(b)} line(s)")
        for ln in shown:
            print(f"  {ln[:220]}")
    errs = buckets["error"]
    print(f"\nverdict: {'ERRORS/CRASH lines present: ' + str(len(errs)) if errs else 'no error/crash lines'}")


def cmd_log(mcp: Ps5Mcp, tail: int, save: str | None, summary: bool = True) -> None:
    data = mcp.read_file(LOG_FILE)
    if data is None:
        print(f"{LOG_FILE} does not exist (the game has not run yet, or logging is off)")
        return
    text = data.decode("utf-8", errors="replace")
    if save:
        Path(save).parent.mkdir(parents=True, exist_ok=True)
        Path(save).write_text(text)
        print(f"saved {len(data)} bytes -> {save}")
    lines = text.splitlines()
    print(f"-- tail: last {min(tail, len(lines))} of {len(lines)} lines --")
    print("\n".join(lines[-tail:]))
    if summary:
        summarize(text)


# ---------------------------------------------------------------- env
def parse_env(text: str) -> list[str]:
    return text.splitlines()


def cmd_set_env(mcp: Ps5Mcp, pairs: list[str]) -> None:
    updates: dict[str, str | None] = {}
    for p in pairs:
        if "=" not in p:
            raise SystemExit(f"--set-env expects KEY=VAL, got {p!r}")
        k, v = p.split("=", 1)
        k = k.strip()
        if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", k):
            raise SystemExit(f"bad env key {k!r}")
        updates[k] = None if v in ("", "-") else v.strip()
    old_b = mcp.read_file(ENV_FILE)
    old = (old_b or b"").decode("utf-8", errors="replace")
    out, done = [], set()
    for ln in old.splitlines():
        key = ln.split("=", 1)[0].strip() if "=" in ln and not ln.lstrip().startswith("#") else None
        if key in updates:
            if key not in done and updates[key] is not None:
                out.append(f"{key}={updates[key]}")
            done.add(key)
            continue
        out.append(ln)
    for k, v in updates.items():
        if k not in done and v is not None:
            out.append(f"{k}={v}")
    while out and not out[-1].strip():
        out.pop()
    new = "\n".join(out) + ("\n" if out else "")
    if new == old:
        print("odyssey_env.txt: no change")
        return
    if mcp.stat(APP_DIR) is None:
        raise SystemExit(f"{APP_DIR} does not exist on the console — deploy the package first (ps5/deploy_ps5.py)")
    r = mcp.write_text(ENV_FILE, new)
    if r.get("error"):
        raise SystemExit(f"write {ENV_FILE} failed: {r['error']}")
    olds, news = set(old.splitlines()), set(new.splitlines())
    for ln in old.splitlines():
        if ln not in news:
            print(f"  - {ln}")
    for ln in new.splitlines():
        if ln not in olds:
            print(f"  + {ln}")
    print(f"{ENV_FILE} written ({len(new)} bytes); restart the game for it to take effect")


def cmd_show_env(mcp: Ps5Mcp) -> None:
    b = mcp.read_file(ENV_FILE)
    print(f"# {ENV_FILE}" + ("" if b is not None else "  (does not exist)"))
    if b:
        sys.stdout.write(b.decode("utf-8", errors="replace"))


# ---------------------------------------------------------------- main
def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--console", default=DEFAULT_CONSOLE)
    ap.add_argument("--mcp-url", default=MCP_URL)
    ap.add_argument("--status", action="store_true", help="console UI state + process list for PPSA99202")
    ap.add_argument("--stop", action="store_true", help="stop the running title (games_stop)")
    ap.add_argument("--launch", action="store_true", help="launch PPSA99202, watch liveness, print log tail")
    ap.add_argument("--wait", type=int, default=30, metavar="N", help="seconds to watch after --launch (default 30)")
    ap.add_argument("--log", action="store_true", help="read the game log + telemetry summary")
    ap.add_argument("--tail", type=int, default=60, metavar="N", help="log lines to print (default 60)")
    ap.add_argument("--save", metavar="PATH", help="with --log: also save the full log locally")
    ap.add_argument("--no-summary", action="store_true", help="with --log: skip the telemetry summary")
    ap.add_argument("--set-env", nargs="+", metavar="KEY=VAL", help="update odyssey_env.txt (KEY= removes)")
    ap.add_argument("--show-env", action="store_true", help="print odyssey_env.txt")
    a = ap.parse_args()
    if not any((a.status, a.stop, a.launch, a.log, a.set_env, a.show_env)):
        ap.print_help()
        return 2
    try:
        mcp = Ps5Mcp(a.mcp_url, a.console)
    except OSError as e:
        print(f"cannot reach PS5Upload MCP at {a.mcp_url}: {e}", file=sys.stderr)
        return 1
    if a.set_env:
        cmd_set_env(mcp, a.set_env)
    if a.show_env:
        cmd_show_env(mcp)
    if a.stop:
        cmd_stop(mcp)
    if a.launch:
        cmd_launch(mcp, a.wait, a.tail)
    if a.status:
        cmd_status(mcp)
    if a.log:
        cmd_log(mcp, a.tail, a.save, not a.no_summary)
    return 0


if __name__ == "__main__":
    sys.exit(main())
