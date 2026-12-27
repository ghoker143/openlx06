#!/usr/bin/env python3
"""lx06-dlna as a control point meets it: the real renderer on the real lx06-assistant and lx06-sound (ALSA null
device), against a fake gateway and music server."""
import html
import http.server
import json
import os
import queue
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request

DLNA, ASSISTANT, SOUND = sys.argv[1:4]
FRAME = bytes([0xFF, 0xFB, 0x90, 0xC0]) + bytes(413)  # 128 kbit/s, 44.1 kHz: 26 ms of silence
asked = queue.Queue()


class Music(http.server.BaseHTTPRequestHandler):
    """/<seconds>/<name>; "cut" closes the connection halfway, once."""
    cut = {"cut"}

    def log_message(self, *_):
        pass

    def do_GET(self):
        seconds, name = self.path.strip("/").split("/")
        if name == "bad":
            return self.send_error(404)
        body = FRAME * int(float(seconds) / 0.02612)
        r = re.match(r"bytes=(\d+)-(\d*)", self.headers.get("Range", ""))
        a = int(r[1]) if r else 0
        b = min(int(r[2]) + 1 if r and r[2] else len(body), len(body))
        if not (r and r[2]):
            asked.put((name, a))
        self.send_response(206 if r else 200)
        self.send_header("Content-Length", str(b - a))
        self.end_headers()
        part = body[a:b]
        if name in self.cut and not (r and r[2]):
            self.cut.discard(name)
            part = part[: len(part) // 2]
        try:
            for i in range(0, len(part), 1672):  # the null device has no clock: 0.1 s of music every 0.1 s
                self.wfile.write(part[i:i + 1672])
                if not (r and r[2]):
                    time.sleep(0.1)
        except OSError:
            pass
        self.close_connection = True


class Notify(http.server.BaseHTTPRequestHandler):
    got = queue.Queue()

    def log_message(self, *_):
        pass

    def do_NOTIFY(self):
        body = self.rfile.read(int(self.headers["Content-Length"])).decode()
        Notify.got.put((self.path, self.headers["SID"], int(self.headers["SEQ"]), html.unescape(body)))
        self.send_response(200)
        self.end_headers()


def web(handler):
    s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return f"http://127.0.0.1:{s.server_port}"


class Gateway:
    def __init__(self, path):
        self.volume, self.mute, self.clients = 30, False, []
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        srv.bind(path)
        srv.listen(8)

        def client(c):
            self.clients.append(c)
            while data := c.recv(65536):
                m = json.loads(data)
                p = m.get("params", {})
                if m["method"] == "local.status":
                    r = {"did": "1", "cloud": "online"}
                elif m["method"] == "local.places":
                    r = [{"did": "1", "name": "书房 <音箱>", "room": "书房"}]
                elif m["method"] == "local.device_get":
                    r = {"value": self.volume if p["piid"] == 1 else self.mute}
                elif m["method"] == "local.device_set":
                    if p["piid"] == 1:
                        self.volume = p["value"]
                    else:
                        self.mute = p["value"]
                    r = "ok"
                else:
                    continue
                c.send(json.dumps({"id": m["id"], "result": r}).encode())
            self.clients.remove(c)

        def accept():
            while True:
                threading.Thread(target=client, args=(srv.accept()[0],), daemon=True).start()

        threading.Thread(target=accept, daemon=True).start()

    def send(self, **m):
        for c in list(self.clients):
            c.send(json.dumps(m).encode())


def main():
    root = tempfile.mkdtemp()
    run = root + "/run"
    os.mkdir(run)
    gateway = Gateway(run + "/miot.sock")
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        port = s.getsockname()[1]
    with open(root + "/assistant.conf", "w") as f:
        f.write(f"backend = wyoming\nwyoming.asr = 127.0.0.1:1\naudio.socket = {run}/sound.sock\nmiot.socket = {run}/miot.sock\n"
                f"assistant.socket = {run}/assistant.sock\nassistant.allow_uid = {os.getuid()}\naudiod.dir = {root}\n"
                f"hook.dir = {root}/hooks\nwake.sound = chime\nvolume.sound = none\not.enable = 0\n")
    log = open(root + "/log", "w")
    env = dict(os.environ, LX06_RUN=run, LX06_DLNA_PORT=str(port), LX06_DLNA_MAC="00:11:22:33:44:55", LX06_DLNA_IP="127.0.0.1")
    jobs = [subprocess.Popen([SOUND, "-d", "null", "-s", run + "/sound.sock"], stdout=log, stderr=log)]
    while not os.path.exists(run + "/sound.sock"):
        assert jobs[0].poll() is None, "sound"
        time.sleep(0.02)
    jobs += [subprocess.Popen(c, env=env, stdout=log, stderr=log) for c in ([ASSISTANT, "-c", root + "/assistant.conf"], [DLNA])]
    base = f"http://127.0.0.1:{port}"
    try:
        check(base, gateway, run)
    except BaseException:
        print(open(root + "/log").read()[-4000:])
        raise
    finally:
        for j in jobs:
            j.kill()


def check(base, gateway, run):
    def get(path):
        return urllib.request.urlopen(base + path, timeout=5).read().decode()

    def soap(action, service="AVTransport", fail=None, **args):
        body = "".join(f"<{k}>{html.escape(str(v))}</{k}>" for k, v in {"InstanceID": 0, **args}.items())
        r = urllib.request.Request(
            f"{base}/control/{service}",
            f'<?xml version="1.0"?><s:Envelope xmlns:s="http://schemas.xmlsoap.org/soap/envelope/"><s:Body>'
            f'<u:{action} xmlns:u="urn:schemas-upnp-org:service:{service}:1">{body}</u:{action}></s:Body></s:Envelope>'.encode(),
            {"SOAPACTION": f'"urn:schemas-upnp-org:service:{service}:1#{action}"', "Content-Type": "text/xml"})
        try:
            t = urllib.request.urlopen(r, timeout=8).read().decode()
            assert fail is None, (action, t)
        except urllib.error.HTTPError as e:
            t = e.read().decode()
            assert e.code == 500 and f"<errorCode>{fail}</errorCode>" in t, (action, e.code, t)
        return {k: html.unescape(v) for k, v in re.findall(r"<(\w+)>([^<]*)</\1>", t)}

    def state():
        return soap("GetTransportInfo")["CurrentTransportState"]

    def seconds():
        h, m, s = soap("GetPositionInfo")["RelTime"].split(":")
        return int(h) * 3600 + int(m) * 60 + int(s)

    def until(want, what, t=8):
        end = time.time() + t
        while time.time() < end:
            if want():
                return
            time.sleep(0.05)
        raise AssertionError((what, state()))

    def request(method, path, **headers):
        try:
            r = urllib.request.urlopen(urllib.request.Request(base + path, method=method, headers=headers), timeout=5)
            return r.status, r.headers
        except urllib.error.HTTPError as e:
            return e.code, e.headers

    def event(text, t=5):
        end = time.time() + t
        while True:
            path, _, n, body = Notify.got.get(timeout=max(0.01, end - time.time()))
            if text in html.unescape(body):
                return n

    def local(**m):
        c = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        c.connect(run + "/assistant.sock")
        c.send(json.dumps(m).encode())
        return json.loads(c.recv(65536))

    def play(url, title="t", duration=""):
        meta = (f'<DIDL-Lite xmlns="urn:schemas-upnp-org:metadata-1-0/DIDL-Lite/" xmlns:dc="http://purl.org/dc/elements/1.1/"><item>'
                f'<dc:title>{title}</dc:title><res {duration}>{url}</res></item></DIDL-Lite>')
        soap("Stop")
        soap("SetAVTransportURI", CurrentURI=url, CurrentURIMetaData=meta)
        assert state() == "STOPPED"
        soap("Play", Speed=1)

    for _ in range(100):
        try:
            d = get("/device.xml")
            break
        except OSError:
            time.sleep(0.1)
    assert "<friendlyName>书房 &lt;音箱&gt;</friendlyName>" in d
    for s in ("AVTransport", "RenderingControl", "ConnectionManager"):
        assert f"/control/{s}" in d and "<scpd" in get(f"/{s}.xml")
    while not os.path.exists(run + "/assistant.sock"):
        time.sleep(0.05)

    # discovery
    c = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    c.settimeout(3)
    c.sendto(b'M-SEARCH * HTTP/1.1\r\nHOST: 239.255.255.250:1900\r\nMAN: "ssdp:discover"\r\nMX: 1\r\n'
             b"ST: urn:schemas-upnp-org:device:MediaRenderer:1\r\n\r\n", ("127.0.0.1", 1900))
    answer = c.recv(2048).decode()
    assert f"LOCATION: {base}/device.xml" in answer, answer

    # nothing to play
    assert state() == "NO_MEDIA_PRESENT"
    soap("Play", fail=702)
    soap("Nonsense", fail=401)
    soap("SetAVTransportURI", fail=716, CurrentURI="file:///etc/passwd")
    assert request("POST", "/control/AVTransport")[0] == 400  # what a web page could send

    # events, only to whoever asks
    me = web(Notify)
    assert request("SUBSCRIBE", "/event/AVTransport", CALLBACK="<http://192.0.2.1/x>", NT="upnp:event")[0] == 412
    code, h = request("SUBSCRIBE", "/event/AVTransport", CALLBACK=f"<{me}/avt>", NT="upnp:event", TIMEOUT="Second-300")
    assert code == 200 and h["SID"] and h["TIMEOUT"]
    assert event('TransportState val="NO_MEDIA_PRESENT"') == 0
    assert request("SUBSCRIBE", "/event/AVTransport", SID=h["SID"], TIMEOUT="Second-300")[0] == 200
    assert request("SUBSCRIBE", "/event/AVTransport", SID="uuid:nobody")[0] == 412
    assert request("SUBSCRIBE", "/event/RenderingControl", CALLBACK=f"<{me}/rc>", NT="upnp:event")[0] == 200
    event('Volume channel="Master" val="30"')

    # play, position, pause by the control point and by the speaker's key
    music = web(Music)
    play(f"{music}/60/a?x=1&y=2", "A &amp; B", 'duration="0:01:00.000"')
    until(lambda: state() == "PLAYING", "plays")
    event('TransportState val="PLAYING"')
    assert local(op="status")["media"]["title"] == "A & B"
    assert soap("GetPositionInfo")["TrackDuration"] == "0:01:00"
    until(lambda: seconds() >= 1, "moves on")
    soap("Pause")
    until(lambda: state() == "PAUSED_PLAYBACK", "paused")
    event('TransportState val="PAUSED_PLAYBACK"')
    at = seconds()
    time.sleep(1.2)
    assert seconds() == at
    soap("Play", Speed=1)
    until(lambda: state() == "PLAYING", "goes on")
    gateway.send(method="local.play_toggle")
    event('TransportState val="PAUSED_PLAYBACK"')
    gateway.send(method="local.play_toggle")
    event('TransportState val="PLAYING"')

    # seek, while playing and while paused
    soap("Seek", Unit="REL_TIME", Target="0:00:30")
    until(lambda: state() == "PLAYING" and 29 <= seconds() <= 32, "seeks")
    soap("Pause")
    until(lambda: state() == "PAUSED_PLAYBACK", "paused again")
    soap("Seek", Unit="REL_TIME", Target="0:00:10")
    soap("Play", Speed=1)
    until(lambda: state() == "PLAYING" and 9 <= seconds() <= 12, "seeks while paused")

    # volume, both ways
    soap("SetVolume", "RenderingControl", Channel="Master", DesiredVolume=45)
    assert gateway.volume == 45 and soap("GetVolume", "RenderingControl", Channel="Master")["CurrentVolume"] == "45"
    soap("SetVolume", "RenderingControl", fail=601, Channel="Master", DesiredVolume=101)
    gateway.volume = 55
    gateway.send(method="local.volume", params={"volume": 55, "remote": False})
    event('Volume channel="Master" val="55"')

    # on to the next one by itself, then by "next"
    while not asked.empty():
        asked.get()
    play(f"{music}/1.5/one")
    soap("SetNextAVTransportURI", NextURI=f"{music}/60/two", NextURIMetaData="")
    until(lambda: soap("GetMediaInfo")["CurrentURI"].endswith("/two") and state() == "PLAYING", "the next one")
    assert soap("GetMediaInfo")["NextURI"] == ""
    soap("SetNextAVTransportURI", NextURI=f"{music}/60/three", NextURIMetaData="")
    assert local(op="media", action="next")["ok"]  # by voice
    until(lambda: soap("GetMediaInfo")["CurrentURI"].endswith("/three") and state() == "PLAYING", "skipped by voice")
    soap("Next", fail=711)
    assert state() == "PLAYING"

    # to the end
    play(f"{music}/1/short")
    until(lambda: state() == "PLAYING", "short")
    until(lambda: state() == "STOPPED", "ends")

    # a stream that breaks is picked up where it was
    while not asked.empty():
        asked.get()
    play(f"{music}/6/cut")
    assert asked.get(timeout=5) == ("cut", 0)
    name, offset = asked.get(timeout=8)
    assert name == "cut" and offset > 20000, offset
    until(lambda: state() == "PLAYING", "mended")
    until(lambda: state() == "STOPPED", "mended to the end", 10)

    # one that never works
    play(f"{music}/x/bad")
    until(lambda: soap("GetTransportInfo")["CurrentTransportStatus"] == "ERROR_OCCURRED" and state() == "STOPPED", "error")

    # something else takes the player: stopping ours leaves it alone
    play(f"{music}/60/ours")
    until(lambda: state() == "PLAYING", "ours")
    assert local(op="media", action="play", url=f"{music}/60/theirs", title="别人的")["ok"]
    until(lambda: state() == "STOPPED", "taken over")
    soap("Stop")
    until(lambda: local(op="status")["media"]["state"] == "playing", "theirs")
    assert local(op="media", action="pause", id="dlna-0-0") == {"op": "media", "turn": 0, "ok": False, "error": "gone"}
    assert request("UNSUBSCRIBE", "/event/AVTransport", SID=h["SID"])[0] == 200
    print("dlna tests passed")


main()
