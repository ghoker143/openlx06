#!/usr/bin/env python3
"""Plays the Mi Home side of Wi-Fi provisioning against lx06-oobe (as reversed from the stock miio_client).

usage: oobe_app.py PORT MODE [CURVE]
  MODE safe    hello, miIO.info, handshake 1/2, miIO.config_router_safe with extents
  MODE legacy  hello, miIO.config_router (parameters in clear)
  MODE badsign handshake, then config_router_safe with a wrong sign (must be refused)
Prints the token it learned (hex) on the last line.
"""
import base64, hashlib, hmac, json, os, socket, struct, sys

from cryptography.hazmat.primitives import hashes, padding
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.hazmat.primitives.ciphers import Cipher, algorithms, modes
from cryptography.hazmat.primitives.kdf.hkdf import HKDF
from cryptography.hazmat.primitives.serialization import Encoding, PublicFormat

port, mode = int(sys.argv[1]), sys.argv[2]
curve_suite = int(sys.argv[3]) if len(sys.argv) > 3 else 3
CURVE = {3: ec.SECP256R1, 4: ec.SECP384R1}[curve_suite]
s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
s.settimeout(5)
dev = ("127.0.0.1", port)


def fail(msg):
    print("FAIL:", msg)
    sys.exit(1)


def cbc(key, iv, data, enc):
    c = Cipher(algorithms.AES(key), modes.CBC(iv))
    if enc:
        p = padding.PKCS7(128).padder()
        data = p.update(data) + p.finalize()
        e = c.encryptor()
        return e.update(data) + e.finalize()
    d = c.decryptor()
    out = d.update(data) + d.finalize()
    u = padding.PKCS7(128).unpadder()
    return u.update(out) + u.finalize()


# hello: the token comes back in clear
s.sendto(b"\x21\x31\x00\x20" + b"\xff" * 28, dev)
r, _ = s.recvfrom(4096)
if len(r) != 32 or r[:4] != b"\x21\x31\x00\x20":
    fail("hello reply")
did_bytes, stamp, token = r[4:12], struct.unpack(">I", r[12:16])[0], r[16:32]
key = hashlib.md5(token).digest()
iv = hashlib.md5(key + token).digest()
mid = [0]


def rpc(method, params):
    mid[0] += 1
    body = cbc(key, iv, json.dumps({"id": mid[0], "method": method, "params": params}).encode(), True)
    hdr = b"\x21\x31" + struct.pack(">H", 32 + len(body)) + did_bytes + struct.pack(">I", stamp + 1)
    pkt = hdr + hashlib.md5(hdr + token + body).digest() + body
    s.sendto(pkt, dev)
    r, _ = s.recvfrom(8192)
    if r[:2] != b"\x21\x31" or struct.unpack(">H", r[2:4])[0] != len(r):
        fail("reply header")
    if hashlib.md5(r[:16] + token + r[32:]).digest() != r[16:32]:
        fail("reply checksum")
    m = json.loads(cbc(key, iv, r[32:], False).rstrip(b"\0"))
    if m.get("id") != mid[0]:
        fail("reply id")
    return m


def session(priv, peer_raw):
    peer = ec.EllipticCurvePublicKey.from_encoded_point(CURVE(), peer_raw)
    shared = priv.exchange(ec.ECDH(), peer)
    return HKDF(hashes.SHA256(), 16, token.hex().encode(), None).derive(shared)


def raw(pub):
    return pub.public_bytes(Encoding.X962, PublicFormat.UncompressedPoint)


cfg = {"ssid": "home \"net\" ü", "passwd": "pa\"ss word 1", "uid": 1234567, "bind_key": "BK0123456789",
       "country_domain": "cn", "tz": "Asia/Shanghai", "gmt_offset": 28800, "config_type": "app"}

if mode == "legacy":
    m = rpc("miIO.config_router", cfg)
    if m.get("result") != ["ok"]:
        fail("config_router: %s" % m)
    print(token.hex())
    sys.exit(0)

info = rpc("miIO.info", {})["result"]
if info.get("model") != "xiaomi.wifispeaker.lx06" or info.get("token") != token.hex():
    fail("miIO.info %s" % info)
h = rpc("miIO.handshake", {"type": 1})["result"]
if h["type"] != 1 or h["version"] != "1.2" or 0 not in h["ecdh"]["modes"] or curve_suite not in h["ecdh"]["curve_suites"] \
        or len(base64.b64decode(h["ecdh"]["random"])) != 16 or 1 not in h["ecdh"]["sign_suites"]:
    fail("handshake hello %s" % h)
app = ec.generate_private_key(CURVE())
e = rpc("miIO.handshake", {"type": 2, "ecdh": {"mode": 0, "curve_suite": curve_suite, "sign_suite": 1,
                                                "public_key": base64.b64encode(raw(app.public_key())).decode()}})
if "result" not in e:
    fail("handshake ecdh %s" % e)
e = e["result"]["ecdh"]
dev_pub = base64.b64decode(e["public_key"])
sk = session(app, dev_pub)
if not hmac.compare_digest(hmac.new(sk, dev_pub, hashlib.sha256).digest(), base64.b64decode(e["sign"])):
    fail("device sign")
ext = json.loads(cbc(sk, bytes(16), base64.b64decode(e["extent"]), False))
dev_ext = base64.b64decode(ext["public_key"])

main = dict(cfg)
extra = {"passwd_5g": "five-g-secret"}
ct = cbc(sk, bytes(16), json.dumps(main).encode(), True)
sign = hmac.new(sk, ct, hashlib.sha256).digest()
if mode == "badsign":
    sign = bytes(32)
app_ext = ec.generate_private_key(CURVE())
sk2 = session(app_ext, dev_ext)
ct2 = cbc(sk2, bytes(16), json.dumps(extra).encode(), True)
params = {"data": base64.b64encode(ct).decode(), "sign": base64.b64encode(sign).decode(),
          "extents": {"public_key": base64.b64encode(raw(app_ext.public_key())).decode(),
                      "data": base64.b64encode(ct2).decode(),
                      "sign": base64.b64encode(hmac.new(sk2, ct2, hashlib.sha256).digest()).decode()}}
m = rpc("miIO.config_router_safe", params)
if mode == "badsign":
    if "error" not in m:
        fail("bad sign accepted")
else:
    if m.get("result") != ["ok"]:
        fail("config_router_safe %s" % m)
print(token.hex())
