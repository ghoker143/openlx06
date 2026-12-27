#!/usr/bin/env python3
"""Integration test for lx06-assistant's miot bus, action/property handling and night/TTS paths.

Runs a host-compiled lx06-assistant against a fake miot SEQPACKET bus, fake audiod sockets and a fake
Wyoming TTS server. No private credentials or real devices are involved.
"""
import json
import os
import select
import shutil
import socket
import subprocess
import sys
import tempfile
import threading
import time

BIN = sys.argv[1]


def fail(msg):
    print("FAIL:", msg)
    raise SystemExit(1)


def check(cond, msg):
    if not cond:
        fail(msg)


class FakeMiot:
    def __init__(self, path):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        self.sock.bind(path)
        self.sock.listen(1)
        self.conn = None
        self.notifications = []
        self.initial = {}

    def accept(self):
        self.conn, _ = self.sock.accept()
        self.conn.setblocking(False)

    def close(self):
        for s in (self.conn, self.sock):
            if s:
                try:
                    s.close()
                except OSError:
                    pass

    def send(self, obj):
        data = json.dumps(obj, separators=(",", ":")).encode()
        self.conn.sendall(data)

    def read(self, timeout):
        r, _, _ = select.select([self.conn], [], [], timeout)
        if not r:
            return None
        data = self.conn.recv(65536)
        if not data:
            raise EOFError("assistant closed the bus")
        return json.loads(data.decode())

    def wait_reply(self, req_id, timeout=5.0):
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                fail("timeout waiting for reply id %s" % req_id)
            m = self.read(left)
            if m is None:
                continue
            if "method" in m:
                self.notifications.append(m)
                continue
            if m.get("id") == req_id:
                return m


def start_audiod(tmp):
    adir = os.path.join(tmp, "audiod")
    os.mkdir(adir)
    ev_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ev_srv.bind(os.path.join(adir, "event"))
    ev_srv.listen(4)
    asr_srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    asr_srv.bind(os.path.join(adir, "asr"))
    asr_srv.listen(4)
    ready = threading.Event()
    wakeups = []

    def run():
        ev_srv.settimeout(5)
        asr_srv.settimeout(5)
        ev, _ = ev_srv.accept()
        asr, _ = asr_srv.accept()
        ready.set()
        ev.setblocking(False)
        buf = b""
        deadline = time.time() + 15
        try:
            while time.time() < deadline:
                r, _, _ = select.select([ev], [], [], 0.2)
                if not r:
                    continue
                data = ev.recv(4096)
                if not data:
                    break
                buf += data
                while b"\n" in buf:
                    line, buf = buf.split(b"\n", 1)
                    if line.strip() == b"wakeup":
                        wakeups.append(True)
                        ev.sendall(b"wakeup angle=-1 score=0 start=0 end=0\n")
        except OSError:
            pass
        finally:
            for s in (ev, asr, ev_srv, asr_srv):
                try:
                    s.close()
                except OSError:
                    pass

    th = threading.Thread(target=run, daemon=True)
    th.start()
    return ready, wakeups


def start_tts():
    srv = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    srv.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    srv.bind(("127.0.0.1", 0))
    srv.listen(2)
    port = srv.getsockname()[1]
    seen = []
    done = threading.Event()

    def run():
        srv.settimeout(5)
        try:
            conn, _ = srv.accept()
            conn.settimeout(5)
            buf = b""
            while b"\n" not in buf:
                d = conn.recv(4096)
                if not d:
                    break
                buf += d
            line = buf.split(b"\n", 1)[0]
            hdr = json.loads(line.decode())
            if hdr.get("type") == "synthesize":
                seen.append(hdr.get("data", {}).get("text"))
            hdr = {"type": "audio-start", "version": "1.5.2",
                   "data": {"rate": 16000, "width": 2, "channels": 1}}
            conn.sendall((json.dumps(hdr) + "\n").encode())
            pcm = b"\0" * 3200
            hdr = {"type": "audio-chunk", "version": "1.5.2",
                   "data": {"rate": 16000, "width": 2, "channels": 1}, "payload_length": len(pcm)}
            conn.sendall((json.dumps(hdr) + "\n").encode() + pcm)
            conn.sendall(b'{"type":"audio-stop","version":"1.5.2"}\n')
            time.sleep(0.05)
            conn.close()
        except Exception as e:  # pragma: no cover - diagnostic
            seen.append("error:%s" % e)
        finally:
            done.set()
            srv.close()

    th = threading.Thread(target=run, daemon=True)
    th.start()
    return port, seen, done


def main():
    if not os.path.exists(BIN):
        fail("assistant binary missing")
    tmp = tempfile.mkdtemp(prefix="lx06-assistant-test-")
    proc = None
    sound = None
    miot = None
    try:
        miot_path = os.path.join(tmp, "miot.sock")
        miot = FakeMiot(miot_path)
        hookdir = os.path.join(tmp, "hooks")
        os.mkdir(hookdir)
        hooklog = os.path.join(tmp, "night-hook.log")
        hook = os.path.join(hookdir, "on-nightmode")
        with open(hook, "w") as f:
            f.write("#!/bin/sh\necho \"$1 $2\" >> '%s'\n" % hooklog)
        os.chmod(hook, 0o755)

        aud_ready, wakeups = start_audiod(tmp)
        tts_port, tts_seen, tts_done = start_tts()
        conf = os.path.join(tmp, "assistant.conf")
        with open(conf, "w") as f:
            f.write(
                "backend = wyoming\n"
                "wyoming.asr = tcp://127.0.0.1:1\n"
                "wyoming.tts = tcp://127.0.0.1:%d\n"
                "audio.socket = %s\n"
                "audiod.dir = %s\n"
                "miot.socket = %s\n"
                "hook.dir = %s\n"
                "wake.sound = none\n"
                "volume.sound = none\n" % (tts_port, os.path.join(tmp, "sound.sock"), os.path.join(tmp, "audiod"), miot_path, hookdir)
            )
        sound_path = os.path.join(tmp, "sound.sock")
        sound = subprocess.Popen([os.environ.get("LX06_SOUND", "lx06-sound"), "-d", "null", "-s", sound_path],
                                 stderr=open(os.path.join(tmp, "sound.err"), "w"))
        deadline = time.time() + 3
        while not os.path.exists(sound_path) and time.time() < deadline:
            time.sleep(0.02)
        err = open(os.path.join(tmp, "assistant.err"), "w")
        proc = subprocess.Popen([BIN, "-c", conf], stderr=err)
        miot.accept()
        check(aud_ready.wait(3), "audiod sockets not connected")

        # startup queries
        seen_ids = set()
        registration = None
        deadline = time.time() + 5
        while len(seen_ids) < 4 and time.time() < deadline:
            m = miot.read(1)
            if m is None:
                continue
            method = m.get("method")
            rid = m.get("id")
            if method == "local.register":
                registration = m.get("params", {})
                miot.send({"id": rid, "result": "ok"})
                seen_ids.add(-1)
            elif method == "local.status":
                miot.send({"id": rid, "result": {"cloud": "online", "did": "speaker-test",
                                                  "model": "xiaomi.wifispeaker.lx06"}})
                seen_ids.add(-2)
            elif method == "local.device_get":
                check(m.get("params", {}).get("siid") == 2 and m.get("params", {}).get("piid") == 1,
                      "unexpected startup device_get")
                miot.send({"id": rid, "result": {"code": 0, "value": 40}})
                seen_ids.add(-3)
            elif method == "local.nightmode_get":
                miot.send({"id": rid, "result": {
                    "sleep_mode": "normal", "total": "night", "light": "night", "volume": "night",
                    "start": "22:00", "stop": "06:00", "current_total": "normal",
                    "current_light": "normal", "current_volume": "normal", "volume_now": 40}})
                seen_ids.add(-4)
        check(len(seen_ids) == 4, "startup queries missing: %s" % seen_ids)
        check(registration and registration.get("siids") == [3, 7] or
              sorted(registration.get("siids", [])) == [3, 7], "assistant siid registration")
        check("ubus.mediaplayer.player_get_play_status" in registration.get("methods", []),
              "assistant method registration")
        time.sleep(0.2)
        with open(hooklog) as f:
            check("normal idle" in f.read(), "initial on-nightmode hook not called")

        # properties: 3.1 playing-state, 7.4 audio-id, unsupported 7.3 (native to miot)
        miot.send({"id": 100, "method": "get_properties", "params": [
            {"did": "speaker-test", "siid": 3, "piid": 1},
            {"did": "speaker-test", "siid": 7, "piid": 4},
            {"did": "speaker-test", "siid": 7, "piid": 3}]})
        r = miot.wait_reply(100)["result"]
        check(len(r) == 3, "get_properties result length")
        check(r[0]["code"] == 0 and r[0]["value"] == 0, "playing-state initial")
        check(r[1]["code"] == 0 and r[1]["value"] == "", "audio-id initial")
        check(r[2]["code"] == -4003, "7.3 should not be owned by assistant")

        miot.send({"id": 101, "method": "set_properties", "params": [
            {"did": "speaker-test", "siid": 3, "piid": 1, "value": 1},
            {"did": "speaker-test", "siid": 7, "piid": 4, "value": "x"}]})
        r = miot.wait_reply(101)["result"]
        check([x["code"] for x in r] == [-4003, -4003], "read-only properties")

        # actions without an executor return unsupported
        for rid, siid, aiid in ((110, 3, 3), (111, 3, 2), (112, 3, 5), (113, 3, 6), (114, 7, 2)):
            miot.send({"id": rid, "method": "action", "params": {
                "did": "speaker-test", "siid": siid, "aiid": aiid, "in": []}})
            r = miot.wait_reply(rid)["result"]
            check(r.get("code") == -4003 and r.get("out") == [], "unsupported action %d.%d" % (siid, aiid))

        # wakeup action waits for the real audiod manual event
        miot.send({"id": 120, "method": "action", "params": {
            "did": "speaker-test", "siid": 7, "aiid": 1, "in": []}})
        deadline = time.time() + 3
        while not wakeups and time.time() < deadline:
            time.sleep(0.02)
        check(wakeups, "audiod did not receive wakeup command")
        r = miot.wait_reply(120)["result"]
        check(r.get("code") == 0 and r.get("out") == [], "wakeup action reply")

        # night mode update (no id) -> hook + volume reflected in playback status
        miot.send({"method": "local.nightmode", "params": {
            "sleep_mode": "night", "total": "night", "light": "night", "volume": "night",
            "start": "22:00", "stop": "06:00", "current_total": "night",
            "current_light": "night", "current_volume": "night", "volume_now": 18}})
        deadline = time.time() + 2
        ok = False
        while time.time() < deadline:
            with open(hooklog) as f:
                if "night idle" in f.read():
                    ok = True
                    break
            time.sleep(0.05)
        check(ok, "night mode hook not called")

        miot.send({"id": 130, "method": "ubus.mediaplayer.player_get_play_status", "params": {}})
        r = miot.wait_reply(130)["result"]
        check(r.get("code") == 0 and isinstance(r.get("info"), str), "play status shape")
        info = json.loads(r["info"])
        check(info.get("status") == 0 and info.get("volume") == 18 and info.get("loop_type") == 1,
              "play status values: %s" % info)

        # TTS action validation and real Wyoming TTS execution
        miot.send({"id": 140, "method": "action", "params": {
            "did": "speaker-test", "siid": 7, "aiid": 3, "in": [{"piid": 2, "value": "x"}]}})
        r = miot.wait_reply(140)["result"]
        check(r.get("code") == -4006, "TTS wrong piid")
        miot.send({"id": 141, "method": "action", "params": {
            "did": "speaker-test", "siid": 7, "aiid": 3, "in": [{"piid": 1, "value": "hello world"}]}})
        r = miot.wait_reply(141)["result"]
        check(r.get("code") == 0, "TTS action reply: %s" % r)
        check(tts_done.wait(3), "fake TTS did not finish")
        check(tts_seen == ["hello world"], "TTS text not reached provider: %s" % tts_seen)

        # playback notifications: 1 while audio is queued, then 0 when finished
        vals = []
        deadline = time.time() + 3
        while time.time() < deadline:
            for m in miot.notifications:
                if m.get("method") == "properties_changed":
                    for it in m.get("params", []):
                        if it.get("siid") == 3 and it.get("piid") == 1:
                            vals.append(it.get("value"))
            if 1 in vals and 0 in vals:
                break
            m = miot.read(0.1)
            if m is not None:
                if "method" in m:
                    miot.notifications.append(m)
        check(1 in vals and 0 in vals, "playing-state notifications: %s" % vals)

        # physical play key notification is accepted even while idle
        miot.send({"method": "local.play_toggle", "params": {}})
        time.sleep(0.05)

        miot.send({"id": 150, "method": "get_properties", "params": [
            {"did": "speaker-test", "siid": 3, "piid": 1},
            {"did": "speaker-test", "siid": 7, "piid": 4}]})
        r = miot.wait_reply(150)["result"]
        check(r[0]["code"] == 0 and r[0]["value"] == 0, "playing-state after finish")
        check(r[1]["code"] == 0 and r[1]["value"] == "", "audio-id after finish")

        proc.terminate()
        proc.wait(timeout=3)
        check(proc.returncode == 0, "assistant exit code %s" % proc.returncode)
        print("assistant bus tests passed")
    finally:
        if proc and proc.poll() is None:
            proc.kill()
        if sound and sound.poll() is None:
            sound.kill()
        if miot:
            miot.close()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
