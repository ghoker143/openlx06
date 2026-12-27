#!/usr/bin/env python3
"""Full alarm daemon against local AIVS, HTTP, Wyoming and sound peers."""
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from queue import Queue

from websockets.sync.server import serve


# MPEG-2 Layer III silent frames at different rates to identify each source.
SPEECH = (bytes.fromhex("fff364c0") + bytes(140)) * 8  # 24 kHz
MUSIC = (bytes.fromhex("fff360c0") + bytes(152)) * 8   # 22.05 kHz
REMINDER = "现在是中午12点，该做饭啦"
requests = Queue()
reports = Queue()
stalled = threading.Event()
release = threading.Event()


class Media(BaseHTTPRequestHandler):
    def do_GET(self):
        assert self.path in ("/stall", "/tone"), "unexpected query on non-Xiaomi media host"
        if self.path == "/stall":
            # A long song should start before it has finished downloading.
            self.send_response(200)
            self.send_header("Content-Length", str(12 * 1024 * 1024))
            self.end_headers()
            self.wfile.write(MUSIC)
            stalled.set()
            release.wait(5)
            return
        self.send_response(200)
        self.send_header("Content-Length", str(len(MUSIC)))
        self.end_headers()
        self.wfile.write(MUSIC)


    def do_POST(self):
        # the alarm / timer list report (stock alarmd's aivs/event/v3/alarms)
        assert self.path == "/alarms", self.path
        body = self.rfile.read(int(self.headers["Content-Length"]))
        reports.put((self.headers["Authorization"], self.headers["Content-Type"], json.loads(body)))
        self.send_response(200)
        self.send_header("Content-Length", "2")
        self.end_headers()
        self.wfile.write(b"{}")

    def log_message(self, *args):
        pass


def report(kind, pred, timeout=4):
    deadline = time.monotonic() + timeout
    while True:
        auth, ctype, body = reports.get(timeout=max(0.1, deadline - time.monotonic()))
        assert auth == "MIOT-TOKEN-V1 app_id:test,session_id:app_id = test,token:app_id = test,device_id:test", auth
        assert ctype == "application/json"
        assert body["type"] == kind and body["requestId"].startswith(kind + "_"), body
        if pred(body["alert_items"]):
            return body["alert_items"]


def aivs(ws):
    assert json.loads(ws.recv())["header"]["name"] == "GlobalConfig"
    for raw in ws:
        msg = json.loads(raw)
        h, p = msg["header"], msg["payload"]
        requests.put((h["namespace"], h["name"], p))

        def send(ns, name, payload):
            ws.send(json.dumps({"header": {"namespace": ns, "name": name, "dialog_id": h["id"]}, "payload": payload}))

        if h["name"] == "Synthesize":
            send("SpeechSynthesizer", "Speak", {})
            ws.send(SPEECH[:17])
            ws.send(SPEECH[17:])
            send("SpeechSynthesizer", "FinishSpeakStream", {})
        else:
            url = f"http://127.0.0.1:{media.server_port}/" + ("stall" if p["command"] == "slow" else "tone")
            play = {"audio_items": [{"stream": {"url": url, "token": "track"}}]}
            if p["command"] == "slow":
                send("AudioPlayer", "Play", play)
            else:
                send("General", "CacheResource", {"instructions": [{"payload": play}]})
        send("Dialog", "Finish", {})
        if h["name"] == "FetchResource" or p.get("text") == REMINDER:
            ws.wait_closed()
            break


def req(**obj):
    with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
        s.settimeout(1)
        s.connect("alarm.sock")
        s.send(json.dumps(obj).encode())
        reply = json.loads(s.recv(65536))
        assert reply["ok"], reply
        return reply


def ringing(volume):
    conn, _ = sound.accept()
    conn.settimeout(2)
    header = json.loads(conn.recv(4096)[1:])
    assert header["class"] == "alarm" and header["volume"] == volume, header
    return conn


def samples(conn, target, count=1):
    end = time.monotonic() + 3
    rate = None
    while count > 0 and time.monotonic() < end:
        msg = conn.recv(32768)
        assert msg
        if msg[:1] == b"F":
            rate, channels = struct.unpack("<IB", msg[1:])
            assert channels == 1
        if msg[:1] == b"P" and rate == target:
            count -= (len(msg) - 1) // 2
    assert count <= 0, (target, rate, count)


def run(cloud_port, media_port):
    Path("id").write_text("app_id = test\ndevice_id = test\n")
    Path("config").write_text(f"aivs.url = ws://127.0.0.1:{cloud_port}/speech\naivs.identity = id\n"
                              "aivs.token_file = id\naivs.session_file = id\n"
                              f"alarm.report_url = http://127.0.0.1:{media_port}/alarms\n")
    sound.bind("sound.sock")
    sound.listen()
    sound.settimeout(4)
    with subprocess.Popen([sys.argv[1], "-s", "alarm.sock", "-S", "sound.sock", "-f", "list.json", "-c", "config",
                           "-r", ".", "-b", "unused.sock"]) as alarm:
        try:
            deadline = time.monotonic() + 3
            while not Path("alarm.sock").exists():
                assert time.monotonic() < deadline and alarm.poll() is None
                time.sleep(0.01)

            def schedule(**fields):
                dt = datetime.fromtimestamp(time.time() + 2).isoformat(timespec="seconds")
                req(op="set", alert=dict(id="test", type="ALARM", datetime=dt, **fields))

            # the lists go to the cloud at start (both, even empty) and after every change
            assert report("ALARM", lambda items: items == []) == []
            assert report("TIMER", lambda items: items == []) == []
            later = datetime.fromtimestamp(time.time() + 86400).isoformat(timespec="seconds")
            req(op="set", alert=dict(id="weekly", type="ALARM", circle="WEEKLY", circle_extra="tue sat", datetime=later,
                                     event="跑步", reminder="该跑步啦", volume=40,
                                     ringtone={"type": "music.tag", "request": {"query": "跑步歌"}}))
            req(op="timer", seconds=600, event="泡面")
            req(op="directive", name="SetAlert", payload={"id": "ask", "type": "REMINDER", "circle": "ONCE",
                                                         "datetime": later, "event": "开会"})
            [w] = [x for x in report("ALARM", lambda items: len(items) == 2) if x["id"] == "weekly"]
            assert w["type"] == "ALARM" and w["circle"] == "WEEKLY" and w["status"] == "ON" and w["volume"] == 40, w
            assert w["event"] == "跑步" and w["reminder"] == "该跑步啦" and w["circle_extra"] == "tue sat", w
            assert w["ringtone_query"] == "跑步歌" and w["ringtone_type"] == "music.tag", w
            assert len(w["datetime"]) == 25 and w["datetime"][19] in "+-" and w["datetime"][22] == ":", w
            [t] = report("TIMER", lambda items: len(items) == 1)
            assert t["type"] == "TIMER" and t["status"] == "ON" and t["event"] == "泡面" and t["circle"] == "ONCE", t
            req(op="delete", id="weekly")
            req(op="delete", id=t["id"])
            req(op="delete", id="ask")
            report("ALARM", lambda items: items == [])
            report("TIMER", lambda items: items == [])

            req(op="set_volume", volume=43)
            # “30 秒后提醒我做饭” arrives as Alerts.SetAlert of type REMINDER.
            req(op="directive", name="SetAlert", payload={
                "id": "cook", "type": "REMINDER", "circle": "ONCE",
                "datetime": datetime.fromtimestamp(time.time() + 2).isoformat(timespec="seconds"),
                "event": "做饭", "reminder": "该做饭啦", "time_reminder": REMINDER,
            })
            with ringing(43) as conn:
                samples(conn, 24000, 8 * 576)
                assert requests.get(timeout=1) == ("SpeechSynthesizer", "Synthesize", {"text": REMINDER})
                samples(conn, 48000)  # no music requested: the local ringtone resumes after speech
                req(op="stop")

            schedule(event="起床", reminder="早安", time_reminder="七点了，该起床了", volume=25,
                     ringtone={"type": "music.tag", "request": {"query": "音乐闹钟默认铃声"}})
            with ringing(25) as conn:
                samples(conn, 24000, 8 * 576)
                samples(conn, 22050, 16 * 576)  # at least two loops from one download
                assert requests.get(timeout=1) == ("SpeechSynthesizer", "Synthesize", {"text": "七点了，该起床了"})
                assert requests.get(timeout=1) == ("General", "FetchResource", {
                    "type": "MUSIC", "command": "音乐闹钟默认铃声", "needs_cache": True})
                req(op="stop")

            schedule(ringtone_type="songlist", ringtone_query="slow", volume=0)
            with ringing(43) as conn:
                assert stalled.wait(2)
                assert requests.get(timeout=1)[2]["type"] == "SONG_LIST"
                samples(conn, 22050, 8 * 576)
                samples(conn, 48000)
                req(op="set_volume", volume=32)
                deadline = time.monotonic() + 2
                while (msg := conn.recv(32768))[:1] != b"H":
                    assert msg and time.monotonic() < deadline
                assert json.loads(msg[1:])["volume"] == 32
                req(op="stop")  # bounded by the socket timeout while HTTP is still blocked
                assert "ringing" not in req(op="list")
                release.set()

            with socket.socket() as wy:
                wy.bind(("127.0.0.1", 0))
                wy.listen()
                wy.settimeout(2)
                Path("config").write_text(f"backend = wyoming\nwyoming.tts = tcp://127.0.0.1:{wy.getsockname()[1]}\n")
                req(op="timer", seconds=2, event="茶", reminder="请喝茶")
                with ringing(59) as conn, wy.accept()[0] as tts:
                    msg = json.loads(tts.makefile("rb").readline())
                    assert msg["type"] == "synthesize" and msg["data"]["text"] == "请喝茶"
                    tts.sendall(b'{"type":"audio-chunk","data":{"rate":16000},"payload_length":640}\n' + bytes(640)
                                + b'{"type":"audio-stop"}\n')
                    samples(conn, 16000, 320)
                    samples(conn, 48000)
                    req(op="stop")

                # the voice of the answers; when it fails the next one speaks
                asked = Queue()

                class Speech(BaseHTTPRequestHandler):
                    def log_message(self, *_): pass
                    def do_POST(self):
                        asked.put(json.loads(self.rfile.read(int(self.headers["content-length"])))["input"])
                        self.send_response(500 if self.path.startswith("/bad") else 200)
                        self.end_headers()
                        self.wfile.write(b"RIFF\xff\xff\xff\xffWAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 1, 24000, 48000, 2, 16) + b"data\xff\xff\xff\xff" + bytes(960))

                with ThreadingHTTPServer(("127.0.0.1", 0), Speech) as talk:
                    threading.Thread(target=talk.serve_forever, daemon=True).start()
                    for base in ("good", "bad"):
                        Path("config").write_text(f"backend = wyoming\ntts.provider = openai\nopenai.url = http://127.0.0.1:{talk.server_address[1]}/{base}\n"
                                                  f"wyoming.tts = tcp://127.0.0.1:{wy.getsockname()[1]}\n")
                        req(op="timer", seconds=2, event="茶", reminder="水开了")
                        with ringing(59) as conn:
                            assert asked.get(timeout=2) == "水开了"
                            if base == "bad":
                                with wy.accept()[0] as tts:
                                    assert json.loads(tts.makefile("rb").readline())["data"]["text"] == "水开了"
                                    tts.sendall(b'{"type":"audio-chunk","data":{"rate":16000},"payload_length":640}\n' + bytes(640) + b'{"type":"audio-stop"}\n')
                                    samples(conn, 16000, 320)
                            else:
                                samples(conn, 24000, 480)
                            samples(conn, 48000)
                            req(op="stop")
                    talk.shutdown()
        finally:
            release.set()
            alarm.terminate()
    print("alarm resources, reminder order, loop, fallback, cancellation and volume passed")


with tempfile.TemporaryDirectory() as tmp, socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as sound, \
        ThreadingHTTPServer(("127.0.0.1", 0), Media) as media, serve(aivs, "127.0.0.1", 0) as cloud:
    sys.argv[1] = os.path.abspath(sys.argv[1])
    os.chdir(tmp)
    for server in (media, cloud):
        threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        run(cloud.socket.getsockname()[1], media.server_address[1])
    finally:
        cloud.shutdown()
        media.shutdown()
