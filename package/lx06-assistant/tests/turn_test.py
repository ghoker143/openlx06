#!/usr/bin/env python3
"""Who answers (src/turn.c) and the music queue (src/media.c).

The real lx06-assistant and lx06-sound against a fake Xiaomi speech cloud, audiod, miot bus and agent.
"""
import http.server
import json
import logging
import os
import queue
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

from websockets.sync.server import serve

BIN = sys.argv[1]
logging.getLogger("websockets").setLevel(logging.CRITICAL)  # the assistant just hangs up on exit
MP3 = (bytes([0xFF, 0xF3, 0x64, 0xC0]) + bytes(140)) * 12


class Cloud:
    """One connection. `script` holds, per user text, the directives of a full Xiaomi answer."""

    def __init__(self):
        self.got = queue.Queue()  # ("Recognize", asr_only) | ("Nlp", text, silent) | ("say", text)
        self.speech = queue.Queue()  # recognition results: (text, speaker)
        self.partials = []  # recognized before the final text
        self.finish = threading.Event()  # the final text waits for it
        self.finish.set()
        self.script = {}
        self.hold = threading.Event()  # set: synthesis does not finish
        self.srv = serve(self.run, "127.0.0.1", 0)
        self.port = self.srv.socket.getsockname()[1]
        threading.Thread(target=self.srv.serve_forever, daemon=True).start()

    def run(self, ws):
        for raw in ws:
            if isinstance(raw, bytes):
                continue
            msg = json.loads(raw)
            h, p = msg["header"], msg.get("payload", {})
            disabled = [d for c in msg.get("context", []) if c["header"]["name"] == "RequestControl"
                        for d in c["payload"]["disabled"]]

            def send(ns, name, payload):
                ws.send(json.dumps({"header": {"namespace": ns, "name": name, "id": "x", "dialog_id": h["id"]},
                                    "payload": payload}))

            def speak():
                send("SpeechSynthesizer", "Speak", {})
                ws.send(MP3)
                if not self.hold.is_set():
                    send("SpeechSynthesizer", "FinishSpeakStream", {})

            def answer(text, silent):
                for ns, name, payload in self.script.get(text, []):
                    send(ns, name, payload)
                if not silent:
                    speak()
                send("Dialog", "Finish", {})

            if h["name"] == "Synthesize":
                self.got.put(("say", p["text"]))
                speak()
                if not self.hold.is_set():
                    send("Dialog", "Finish", {})
            elif h["name"] == "Recognize":
                asr_only = set(disabled) >= {"NLP", "TTS"}
                self.got.put(("Recognize", asr_only))
                text, speaker = self.speech.get(timeout=5)
                if speaker:
                    send("SpeechRecognizer", "VoiceprintRecognizeResult",
                         {"result": {"id": speaker, "nick_name": "小明"}})
                for part in self.partials:
                    send("SpeechRecognizer", "RecognizeResult", {"is_final": False, "results": [{"text": part}]})
                self.finish.wait(5)
                send("SpeechRecognizer", "RecognizeResult", {"is_final": True, "results": [{"text": text}]})
                if asr_only:
                    # whatever the cloud adds to an agent's turn must be ignored
                    send("AudioPlayer", "Play", {"audio_items": [{"stream": {"url": "http://127.0.0.1:1/no"}}]})
                    send("Dialog", "Finish", {})
                else:
                    answer(text, False)
            elif h["namespace"] == "Nlp":
                self.got.put(("Nlp", p["query"], "TTS" in disabled))
                if p["query"] != "没有回应":
                    answer(p["query"], "TTS" in disabled)

    def expect(self, *want):
        got = self.got.get(timeout=4)
        assert got == want, (got, want)


class Audiod:
    def __init__(self, root):
        os.mkdir(root)
        self.srv = {}
        for name in ("event", "asr"):
            self.srv[name] = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.srv[name].bind(os.path.join(root, name))
            self.srv[name].listen(4)
            self.srv[name].settimeout(4)
        self.asks = queue.Queue()

    def start(self):
        self.ev, _ = self.srv["event"].accept()
        self.asr, _ = self.srv["asr"].accept()
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        buf = b""
        while data := self.ev.recv(4096):
            buf += data
            while b"\n" in buf:
                line, buf = buf.split(b"\n", 1)
                if line == b"wakeup":
                    self.asks.put(line)

    def utter(self, manual=False):
        """One utterance: after the wake word, or because the assistant opened the microphone."""
        if manual:
            self.asks.get(timeout=4)
            self.ev.sendall(b"wakeup angle=-1 score=0 start=0 end=0\n")
        else:
            self.ev.sendall(b"wakeup angle=10 score=9 start=0 end=49\n")
        time.sleep(0.02)  # audiod's order: the event precedes the audio
        conn, self.asr = self.asr, None
        try:
            conn.sendall(bytes(32000))
        except OSError:
            pass  # the assistant may hang up as soon as the text is final
        conn.close()
        self.asr, _ = self.srv["asr"].accept()


class Peer:
    def __init__(self, sock):
        self.s = sock
        self.s.settimeout(4)

    def send(self, **m):
        self.s.send(json.dumps(m).encode())

    def recv(self):
        data = self.s.recv(65536)
        assert data, "closed"
        return json.loads(data)

    def quiet(self, t=0.2):
        self.s.settimeout(t)
        try:
            raise AssertionError(self.recv())
        except TimeoutError:
            self.s.settimeout(4)

    def ask(self, ok=True, **m):
        self.send(**m)
        r = self.recv()
        assert r.get("op") == m["op"] and r["ok"] == ok, (m, r)
        return r

    def event(self, kind, **want):
        r = self.recv()
        assert r.get("event") == kind and all(r.get(k) == v for k, v in want.items()), (kind, want, r)
        return r


class Music(http.server.BaseHTTPRequestHandler):
    seen = queue.Queue()

    def log_message(self, *_):
        pass

    def do_GET(self):
        Music.seen.put(self.path)
        self.send_response(200)
        self.send_header("Content-Type", "audio/mpeg")
        self.end_headers()
        try:
            for _ in range(1 if self.path.startswith("/short") else 2000):
                self.wfile.write(MP3 * 4)
                time.sleep(0.02)
        except OSError:
            pass


class Speech(http.server.BaseHTTPRequestHandler):
    """A server with the OpenAI interface. `how`: wav, mp3, junk, or an HTTP status."""
    how = "wav"
    asked = queue.Queue()

    def log_message(self, *_):
        pass

    def do_POST(self):
        q = json.loads(self.rfile.read(int(self.headers["content-length"])))
        Speech.asked.put((self.path, self.headers["authorization"], q["model"], q["voice"], q["input"]))
        self.send_response(Speech.how if isinstance(Speech.how, int) else 200)
        self.end_headers()
        if Speech.how == "wav":  # stereo, of unknown length, in awkward pieces
            data = b"RIFF\xff\xff\xff\xffWAVEfmt " + struct.pack("<IHHIIHH", 16, 1, 2, 16000, 64000, 4, 16) + b"LIST\x04\0\0\0abcddata\xff\xff\xff\xff" + b"\1\2" * 9601
            for i in range(0, len(data), 1001):
                self.wfile.write(data[i:i + 1001])
        else:
            self.wfile.write(MP3 * 20 if Speech.how == "mp3" else b"<html>no speech here</html>")


class Wyoming:
    """A Wyoming TTS server; `ok`: does it speak?"""
    def __init__(self):
        self.srv = socket.create_server(("127.0.0.1", 0))
        self.port, self.said, self.ok = self.srv.getsockname()[1], queue.Queue(), True
        threading.Thread(target=self.run, daemon=True).start()

    def run(self):
        while True:
            c, _ = self.srv.accept()
            with c, c.makefile("rwb") as f:
                h = json.loads(f.readline())
                self.said.put((h["data"]["text"], h["data"].get("voice", {}).get("name")))
                if self.ok:
                    f.write(b'{"type":"audio-start","data":{"rate":22050}}\n{"type":"audio-chunk","data":{"rate":22050},"payload_length":8820}\n' + bytes(8820) + b'{"type":"audio-stop"}\n')


def main():
    tmp = tempfile.TemporaryDirectory(prefix="lx06-turn-test-")
    root = tmp.name
    path = lambda n: os.path.join(root, n)
    cloud, audiod = Cloud(), Audiod(path("audiod"))
    music = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Music)
    music.daemon_threads = True
    threading.Thread(target=music.serve_forever, daemon=True).start()
    url = "http://127.0.0.1:%d/" % music.server_address[1]
    bus_srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    bus_srv.bind(path("miot.sock"))
    bus_srv.listen(1)
    open(path("aivs.id"), "w").write("device_id = d\nmiot_did = 1\nsn = s\napp_id = a\n")
    open(path("token"), "w").write("t\n")
    open(path("session"), "w").write("s\n")

    def config(name, uid):
        with open(path(name), "w") as f:
            f.write(f"""backend = aivs
brain = agent
aivs.url = ws://127.0.0.1:{cloud.port}/speech
aivs.identity = {path('aivs.id')}
aivs.token_file = {path('token')}
aivs.session_file = {path('session')}
ot.enable = 0
audio.socket = {path('sound.sock')}
audiod.dir = {path('audiod')}
miot.socket = {path('miot.sock')}
hook.dir = {path('hooks')}
wake.sound = chime
volume.sound = none
assistant.socket = {path(name + '.sock')}
assistant.allow_uid = {uid}
""")
        return path(name)

    procs = []
    try:
        procs.append(subprocess.Popen([os.environ["LX06_SOUND"], "-d", "null", "-s", path("sound.sock"), "-v"],
                                      stderr=open(path("sound.log"), "w")))
        end = time.monotonic() + 3
        while not os.path.exists(path("sound.sock")) and time.monotonic() < end:
            time.sleep(0.02)
        log = open(path("log"), "w")
        daemon = subprocess.Popen([BIN, "-c", config("main", os.getuid())], stderr=log)
        procs.append(daemon)
        bus = Peer(bus_srv.accept()[0])
        audiod.start()

        def connect(name="main"):
            s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            s.connect(path(name + ".sock"))
            return Peer(s)

        def until(pred, what):
            end = time.monotonic() + 4
            while time.monotonic() < end:
                st = tool.ask(op="status")
                if pred(st):
                    return st
                time.sleep(0.03)
            raise AssertionError((what, st))

        idle = lambda st: st["state"] == "idle"
        tool = connect()

        # nobody connected as the agent: Xiaomi answers although brain = agent
        assert tool.ask(op="status")["brain"] == "xiaomi"
        cloud.speech.put(("你好", None))
        audiod.utter()
        cloud.expect("Recognize", False)
        until(idle, "answer over")

        agent = connect()
        assert agent.ask(op="brain")["active"]
        assert tool.ask(op="status")["brain"] == "agent"

        # a turn: text with the speaker, two sentences, a question back, the follow-up, done
        cloud.speech.put(("开灯", "vp1"))
        audiod.utter()
        n = agent.event("turn", source="voice", follow_up=False)["turn"]
        cloud.expect("Recognize", True)
        agent.event("text", turn=n, text="开灯", speaker="vp1", name="小明")
        assert agent.ask(op="state", turn=n, state="executing") and tool.ask(op="status")["state"] == "executing"
        agent.ask(False, op="state", turn=n, state="idle")
        assert tool.ask(False, op="say", text="插话")["error"] == "busy"
        assert tool.ask(False, op="say", turn=n, text="冒充")["error"] == "stale"
        agent.ask(op="say", turn=n, text="好的。", more=True)
        cloud.expect("say", "好的。")
        cloud.speech.put(("卧室", None))
        agent.ask(op="say", turn=n, text="哪个房间？", listen=True)
        cloud.expect("say", "哪个房间？")
        tones = lambda: open(path("log")).read().count("short tone")
        assert tones() == 0, "a wake word is answered as usual"
        audiod.utter(manual=True)
        n2 = agent.event("turn", follow_up=True)["turn"]
        assert tones() == 1
        assert n2 > n
        cloud.expect("Recognize", True)
        assert "speaker" not in agent.event("text", turn=n2, text="卧室")
        assert agent.ask(False, op="say", turn=n, text="迟到")["error"] == "stale"
        agent.ask(op="done", turn=n2)
        until(idle, "done")

        # nothing said
        cloud.speech.put(("", None))
        audiod.utter()
        n = agent.event("turn")["turn"]
        agent.event("cancel", turn=n, reason="no speech")
        cloud.expect("Recognize", True)
        until(idle, "no speech")

        # hand the sentence to Xiaomi; its question back belongs to Xiaomi, the turn after that to the agent
        cloud.script["天气"] = [("SpeechRecognizer", "ExpectSpeech", {})]
        cloud.speech.put(("天气", None))
        audiod.utter()
        n = agent.event("turn")["turn"]
        cloud.expect("Recognize", True)
        agent.event("text", text="天气")
        cloud.speech.put(("北京", None))
        agent.ask(op="ask_xiaomi", turn=n, text="天气")
        cloud.expect("Nlp", "天气", False)
        assert agent.ask(False, op="done", turn=n)["error"] == "stale"
        audiod.utter(manual=True)
        cloud.expect("Recognize", False)
        until(idle, "Xiaomi's second answer")
        agent.quiet()

        # silent request: the outcome is reported, the turn stays with the agent
        cloud.script["把空调调到26度"] = [("Template", "Toast", {"text": "没有找到设备"}),
                                    ("SpeechRecognizer", "ExpectSpeech", {})]
        cloud.speech.put(("有点热", None))
        audiod.utter()
        n = agent.event("turn")["turn"]
        cloud.expect("Recognize", True)
        agent.event("text", text="有点热")
        agent.send(op="ask_xiaomi", turn=n, text="把空调调到26度", silent=True)
        agent.event("xiaomi", turn=n, name="Template.Toast", payload={"text": "没有找到设备"})
        assert agent.recv() == {"op": "ask_xiaomi", "turn": n, "ok": True}
        cloud.expect("Nlp", "把空调调到26度", True)
        agent.ask(op="say", turn=n, text="没找到空调。")
        cloud.expect("say", "没找到空调。")
        until(idle, "silent request")
        assert audiod.asks.empty(), "a silent request must not open the microphone"
        tool.ask(op="ask_xiaomi", text="关闭空调", silent=True)  # also without a turn
        cloud.expect("Nlp", "关闭空调", True)

        # a new wake word cancels the turn and the sentence being spoken
        cloud.speech.put(("讲故事", None))
        audiod.utter()
        n = agent.event("turn")["turn"]
        cloud.expect("Recognize", True)
        agent.event("text")
        cloud.hold.set()
        agent.send(op="say", turn=n, text="从前……")
        cloud.expect("say", "从前……")
        cloud.speech.put(("停", None))
        audiod.utter()
        agent.event("cancel", turn=n, reason="new wake word")
        r = agent.recv()
        assert r["op"] == "say" and r["error"] == "cancelled", r
        cloud.hold.clear()
        n = agent.event("turn", follow_up=False)["turn"]
        cloud.expect("Recognize", True)
        agent.event("text", text="停")

        # what it sounds like so far goes to the agent, too
        agent.ask(op="done", turn=n)
        until(idle, "done")
        cloud.partials = ["今天", "今天天气"]
        cloud.speech.put(("今天天气怎么样", "7"))
        audiod.utter()
        cloud.expect("Recognize", True)
        n = agent.event("turn")["turn"]
        agent.event("partial", turn=n, text="今天", name="小明")
        agent.event("partial", turn=n, text="今天天气")
        agent.event("text", turn=n, text="今天天气怎么样")
        cloud.partials = []

        # the agent dies in the middle: say so, and Xiaomi answers the next one
        agent.s.close()
        cloud.expect("say", "助手连接中断，请再说一次。")
        until(idle, "agent left")
        cloud.speech.put(("你好", None))
        audiod.utter()
        cloud.expect("Recognize", False)
        until(idle, "answer without agent")

        # text from the app goes to whoever answers
        def app(text, silent, rid):
            bus.send(id=rid, method="action", params={"did": "1", "siid": 7, "aiid": 4, "in": [
                {"piid": 1, "value": text}, {"piid": 2, "value": silent}]})
            while (r := bus.recv()).get("id") != rid or "method" in r:
                pass
            return r["result"]["code"]

        assert app("开灯", True, 900) == 0
        cloud.expect("Nlp", "开灯", True)
        until(idle, "app text")
        agent = connect()
        agent.ask(op="brain")
        assert app("关灯", True, 901) == 0
        n = agent.event("turn", source="app")["turn"]
        agent.event("text", text="关灯", silent=True)
        assert app("再来", False, 902) == -4004, "one turn at a time"
        agent.ask(op="done", turn=n)
        for i, silent in enumerate((True, False)):  # handed over, a silent request stays silent
            assert app("关灯", silent, 904 + i) == 0
            n = agent.event("turn", source="app")["turn"]
            agent.event("text")
            agent.ask(op="ask_xiaomi", turn=n, text="关灯")
            cloud.expect("Nlp", "关灯", silent)
            until(idle, "handed over")

        # the agent dies during a silent request: nothing is said
        assert app("关灯", True, 906) == 0
        agent.event("turn")
        agent.event("text")
        agent.s.close()
        until(lambda st: st["brain"] == "xiaomi" and idle(st), "agent left silently")
        assert cloud.got.empty(), "no speech for a silent request"
        agent = connect()
        agent.ask(op="brain")

        # announcements, and the newest agent wins
        tool.ask(op="say", text="门开了")
        cloud.expect("say", "门开了")
        newer = connect()
        newer.ask(op="brain")
        assert app("关灯", False, 903) == 0
        n = newer.event("turn")["turn"]
        newer.event("text")
        newer.ask(op="done", turn=n)
        agent.quiet()

        # music: a queue from Xiaomi starts after its answer and moves on; local control
        newer.s.close()
        until(lambda st: st["brain"] == "xiaomi", "no agent")
        items = [{"title": t, "stream": {"url": url + t, "token": "k"}} for t in ("short", "long", "last")]
        cloud.script["放歌"] = [("AudioPlayer", "Play", {"audio_items": items})]
        cloud.speech.put(("放歌", None))
        audiod.utter()
        cloud.expect("Recognize", False)
        assert Music.seen.get(timeout=4).startswith("/short")
        assert Music.seen.get(timeout=4).startswith("/long"), "next in the queue"
        until(lambda st: st["media"]["state"] == "playing" and st["media"]["title"] == "long", "playing")
        tool.ask(op="media", action="pause")
        assert tool.ask(op="status")["media"]["state"] == "paused"
        tool.ask(False, op="media", action="pause")
        tool.ask(op="media", action="resume")
        tool.ask(op="media", action="next")
        assert Music.seen.get(timeout=4).startswith("/last")
        tool.ask(op="media", action="stop")
        assert tool.ask(op="status")["media"]["state"] == "idle"
        tool.ask(False, op="media", action="next")
        tool.ask(op="media", action="play", url=url + "mine", title="我的")
        assert Music.seen.get(timeout=4) == "/mine", "no Xiaomi credentials for other hosts"
        until(lambda st: st["media"]["title"] == "我的" and st["media"]["state"] == "playing", "own stream")

        # the phone on Bluetooth: whoever began last is heard, the other is paused; commands go to that one
        def bt(playing, control=True):
            bus.send(method="local.event", params={"method": "local.bt_media", "from": "bt",
                                                   "params": {"playing": playing, "control": control}})

        def phone_got(action):
            end = time.monotonic() + 4
            while time.monotonic() < end:
                m = bus.recv()
                if m.get("method") == "ubus.mibt.media":
                    assert m["params"] == {"action": action}, (action, m)
                    return
            raise AssertionError("no command for the phone: " + action)

        tool.ask(op="media", action="pause")  # the test music is silent; resuming makes it the one in front
        time.sleep(0.2)
        tool.ask(op="media", action="resume")
        time.sleep(0.2)
        phone = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        phone.connect(path("sound.sock"))
        phone.settimeout(4)
        phone.send(b'H{"class":"media","name":"phone","live":true}')
        phone.send(b"F" + (48000).to_bytes(4, "little") + b"\2")
        phone.send(b"R")  # play pressed on it; the null output's clock runs too fast to take over by sounding
        until(lambda st: st["media"]["state"] == "paused", "the phone took over")
        bt(True)
        until(lambda st: st["media"].get("source") == "bluetooth" and st["media"]["state"] == "playing", "the phone plays")
        tool.ask(op="media", action="next")
        phone_got("next")
        tool.ask(op="media", action="pause")
        phone_got("pause")
        bt(False)
        until(lambda st: st["media"]["state"] == "paused" and "source" not in st["media"], "nothing plays")
        bus.send(method="local.play_toggle", params={})
        phone_got("play")
        bt(True)
        bus.send(method="local.play_toggle", params={})
        phone_got("pause")
        bt(True, False)
        until(lambda st: st["media"].get("source") == "bluetooth", "without control")
        tool.ask(False, op="media", action="pause")
        # "go on" while the phone plays means the other one; it takes over again
        tool.ask(op="media", action="resume")
        assert phone.recv(8) == b"X", "the phone was told to pause"
        bt(False)
        phone.close()
        until(lambda st: st["media"]["title"] == "我的" and st["media"]["state"] == "playing", "ours again")
        # the play key works on our own music too
        bus.send(method="local.play_toggle", params={})
        until(lambda st: st["media"]["state"] == "paused", "play key pauses")
        bus.send(method="local.play_toggle", params={})
        until(lambda st: st["media"]["state"] == "playing", "play key resumes")

        # everything else is ducked while we think, although nothing sounds; not for silent requests
        attended = lambda: open(path("sound.log")).read().count("attention: voice source")
        thinker = connect()
        thinker.ask(op="brain")
        before = attended()
        assert app("静默", True, 904) == 0
        n = thinker.event("turn")["turn"]
        thinker.event("text", silent=True)
        until(lambda st: st["state"] == "thinking", "silent turn")
        assert attended() == before
        thinker.ask(op="done", turn=n)
        assert app("出声", False, 905) == 0
        n = thinker.event("turn")["turn"]
        thinker.event("text")
        until(lambda st: attended() == before + 1, "attended to")
        thinker.ask(op="done", turn=n)
        until(lambda st: open(path("sound.log")).read().count("attention: closed") == before + 1, "over")
        thinker.s.close()
        until(lambda st: st["brain"] == "xiaomi", "no agent")
        tool.ask(op="media", action="stop")

        # a stream with an owner (lx06-dlna): it hears what becomes of it and does next/previous itself
        owner = connect()
        owner.send(op="watch")
        owner.event("media", state="idle")
        tool.ask(op="media", action="play", url=url + "owned", title="A", id="o1")
        until(lambda st: st["media"]["state"] == "playing" and st["media"]["id"] == "o1", "owned")
        owner.event("media", id="o1", state="loading")
        owner.event("media", id="o1", state="playing", title="A")
        for action in ("next", "previous"):
            tool.ask(op="media", action=action)
            owner.event("skip", id="o1", action=action)
        tool.ask(op="media", action="pause", id="o1")
        owner.event("media", id="o1", state="paused")
        tool.ask(op="media", action="resume", id="o1")
        owner.event("media", id="o1", state="playing")
        tool.ask(op="media", action="play", url=url + "other", title="B")
        assert tool.ask(False, op="media", action="stop", id="o1")["error"] == "gone"
        until(lambda st: st["media"]["title"] == "B" and st["media"]["state"] == "playing", "not stopped by it")
        owner.s.close()
        tool.ask(op="media", action="stop")
        tool.ask(False, op="media", action="play", url="file:///etc/passwd")
        tool.ask(False, op="nonsense")
        tool.s.send(b"not json")
        assert not tool.recv()["ok"]

        # another voice: tried first, then written down, comments kept
        talk = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Speech)
        threading.Thread(target=talk.serve_forever, daemon=True).start()
        wyoming = Wyoming()
        until(idle, "quiet")
        while not cloud.got.empty():
            cloud.got.get()
        shown = tool.ask(op="config")["set"]
        assert shown["brain"] == "agent" and shown["tts.provider"] == "xiaomi" and shown["openai.key"] is False, shown
        for bad in ({"no": "x"}, {"brain": "me"}, {"brain": "agent xiaomi"}, {"wyoming.tts": "a\nbrain = xiaomi"}, {"tts.provider": "openai"}, {"brain": 1}, None):
            assert tool.ask(False, op="config.set", set=bad)["error"]
        new = {"tts.provider": "openai", "openai.url": f"http://127.0.0.1:{talk.server_address[1]}/v1/", "openai.key": "S3CRET", "openai.voice": "小 = 可爱#1"}
        attempt = lambda ok, text, set: tool.ask(ok, op="say", text=text, **{"with": set})
        for how, ok in (("wav", True), ("mp3", True), ("junk", False), (500, False)):
            Speech.how = how
            attempt(ok, f"试试{how}", new)
            assert Speech.asked.get(timeout=2) == ("/v1/audio/speech", "Bearer S3CRET", "tts-1", "小 = 可爱#1", f"试试{how}")
        attempt(True, "维", {"tts.provider": "wyoming", "wyoming.tts": f"tcp://127.0.0.1:{wyoming.port}", "wyoming.voice": "v1"})
        assert wyoming.said.get(timeout=2) == ("维", "v1")
        assert cloud.got.empty(), "a trial has no substitute"
        attempt(True, "米", {"tts.provider": "xiaomi"})
        cloud.expect("say", "米")
        with open(path("main"), "a") as f:
            f.write("# mine\nopenai.voice = old\nopenai.voice = older")
        tool.ask(op="config.set", set=dict(new, **{"wake.sound": "none"}))
        assert daemon.wait(5) == 0
        text = open(path("main")).read()
        assert "# mine\n" in text and text.count("openai.voice") == 1 and "wake.sound = none\n" in text and f"aivs.token_file = {path('token')}\n" in text, text
        daemon = subprocess.Popen([BIN, "-c", path("main")], stderr=log)
        procs.append(daemon)
        end = time.monotonic() + 4
        while True:
            try:
                tool = connect()
                break
            except OSError:
                assert time.monotonic() < end
                time.sleep(0.05)
        shown = tool.ask(op="config")["set"]
        assert shown["openai.key"] is True and shown["openai.voice"] == "小 = 可爱#1" and "S3CRET" not in str(shown), shown
        elsewhere = {"openai.url": "http://127.0.0.1:9/v1"}
        assert "entered again" in tool.ask(False, op="config.set", set=elsewhere)["error"] and "entered again" in attempt(False, "偷", elsewhere)["error"]
        Speech.how = "wav"
        tool.ask(op="say", text="新声音")
        assert Speech.asked.get(timeout=2)[4] == "新声音" and cloud.got.empty()
        # it fails: Xiaomi says it, and the next sentence at once
        Speech.how = 500
        end = time.monotonic() + 5
        while True:  # the cloud has to be connected again
            tool.send(op="say", text="坏了")
            if tool.recv()["ok"]:
                break
            assert time.monotonic() < end
            time.sleep(0.2)
        assert Speech.asked.get(timeout=2)[4] == "坏了"
        cloud.expect("say", "坏了")
        while not Speech.asked.empty():
            Speech.asked.get()
        tool.ask(op="say", text="还是坏的")
        cloud.expect("say", "还是坏的")
        assert Speech.asked.empty()

        daemon.terminate()
        assert daemon.wait(5) == 0

        # only root and the configured user
        other = subprocess.Popen([BIN, "-c", config("other", os.getuid() + 1)], stderr=subprocess.DEVNULL)
        procs.append(other)
        end = time.monotonic() + 3
        while not os.path.exists(path("other.sock")) and time.monotonic() < end:
            time.sleep(0.02)
        if os.getuid():
            stranger = connect("other")
            assert stranger.s.recv(100) == b"", "refused"
        print("turn tests passed")
    except BaseException:
        print(open(path("log")).read()[-6000:], file=sys.stderr)
        raise
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
            p.wait()


if __name__ == "__main__":
    main()
