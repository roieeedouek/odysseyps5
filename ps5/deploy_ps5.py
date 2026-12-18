#!/usr/bin/env python3
"""OdysseyPS5 — Deploy game data, shaders, and PPSA99202 homebrew package to PS5 via PS5Upload MCP."""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import time
import urllib.request
from pathlib import Path

MCP_URL = "http://172.27.208.1:19113/mcp"
DEFAULT_CONSOLE = "10.0.0.20"


class Ps5Mcp:
    def __init__(self, url: str = MCP_URL, console: str = DEFAULT_CONSOLE):
        self.url = url
        self.console = console
        self.sid: str | None = None
        self.req_id = 0
        self._init()

    def _raw(self, method: str, params: dict | None = None, notify: bool = False):
        headers = {
            "Content-Type": "application/json",
            "Accept": "application/json, text/event-stream",
        }
        if self.sid:
            headers["Mcp-Session-Id"] = self.sid
        body: dict = {"jsonrpc": "2.0", "method": method}
        if not notify:
            self.req_id += 1
            body["id"] = self.req_id
        if params is not None:
            body["params"] = params
        req = urllib.request.Request(self.url, data=json.dumps(body).encode(), headers=headers)
        with urllib.request.urlopen(req, timeout=620) as resp:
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

    def _init(self) -> None:
        self._raw(
            "initialize",
            {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "odysseyps5-deploy", "version": "1.0"},
            },
        )
        self._raw("notifications/initialized", {}, notify=True)

    def call(self, tool: str, arguments: dict) -> dict:
        res = self._raw("tools/call", {"name": tool, "arguments": arguments})
        return (res.get("result") or {}).get("structuredContent") or res

    def upload(self, local_path: Path, remote_dest: str) -> None:
        unc = subprocess.check_output(["wslpath", "-w", str(local_path.resolve())], text=True).strip()
        t0 = time.time()
        sz_mb = local_path.stat().st_size / (1024 * 1024)
        print(f"[ps5] Uploading {local_path.name} ({sz_mb:.1f} MiB) -> {remote_dest} ...", flush=True)
        sc = self.call("upload_file", {"console": self.console, "src": unc, "dest": remote_dest})
        jid = sc.get("job_id")
        if not jid:
            print(f"[ps5]   immediate: {str(sc)[:200]}", flush=True)
            return
        while True:
            w = self.call("jobs_wait", {"job_id": jid, "timeout_s": 300})
            done = w.get("finished") or w.get("state") in ("done", "completed", "succeeded", "failed", "error", "cancelled")
            if done:
                dt = time.time() - t0
                rate = sz_mb / dt if dt > 0.05 else 0.0
                print(f"[ps5]   done in {dt:.1f}s ({rate:.1f} MiB/s)", flush=True)
                job = w.get("job") or {}
                if job.get("error"):
                    raise RuntimeError(f"Upload failed for {remote_dest}: {job.get('error')}")
                if remote_dest.endswith(".bin") or remote_dest.endswith(".prx"):
                    self.call("files_chmod", {"console": self.console, "path": remote_dest, "mode": "0777"})
                return

    def upload_dir(self, local_dir: Path, remote_root: str) -> None:
        for p in sorted(local_dir.rglob("*")):
            if p.is_file():
                rel = p.relative_to(local_dir).as_posix()
                self.upload(p, f"{remote_root.rstrip('/')}/{rel}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--console", default=DEFAULT_CONSOLE)
    ap.add_argument("--upload-file", nargs=2, metavar=("LOCAL", "REMOTE"), action="append", default=[])
    ap.add_argument("--upload-dir", nargs=2, metavar=("LOCAL_DIR", "REMOTE_DIR"), action="append", default=[])
    ap.add_argument("--launch", metavar="TITLE_ID")
    ap.add_argument("--stop", action="store_true")
    ap.add_argument("--read", metavar="REMOTE_PATH")
    args = ap.parse_args()

    mcp = Ps5Mcp(console=args.console)
    if args.stop:
        print(json.dumps(mcp.call("games_stop", {"console": args.console}), indent=2))
    for loc, rem in args.upload_file:
        mcp.upload(Path(loc), rem)
    for loc, rem in args.upload_dir:
        mcp.upload_dir(Path(loc), rem)
    if args.launch:
        print(json.dumps(mcp.call("games_launch", {"console": args.console, "title_id": args.launch}), indent=2))
    if args.read:
        print(json.dumps(mcp.call("files_read", {"console": args.console, "path": args.read}), indent=2))


if __name__ == "__main__":
    main()
