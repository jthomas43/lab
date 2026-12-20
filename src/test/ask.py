#!/usr/bin/python3
"""ask.py SOCKET [SECONDS]: speak to the lab server's unix socket by hand.

Sends stdin, a frame per line, and prints what the server says until it has
been quiet for SECONDS (default 0.5) or closes. Exits 1 if it closed first.
"""
import socket
import sys

sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
sock.connect(sys.argv[1])
quiet = float(sys.argv[2]) if len(sys.argv) > 2 else 0.5

import threading

data, closed, sent = b"", False, threading.Event()
sock.settimeout(quiet)


def read():
    global data, closed
    while True:
        try:
            more = sock.recv(65536)
        except socket.timeout:
            if sent.is_set():
                return
            continue
        except OSError:
            more = b""
        if not more:
            closed = True
            return
        data += more


reader = threading.Thread(target=read)
reader.start()
for line in sys.stdin.buffer:
    try:
        sock.sendall(len(line).to_bytes(2, "big") + line)
    except OSError:
        break  # closed on us: the reader has what it said, if anything
sent.set()
reader.join()

while len(data) >= 2:
    size = int.from_bytes(data[:2], "big")
    sys.stdout.buffer.write(data[2 : 2 + size])
    data = data[2 + size :]
sys.exit(1 if closed else 0)
