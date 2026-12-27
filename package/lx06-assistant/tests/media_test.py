#!/usr/bin/env python3
"""The stream player (src/media_player.c): the samples that reach the mixer, WAV as music servers send it."""
import ctypes as C
import http.server
import os
import re
import socket
import struct
import sys
import tempfile
import threading

lib = C.CDLL(sys.argv[1])
lib.media_player_new.restype = C.c_void_p
RATE = 44100
FRAMES = [((i * 7) % 30000 - 15000, (i * 13) % 30000 - 15000) for i in range(RATE)]  # one second
PCM16 = b"".join(struct.pack("<hh", *f) for f in FRAMES)


class Source(C.Structure):
    _fields_ = [("id", C.c_char * 33), ("uri", C.c_char * 513), ("title", C.c_char * 65)]


def wav(samples, bits=16, tag=1, size=None, extra=b"", tail=b""):
    align = 2 * bits // 8
    fmt = struct.pack("<HHLLHH", tag, 2, RATE, RATE * align, align, bits)
    size = len(samples) if size is None else size
    return (b"RIFF" + struct.pack("<L", 0xFFFFFFFF) + b"WAVE" + extra + b"fmt " + struct.pack("<L", 16) + fmt
            + b"data" + struct.pack("<L", size) + samples + tail)


wide = b"".join(b"\x5a" + struct.pack("<h", a) + b"\xa5" + struct.pack("<h", b) for a, b in FRAMES)
FILES = {
    "plain": wav(PCM16),
    "endless": wav(PCM16, size=0xFFFFFFFF),
    "wide": wav(wide, bits=24, tag=0xFFFE),
    "chunks": wav(PCM16, extra=b"LIST" + struct.pack("<L", 5) + b"INFOx\0", tail=b"LIST\x04\0\0\0junk"),
    "norange": wav(PCM16),
    "float": wav(PCM16, tag=3),
    "flac": b"fLaC" + PCM16,
    "cut": wav(PCM16)[:30],
}


class Web(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        name = self.path[1:]
        body = FILES[name]
        r = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        if name == "norange":
            r = None
        body = body[int(r[1]):int(r[2]) + 1 if r[2] else None] if r else body
        self.send_response(206 if r else 200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        try:
            self.wfile.write(body[:7])  # the header in pieces, frames split between reads
            self.wfile.flush()
            for i in range(7, len(body), 5001):
                self.wfile.write(body[i:i + 5001])
        except OSError:
            pass


web = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Web)
threading.Thread(target=web.serve_forever, daemon=True).start()
path = tempfile.mkdtemp() + "/sound.sock"
mixer = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
mixer.bind(path)
mixer.listen(1)
mixer.settimeout(10)
player = C.c_void_p(lib.media_player_new(path.encode()))


def play(name, start_ms=0):
    s = Source(b"x", f"http://127.0.0.1:{web.server_port}/{name}".encode(), b"t")
    assert lib.media_player_play(player, C.byref(s), start_ms, b"", b"") == 0
    c, _ = mixer.accept()
    c.settimeout(10)
    pcm, formats = b"", []
    while data := c.recv(100000):
        if data[:1] == b"F":
            formats.append(struct.unpack("<LB", data[1:]))
        elif data[:1] == b"P":
            pcm += data[1:]
        elif data[:1] == b"E":
            c.send(b"D" + data[1:].ljust(4, b"\0"))
    code = C.c_int(9)
    while not lib.media_player_reap(player, C.byref(code)):
        os.sched_yield()
    return code.value, formats, pcm


good = [(RATE, 2)]
for name in ("plain", "endless", "wide", "chunks"):
    code, formats, pcm = play(name)
    assert (code, formats) == (0, good) and pcm == PCM16, (name, code, formats, len(pcm))
for name in ("plain", "wide", "chunks", "norange"):
    code, formats, pcm = play(name, 500)
    if name == "wide":
        assert len(pcm) == len(PCM16) // 2
    assert (code, formats) == (0, good) and pcm == PCM16[RATE // 2 * 4:], ("seek", name, code, formats, len(pcm))
for name in ("float", "flac", "cut"):
    code, _, pcm = play(name)
    assert code == -1 and not pcm, (name, code, len(pcm))
print("media tests passed")
