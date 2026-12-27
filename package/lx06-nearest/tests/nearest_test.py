"""lx06-nearest between a made-up audiod and a made-up stock speaker (heartbeat, ENet, mdspeech messages) on loopback."""
import ctypes as C
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

enet = C.CDLL(sys.argv[2])
GROUP = ('239.255.255.123', 10010)


class Address(C.Structure):
    _fields_ = [('host', C.c_uint32), ('port', C.c_uint16)]


class Packet(C.Structure):
    _fields_ = [('refs', C.c_size_t), ('flags', C.c_uint32), ('data', C.POINTER(C.c_ubyte)), ('len', C.c_size_t)]


class Event(C.Structure):
    _fields_ = [('type', C.c_int), ('peer', C.c_void_p), ('channel', C.c_uint8), ('data', C.c_uint32),
                ('packet', C.POINTER(Packet))]


for name in ('enet_host_create', 'enet_packet_create'):
    getattr(enet, name).restype = C.c_void_p
enet.enet_initialize()


def varint(n):
    out = b''
    while n > 127:
        out += bytes([n & 127 | 128])
        n >>= 7
    return out + bytes([n])


def pack(*fields):
    out = b''
    for i, v in fields:
        if isinstance(v, float):
            out += varint(i << 3 | 5) + struct.pack('<f', v)
        elif isinstance(v, int):
            out += varint(i << 3) + varint(v)
        else:
            v = v.encode() if isinstance(v, str) else v
            out += varint(i << 3 | 2) + varint(len(v)) + v
    return out


def unpack(b):
    out, i = {}, 0

    def number():
        nonlocal i
        n = shift = 0
        while True:
            c = b[i]
            i += 1
            n |= (c & 127) << shift
            shift += 7
            if c < 128:
                return n
    while i < len(b):
        tag = number()
        if tag & 7 == 0:
            v = number()
        elif tag & 7 == 2:
            n = number()
            v = b[i:i + n]
            i += n
        else:
            assert tag & 7 == 5, tag
            v = struct.unpack('<f', b[i:i + 4])[0]
            i += 4
        out[tag >> 3] = v
    return out


def message(kind, content, check=0):
    body = pack((1, pack((1, 'mispeech_x'), (2, '2.4.36'), (3, kind), (4, sum(content) + check))), (2, content))
    return b'mdspeech_protobuf_message'.ljust(0xa0, b'\0') + struct.pack('<I', len(body)) + body


class Stock:
    """The other speaker."""

    def __init__(self):
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
            s.bind(('127.0.0.1', 0))
            self.port = s.getsockname()[1]
        self.host = C.c_void_p(enet.enet_host_create(C.byref(Address(0, self.port)), 4, 2, 0, 0))
        assert self.host
        self.peer = None
        self.seen = []
        self.mcast = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.mcast.setsockopt(socket.IPPROTO_IP, socket.IP_MULTICAST_IF, socket.inet_aton('127.0.0.1'))

    def heartbeat(self, spoil=0):
        rest = struct.pack('<II', 2, 0x400000c2) + socket.inet_aton('127.0.0.1') + b'\x02\x01' + struct.pack('<H', self.port)
        self.mcast.sendto(b'\xc0\x11\x00' + struct.pack('<I', sum(rest) + spoil) + rest + bytes(25), GROUP)

    def poll(self, ms=5):
        e = Event()
        if enet.enet_host_service(self.host, C.byref(e), ms) <= 0:
            return
        if e.type == 1:
            self.peer = C.c_void_p(e.peer)
        elif e.type == 2:
            self.peer = None
        else:
            k = e.packet.contents
            raw = bytes(k.data[:k.len])
            enet.enet_packet_destroy(e.packet)
            size = struct.unpack('<I', raw[0xa0:0xa4])[0]
            assert raw[:26] == b'mdspeech_protobuf_message\0' and size == len(raw) - 0xa4
            msg = unpack(raw[0xa4:])
            head = unpack(msg[1])
            assert head[1] == b'mispeech_x' and head[4] == sum(msg[2])
            self.seen.append((head[3], unpack(msg[2])))

    def send(self, raw):
        p = C.c_void_p(enet.enet_packet_create(raw, C.c_size_t(len(raw)), 1))
        assert enet.enet_peer_send(self.peer, 0, p) == 0
        enet.enet_host_flush(self.host)

    def info(self, kind=4, mute=0):
        self.send(message(kind, pack((1, 'l05c'), (2, 'group7'), (3, 0), (4, 17), (5, 'horizon'), (6, 'sn1'), (9, mute),
                                     (14, '02:00:00:00:00:01'), (15, 123456789012))))

    def wake(self, power, **kw):
        self.send(message(1, pack((1, 0), (2, 17), (3, pack((1, power), (2, -30.0), (5, 33))), (5, 'sn1'), (8, 9)), **kw))


def main(tmp, killed):
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.bind(tmp + '/event')
    listener.listen()
    listener.settimeout(5)
    stock = Stock()
    log = open(tmp + '/log', 'w+')
    proc = subprocess.Popen([sys.argv[1], '-i', 'lo', '-e', tmp + '/event', '-w', '250', '-v'], stderr=log,
                            env=dict(os.environ, POWER_SAVE_LOG=tmp + '/ps'))
    audiod, _ = listener.accept()
    audiod.setblocking(False)
    got = bytearray()

    def wait(cond, what, seconds=4):
        end = time.monotonic() + seconds
        while not cond():
            assert proc.poll() is None and time.monotonic() < end, (what, stock.seen, bytes(got), open(tmp + '/log').read())
            stock.poll()
            try:
                got.extend(audiod.recv(100))
            except BlockingIOError:
                pass

    def sent(kind):
        return [c for k, c in stock.seen if k == kind]

    def power_save():
        return open(tmp + '/ps').read() if os.path.exists(tmp + '/ps') else ''

    def heard(power, before=None):
        """audiod hears the wake word; returns the answer and how long it took"""
        stock.seen.clear()
        got.clear()
        if before:
            before()
        start = time.monotonic()
        audiod.sendall(b'heard power=%.4f\n' % power)
        wait(lambda: b'win\n' in got or b'lose\n' in got, 'verdict')
        return got.decode().strip(), (time.monotonic() - start) * 1000

    try:
        # alone: nothing to wait for; a damaged heartbeat finds nobody
        stock.heartbeat(spoil=1)
        time.sleep(.3)
        stock.poll()
        assert not stock.peer
        assert power_save() == ''
        answer, ms = heard(1)
        assert answer == 'win' and ms < 100, (answer, ms)
        wait(lambda: power_save() == '0', 'power save off', .2)
        assert b'arbiter' not in got

        wait(lambda: power_save() == '01', 'power save on again', 1.2)
        audiod.sendall(b'suspect angle=1\nmute 0\n')
        for _ in range(3):              # a conversation keeps it off
            audiod.sendall(b'vad begin\n')
            until = time.monotonic() + .4
            while time.monotonic() < until:
                stock.poll()
        assert power_save() == '010', power_save()

        # found: it asks who we are and gets its own group and user back
        stock.heartbeat()
        wait(lambda: sent(3), 'query')
        got.clear()
        stock.info()
        stock.send(message(3, pack((1, 0))))
        wait(lambda: sent(4) and b'arbiter on\n' in got, 'device info')
        info = sent(4)[0]
        assert (info[2], info[4], info[15], info[14]) == (b'group7', 17, 123456789012, b'02:00:00:00:00:01'), info
        assert info[6].startswith(b'lx06os-') and info[9] == 0

        # nobody else heard it: answer after the wait, and tell the others
        answer, ms = heard(1.5)
        assert answer == 'win' and 240 <= ms < 400, (answer, ms)
        assert abs(unpack(sent(1)[0][3])[1] - 1.5) < 1e-3, stock.seen
        wait(lambda: sent(5), 'notification')

        # the other one is louder, having heard it earlier; then softer; no need to wait
        answer, ms = heard(1.5, lambda: (stock.wake(2.0), wait(lambda: sent(0x40), 'ack')))
        assert answer == 'lose' and ms < 100, (answer, ms)
        assert sent(0x40)[0][1] == 9 and not sent(5)
        answer, ms = heard(1.5, lambda: (stock.wake(1.0), wait(lambda: sent(0x40), 'ack')))
        assert answer == 'win' and ms < 100, (answer, ms)

        # it hears it later
        for power, expect in (2.0, 'lose'), (1.0, 'win'):
            stock.seen.clear()
            got.clear()
            audiod.sendall(b'heard power=1.5\n')
            wait(lambda: sent(1), 'our wakeup')
            assert not got, got
            stock.wake(power)
            wait(lambda: got, 'late verdict', .15)
            assert got == expect.encode() + b'\n', got

        # it says that it answers
        stock.seen.clear()
        got.clear()
        audiod.sendall(b'heard power=1.5\n')
        wait(lambda: sent(1), 'our wakeup')
        stock.send(message(5, pack((1, 1), (2, 'sn1'))))
        wait(lambda: got == b'lose\n', 'notified', .15)

        # rubbish is ignored
        stock.wake(9.0, check=1)
        stock.send(b'mdspeech_protobuf_message'.ljust(0xa0, b'\0') + b'\xff\xff\xff\xff')
        stock.send(b'x')
        stock.send(message(1, pack((3, b'\x0d\x00'), (8, 1)) + b'\x1a\x7f'))
        stock.send(message(1, pack((3, pack((1, float('nan')))),)))
        answer, ms = heard(1.5)
        assert answer == 'win' and ms >= 240, (answer, ms)

        # our microphone mute is passed on; a muted speaker is not waited for
        audiod.sendall(b'mute 1\n')
        wait(lambda: sent(6), 'mute')
        assert sent(6)[0][9] == 1
        got.clear()
        stock.info(6, mute=1)
        wait(lambda: b'arbiter off\n' in got, 'muted peer')
        stock.info(6, mute=0)
        wait(lambda: b'arbiter on\n' in got, 'unmuted peer')

        # it goes away
        got.clear()
        enet.enet_peer_disconnect_now(stock.peer, 0)
        enet.enet_host_flush(stock.host)
        wait(lambda: b'arbiter off\n' in got, 'gone')
        answer, ms = heard(1)
        assert ms < 100
        # and returns
        stock.heartbeat()
        wait(lambda: stock.peer, 'reconnect')
        audiod.sendall(b'vad end\n')
        wait(lambda: power_save().endswith('0'), 'power save off')
    finally:
        proc.kill() if killed else proc.terminate()
        rc = proc.wait(5)
        log.flush()
    assert rc == (-9 if killed else 0), open(tmp + '/log').read()
    end = time.monotonic() + 2
    while not power_save().endswith('1'):       # on again however it ended
        assert time.monotonic() < end, power_save()
        time.sleep(.01)


for killed in False, True:
    with tempfile.TemporaryDirectory() as tmp:
        main(tmp, killed)
print('nearest speaker: discovery, comparison, timing, mute, loss, power save passed')
