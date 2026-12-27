"""Phone-side ATT client, with a fresh test keypair unrelated to the device credentials."""
import json
import socket
import subprocess
import sys
import tempfile
from pathlib import Path
from cryptography.hazmat.primitives import hashes, padding, serialization
from cryptography.hazmat.primitives.asymmetric import rsa, padding as rsa_padding
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes


def exchange(request, expected):
    sock.sendall(request)
    reply = sock.recv(64)
    assert reply == expected, (request[:3], reply[:5])


def notifications(handle):
    data = bytearray()
    for i in range(16):
        part = sock.recv(64)
        assert 5 <= len(part) <= 23 and part[:3] == bytes([0x1b, handle, 0])
        assert part[3] & 15 == i
        data.extend(part[4:])
        if part[3] >> 4 == i:
            return bytes(data)
    raise AssertionError('incomplete notifications')


def session():
    exchange(b'\x12\x03\0\0{"t":1}', b'\x13')
    sha = hashes.SHA1()
    key = private.decrypt(notifications(5), rsa_padding.OAEP(rsa_padding.MGF1(sha), sha, None))
    assert len(key) == 32
    return Cipher(algorithms.AES(key), modes.CBC(key[:16]))


def provision(obj):
    cipher = session()
    pad = padding.PKCS7(128).padder()
    data = pad.update(json.dumps(obj).encode()) + pad.finalize()
    enc = cipher.encryptor()
    data = enc.update(data) + enc.finalize()
    for i in range(0, len(data), 19):
        tag = ((len(data) - 1) // 19 << 4) | (i // 19)
        exchange(bytes([0x12, 18, 0, tag]) + data[i:i+19], b'\x13')
    dec = cipher.decryptor()
    reply = dec.update(notifications(20)) + dec.finalize()
    unpad = padding.PKCS7(128).unpadder()
    return json.loads(unpad.update(reply) + unpad.finalize())


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    private = rsa.generate_private_key(public_exponent=65537, key_size=2048)
    pub, wifi, bind = (root / name for name in ('pub', 'wifi', 'bind'))
    pub.write_bytes(private.public_key().public_bytes(serialization.Encoding.PEM,
                                                     serialization.PublicFormat.SubjectPublicKeyInfo))
    sock, peer = socket.socketpair(type=socket.SOCK_SEQPACKET)
    sock.settimeout(3)
    with sock, peer, subprocess.Popen([sys.argv[1], str(peer.fileno()), pub, wifi, bind],
                                     pass_fds=[peer.fileno()]) as proc:
        peer.close()
        uuid = bytes.fromhex('06050403020103000200010001bebe8c')
        exchange(bytes.fromhex('020002'), bytes.fromhex('031700'))
        exchange(bytes.fromhex('100100ffff0028'), bytes.fromhex('111401001500') + uuid)
        exchange(bytes.fromhex('08010015000328'), bytes.fromhex('0915020008030010') + uuid[1:])
        exchange(bytes.fromhex('0406000600'), bytes.fromhex('050106000229'))
        exchange(bytes.fromhex('12120000aa'), bytes.fromhex('0112120003'))
        for h in (6, 11, 21):
            exchange(bytes([0x12, h, 0, 1, 0]), b'\x13')
        exchange(b'\x12\x08\0\0', b'\x13')
        assert json.loads(notifications(10).rstrip(b'\0'))['hardware'] == 'LX06'
        session()
        exchange(bytes.fromhex('12120011aa'), bytes.fromhex('011212000d'))
        assert provision({'ssid': 'missing-bind'})['code'] != '0'
        assert not wifi.exists() and not bind.exists()
        cfg = dict(ssid='test wifi', password='pass word', uid='12345', k='example', c='cn')
        assert provision(cfg) == {'code': '0', 'did': '123456789'}
        assert proc.wait(3) == 0
        assert json.loads(bind.read_text()) == dict(uid='12345', bind_key='example', country_domain='cn', config_type='ble')
        assert 'ssid=' + cfg['ssid'].encode().hex() in wifi.read_text() and 'psk="pass word"' in wifi.read_text()
        assert all(f.stat().st_mode & 0o777 == 0o600 for f in (wifi, bind))
print('BLE Wi-Fi discovery, session, fragments, retry and configuration passed')
