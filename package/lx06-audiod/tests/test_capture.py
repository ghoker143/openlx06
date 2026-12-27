"""After a late mute/unmute, the real capture loop must deliver the keyword and live audio: nothing for a suspect,
a new utterance when the wake word is said again during one, and only what the arbiter lets through."""
import os
import socket
import subprocess
import sys
import tempfile
import time


def drain(asr):
    pcm = bytearray()
    while chunk := asr.recv(8192):
        pcm.extend(chunk)
    return len(pcm) // 32  # ms


def replay(tmp):
    path = tmp + '/miot.sock'
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as server:
        server.bind(path)
        server.listen()
        server.settimeout(5)
        cmd = [sys.argv[1], '-s', tmp, '-i', '-', '-V', '', '-x', '', '-t', '320']
        with subprocess.Popen(cmd, env=dict(os.environ, LX06_MIOT_SOCK=path),
                              stdin=subprocess.PIPE, stdout=subprocess.PIPE) as p:
            def feed(blocks):
                p.stdin.write(bytes(384 * 8 * 4 * blocks))  # 8 ms per block
                p.stdin.flush()

            feed(3)
            bus, _ = server.accept()
            with bus, socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as asr:
                bus.settimeout(3)
                asr.settimeout(3)
                asr.connect(tmp + '/asr')
                for _ in range(3):
                    bus.recv(1024)  # registration, status and initial mute query
                feed(2500)  # longer than the maximum utterance
                for value in (b'true', b'false'):
                    bus.sendall(b'{"method":"local.mic_toggle"}')
                    feed(16)
                    assert value in bus.recv(1024)
                feed(240)  # just past the second wake
                first = drain(asr)
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as again:
                    again.settimeout(3)
                    again.connect(tmp + '/asr')
                    feed(100)
                    events, _ = p.communicate(timeout=5)
                    second = drain(again)
                assert p.returncode == 0, p.returncode
                kinds = [' '.join(e.split()[:2 if e.startswith('vad') else 1]) for e in events.decode().splitlines()
                         if not e.startswith('mute')]
                assert kinds == ['suspect', 'wakeup', 'wakeup', 'vad timeout'], events
                # 800 ms keyword pre-roll and what follows it, aligned to 8 ms blocks.
                assert 930 <= first <= 960, (events, first)
                assert 1100 <= second <= 1130, (events, second)


def arbiter(tmp, answer):
    """The first wake word goes to another speaker; the second is ours: the arbiter says so, or never answers."""
    cmd = [sys.argv[1], '-s', tmp, '-i', '-', '-V', '', '-x', '', '-t', '320']
    with subprocess.Popen(cmd, env=dict(os.environ, LX06_MIOT_SOCK=tmp + '/none'), stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE) as p, \
            socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as ev, \
            socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as asr:
        def feed(blocks):
            p.stdin.write(bytes(384 * 8 * 4 * blocks))
            p.stdin.flush()

        def expect(kind):
            line = lines.readline()
            assert line.split()[0] == kind, (line, kind)
            return line

        feed(3)
        for _ in range(100):
            try:
                ev.connect(tmp + '/event')
                break
            except (FileNotFoundError, ConnectionRefusedError):
                time.sleep(.02)
        ev.settimeout(3)
        asr.settimeout(3)
        asr.connect(tmp + '/asr')
        lines = ev.makefile()
        ev.sendall(b'arbiter on\n')
        feed(2752)  # just past the first wake at 2750 blocks
        expect('suspect')
        assert ' power=' in expect('heard')
        ev.sendall(b'lose\n')
        feed(2)
        expect('yield')
        feed(15)  # the second wake, at 2769
        expect('heard')
        if answer:
            ev.sendall(answer)
            feed(2)
        else:
            feed(60)
            asr.setblocking(False)
            try:
                raise AssertionError(asr.recv(100))
            except BlockingIOError:
                asr.settimeout(3)
            feed(20)
        assert ' power=' in expect('wakeup')
        feed(100)
        ms = drain(asr)
        # the keyword is not lost, however long the question took
        assert 1100 <= ms <= 1130 + (0 if answer else 610), ms
        p.stdin.close()
        assert p.wait(5) == 0


with tempfile.TemporaryDirectory() as tmp:
    replay(tmp)
for reply in b'win\n', None:
    with tempfile.TemporaryDirectory() as tmp:
        arbiter(tmp, reply)
print('audiod wake after mute/unmute, suspect, repeated wake, arbiter passed')
