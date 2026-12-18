#!/usr/bin/env python3
"""Discord activity test without Discord (Windows): a stand-in for the Discord app's local pipe (\\\\.\\pipe\\discord-ipc-0)
answers the game's handshake with a READY of a chosen size, and the game must connect and send its activity.

Discord's READY carries the player's whole profile before the word READY: ~380 bytes for a plain profile, much more with an
avatar decoration, a nameplate or a server tag. 1.3.4 and older kept 511 bytes and failed without a word on long ones.

  python tools/test_discord.py --exe <SuperOdysseyRecomp.exe> --data-root <data> --save <save dir> [--sizes 380,2000,9000]

Each size: one start, until the activity of the title screen arrives (or 120 s). Pass: every size connected.
Needs a PC with no Discord running (the stand-in takes its pipe name).
"""
import argparse, ctypes, json, struct, sys, tempfile, threading, time
from ctypes import wintypes as w
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import regression  # noqa: E402

k32 = ctypes.WinDLL('kernel32', use_last_error=True)
k32.CreateNamedPipeW.restype = w.HANDLE
k32.CreateNamedPipeW.argtypes = [w.LPCWSTR, w.DWORD, w.DWORD, w.DWORD, w.DWORD, w.DWORD, w.DWORD, ctypes.c_void_p]
INVALID = w.HANDLE(-1).value


def standin(size, seen, stop):
    """Serves connections until stop is set; appends what the game sent to seen."""
    def rd(h, n):
        buf, got, data = ctypes.create_string_buffer(n), w.DWORD(0), b''
        while len(data) < n:
            if not k32.ReadFile(w.HANDLE(h), buf, n - len(data), ctypes.byref(got), None) or not got.value:
                return None
            data += buf.raw[:got.value]
        return data

    def wr(h, op, obj):
        body = json.dumps(obj, separators=(',', ':')).encode()
        frame = struct.pack('<II', op, len(body)) + body
        k32.WriteFile(w.HANDLE(h), frame, len(frame), ctypes.byref(w.DWORD(0)), None)

    while not stop.is_set():
        h = k32.CreateNamedPipeW(r'\\.\pipe\discord-ipc-0', 3, 0, 1, 1 << 16, 1 << 16, 0, None)
        if h == INVALID:
            seen.append(f'pipe not made (error {ctypes.get_last_error()}): is Discord running?')
            return
        k32.ConnectNamedPipe(w.HANDLE(h), None)
        if stop.is_set():
            k32.CloseHandle(w.HANDLE(h))
            return
        head = rd(h, 8)
        if head:
            op, n = struct.unpack('<II', head)
            seen.append(f'handshake: {(rd(h, n) or b"").decode(errors="replace")}')
            user = {'id': '100000000000000000', 'username': 'test', 'discriminator': '0', 'global_name': 'Test',
                    'avatar': '0' * 32, 'avatar_decoration_data': None, 'bot': False, 'flags': 0, 'premium_type': 0}
            ready = {'cmd': 'DISPATCH', 'data': {'v': 1, 'config': {'cdn_host': 'cdn.discordapp.com',
                     'api_endpoint': '//discord.com/api', 'environment': 'production'}, 'user': user}, 'evt': 'READY', 'nonce': None}
            base = len(json.dumps(ready, separators=(',', ':')))
            if size > base + 9:
                user['bio'] = 'x' * (size - base - 9)  # (the profile's own fields come before "evt":"READY")
            wr(h, 1, ready)
            while True:
                head = rd(h, 8)
                if not head:
                    break
                op, n = struct.unpack('<II', head)
                body = (rd(h, n) or b'').decode(errors='replace')
                seen.append(f'op {op}: {body}')
                try:
                    j = json.loads(body)
                    wr(h, 1, {'cmd': j.get('cmd'), 'data': j.get('args', {}).get('activity'), 'evt': None, 'nonce': j.get('nonce')})
                except ValueError:
                    pass
        k32.DisconnectNamedPipe(w.HANDLE(h))
        k32.CloseHandle(w.HANDLE(h))


def poke_pipe():
    """Unblocks a stand-in waiting in ConnectNamedPipe."""
    try:
        open(r'\\.\pipe\discord-ipc-0', 'rb').close()
    except OSError:
        pass


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--exe', type=Path, required=True)
    ap.add_argument('--data-root', type=Path, required=True)
    ap.add_argument('--save', type=Path, required=True)
    ap.add_argument('--sizes', default='380,2000,9000')
    a = ap.parse_args()
    out = Path(tempfile.mkdtemp(prefix='discord-test-'))
    ini = out / 'discord.ini'
    ini.write_text('discord_presence = 1\nskip_intro = 1\nvolume = 0\nconfig_at_start = 0\ncheck_updates = 0\n'
                   'window_mode = windowed\n', encoding='ascii')
    failed = 0
    for size in (int(s) for s in a.sizes.split(',')):
        seen, stop = [], threading.Event()
        t = threading.Thread(target=standin, args=(size, seen, stop), daemon=True)
        t.start()
        time.sleep(0.5)
        text, secs = regression.run_game(a.exe, out, f'discord-{size}', a.data_root, a.save,
                                         {'ODYSSEY_DISCORD': '1', 'ODYSSEY_SETTINGS': str(ini)},
                                         lambda log: 'SET_ACTIVITY' in ''.join(seen) or '[discord] activity:' in log, 120)
        stop.set()
        poke_pipe()
        t.join(5)
        sent = any('SET_ACTIVITY' in s for s in seen)
        lines = [l for l in text.splitlines() if l.startswith('[discord]')]
        print(f'READY of ~{size} bytes: {"PASS" if sent else "FAIL"} ({secs:.0f} s)')
        for l in lines[:4]:
            print('   ', l[:200])
        failed += not sent
    print(f'log folder: {out}')
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
