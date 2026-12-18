"""SMOO-Plus's own log, for tests: the mod connects to a log server on port 3080 (src/server/logger.cpp; 3081-3082 too
in some builds) and writes its lines there. This listens on 127.0.0.1:3080-3082 and writes each connection to
<outdir>/conn-<n>-<port>-<HHMMSS>.log (one per client: two clients, two files; the lines start with the player name).
Usage: python3 tools/smoo/modlog.py <outdir>   (runs until killed)"""
import os
import socket
import sys
import threading
import time


def main():
    out = sys.argv[1]
    os.makedirs(out, exist_ok=True)
    count = [0]
    lock = threading.Lock()

    def serve(conn, path):
        with conn, open(path, 'ab', buffering=0) as f:
            while True:
                data = conn.recv(65536)
                if not data:
                    break
                f.write(data)

    def listen(port):
        s = socket.socket()
        s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        s.bind(('127.0.0.1', port))
        s.listen(8)
        while True:
            conn, _ = s.accept()
            with lock:
                count[0] += 1
                n = count[0]
            path = os.path.join(out, f'conn-{n}-{port}-{time.strftime("%H%M%S")}.log')
            threading.Thread(target=serve, args=(conn, path), daemon=True).start()

    for port in (3080, 3081, 3082):
        threading.Thread(target=listen, args=(port,), daemon=True).start()
    while True:
        time.sleep(3600)


if __name__ == '__main__':
    main()
