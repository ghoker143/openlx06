#!/usr/bin/env python3
"""lx06-agent as the user meets it: the real agent on the real lx06-assistant and lx06-sound, against a fake
speech cloud (package/lx06-assistant/tests/turn_test.py), model, gateway and alarm service."""
import base64
import hashlib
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
import urllib.parse
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "lx06-assistant/tests"))
from turn_test import Audiod, Cloud, Music  # noqa: E402

AGENT, ASSISTANT, SOUND = sys.argv[1:4]


def service(path, answer):
    """A SOCK_SEQPACKET JSON service; answer(request) -> reply or None."""
    srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    srv.bind(path)
    srv.listen(8)

    def client(c):
        while data := c.recv(65536):
            reply = answer(json.loads(data), c)
            if reply is not None:
                c.send(json.dumps(reply).encode())
        c.close()

    def accept():
        while True:
            threading.Thread(target=client, args=(srv.accept()[0],), daemon=True).start()

    threading.Thread(target=accept, daemon=True).start()


class Gateway:
    """A lamp (mesh, applies late), a sensor, a lock and the speaker's own volume."""

    def __init__(self):
        self.props = {("lamp", 2, 1): False, ("sensor", 2, 1): 21.5, ("lock", 2, 1): True, ("", 2, 1): 20}
        self.writes = queue.Queue()
        self.infrared = queue.Queue()
        self.pressed = ""  # the code of the button pressed at the speaker
        self.phone = "false"
        self.toggle_code = 0
        self.unheard = 0  # commands to the lamp that get no answer

    def held(self, key):
        """lx06-ir: the code the cloud sent for this key."""
        self.watcher.send(json.dumps({"method": "local.event", "params": {"method": "local.ir", "params": {
            "code": "c" + key, "freq": 38000, "ac_key": key, "held": True}, "from": "ir"}}).encode())

    def report(self, method, params):
        self.listener.send(json.dumps({"method": "local.event", "params": {"method": method, "params": params, "from": "blegw"}}).encode())

    def answer(self, m, conn):
        method, p = m.get("method"), m.get("params")
        if method == "local.catalog":
            r = {"devices": [
                {"did": d, "pdid": n, "type": "beacon" if d == "lock" else "mesh", "name": "", "properties": [{"siid": 2, "piid": 1, "format": f}]}
                for d, n, f in (("lamp", 1, "bool"), ("sensor", 2, "float"), ("lock", 3, "bool"))]}
        elif method == "local.status":
            r = {"cloud": "online", "did": "1"}
        elif method == "local.places":  # by the speaker's own identity
            r = [{"did": d, "name": n, "room": o} for d, n, o in
                 (("1", "音箱", "书房"), ("lamp", "书房灯", "书房"), ("sensor", "温度计", "书房"), ("ir.2", "空调", "卧室")) if d in p["dids"]]
        elif method == "get_properties":
            r = [dict(x, code=0, value=self.props[x["did"], x["siid"], x["piid"]]) for x in p]
        elif method == "set_properties":
            if p[0]["did"] == "lamp" and self.unheard:
                self.unheard -= 1
                return {"id": m["id"], "result": [dict(x, code=-704083036) for x in p]}
            for x in p:
                self.writes.put((x["did"], x["siid"], x["piid"], x["value"]))
                key = x["did"], x["siid"], x["piid"]
                threading.Timer(0.15, self.props.__setitem__, (key, x["value"])).start()
            r = [{"did": x["did"], "siid": x["siid"], "piid": x["piid"], "code": 1} for x in p]
        elif method == "action":
            self.writes.put((p["did"], p["siid"], p["aiid"], "action"))
            r = {"code": self.toggle_code}
        elif method == "local.subscribe" and p["events"] == ["local.bt_media"]:
            r = "ok"  # the assistant
        elif method == "local.subscribe" and p["events"] != ["local.ir"]:
            self.listener, r = conn, "ok"
        elif method == "local.subscribe" and p["events"] == ["local.ir"]:
            self.watcher, r = conn, "ok"
        elif method in ("miIO.ir_play", "miIO.ir_hold"):
            self.infrared.put((method[8:], p.get("ac_key"), p.get("code")))
            r = ["ok"]
        elif method == "miIO.ir_learn":
            self.infrared.put(("learn", p["key"], None))
            r = ["ok"]
        elif method == "miIO.ir_read":
            r = {"key": p["key"], "code": self.pressed}
        elif method == "ubus.mibt.status":
            r = {"code": 0, "info": json.dumps({"connect": 1, "discover": 0, "playing": 0, "devices_list": [
                {"bdaddr": "AA:BB:CC:DD:EE:FF", "name": "小明的手机", "connect": self.phone}]})}
        elif method == "ubus.mibt.connect":
            self.writes.put(("bt", p["mac"]))
            self.phone, r = "true", {"code": 0}
        else:
            return None  # the assistant's registrations and reports
        return {"id": m["id"], "result": r}


class Alarms:
    def __init__(self):
        self.list = []

    def answer(self, m, _):
        if m["op"] == "set":
            self.list.append(dict(m["alert"], next=m["alert"]["datetime"] if m["alert"]["datetime"] > "2026" else ""))
        elif m["op"] == "delete":
            self.list = [a for a in self.list if a["id"] != m["id"]]
        elif m["op"] == "list":
            return {"ok": True, "alarms": self.list}
        return {"ok": True}


class Model(http.server.BaseHTTPRequestHandler):
    """Chat completions, streamed. `replies`: text, [(tool, arguments)..], an HTTP status, or an Event to wait
    for. A tuple (first part, Event, rest) keeps the listener waiting in the middle."""
    replies = queue.Queue()
    asked = queue.Queue()
    tokens = 0  # what a request is said to take, of a context of 1000
    tools = []  # the names of those that came with the last request
    search = None  # an endpoint that searches the web says this, in the way of Anthropic
    searched = []  # what for

    def log_message(self, *_):
        pass

    def do_GET(self):
        assert self.path == "/models" and self.headers["authorization"] == "Bearer k", self.path
        body = json.dumps({"data": [{"id": "other"}, {"id": "m", "context_length": 1000}]}).encode()
        self.send_response(200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_POST(self):
        body = json.loads(self.rfile.read(int(self.headers["content-length"])))
        assert self.headers["authorization"] == "Bearer k" and body["model"] == "m"
        if self.path != "/chat/completions" or "web_search_options" in body:
            return self.look_up(body)
        assert body["stream"]
        Model.tools = [t["function"]["name"] for t in body.get("tools", [])]
        Model.asked.put(body["messages"])
        r = Model.replies.get(timeout=5)
        if isinstance(r, threading.Event):
            r.wait(10)
            return
        if isinstance(r, int):
            self.send_response(r)
            self.send_header("Content-Length", "0")
            return self.end_headers()
        self.send_response(200)
        self.end_headers()

        def send(delta, finish=None):
            self.wfile.write(b"data: " + json.dumps({"choices": [{"delta": delta, "finish_reason": finish}]}).encode() + b"\n\n")

        if isinstance(r, tuple):
            send({"content": r[0]})
            r[1].wait(5)
            r = r[2]
        if r is None:  # thought until nothing was left
            send({}, "length")
        elif isinstance(r, str):
            send({"content": r}, "stop")
        else:
            for i, (n, a) in enumerate(r):
                a = json.dumps(a)
                send({"tool_calls": [{"index": i, "id": f"c{i}", "type": "function", "function": {"name": n, "arguments": a[:5]}}]})
                send({"tool_calls": [{"index": i, "function": {"arguments": a[5:]}}]}, "tool_calls")
        if Model.tokens:
            self.wfile.write(b"data: " + json.dumps({"choices": [], "usage": {"prompt_tokens": Model.tokens - 10, "completion_tokens": 10}}).encode() + b"\n\n")
        self.wfile.write(b"data: [DONE]\n\n")

    def look_up(self, body):
        found = self.path == "/v1/messages" and Model.search
        out = b"{}"
        if found:
            assert body["tools"][0]["type"].startswith("web_search")
            Model.searched.append(body["messages"][0]["content"])
            out = json.dumps({"content": [{"type": "text", "text": "我查一下"}, {"type": "server_tool_use", "name": "web_search"},
                                          {"type": "web_search_tool_result", "content": [{"type": "web_search_result", "url": "https://news/", "title": "新闻"}]},
                                          {"type": "text", "text": Model.search}]}).encode()
        self.send_response(200 if found else 404)
        self.send_header("Content-Length", str(len(out)))
        self.end_headers()
        self.wfile.write(out)


def rc4(key, data):
    s, j, i, out = list(range(256)), 0, 0, bytearray()
    for k in range(256):
        j = (j + s[k] + key[k % len(key)]) & 255
        s[k], s[j] = s[j], s[k]
    j = 0
    for b in bytes(1024) + data:
        i = (i + 1) & 255
        j = (j + s[i]) & 255
        s[i], s[j] = s[j], s[i]
        out.append(b ^ s[(s[i] + s[j]) & 255])
    return bytes(out[1024:])


class MiHome(http.server.BaseHTTPRequestHandler):
    """The Mi Home cloud: one infrared remote, and no answer to anything else."""
    protocol_version = "HTTP/1.1"
    state = {"direct": 0, "mode": 1, "power_off": 1, "speed": 0, "temperature": 22}
    clicks = queue.Queue()
    down = False
    gateway = None

    def log_message(self, *_):
        pass

    def do_POST(self):
        form = dict(urllib.parse.parse_qsl(self.rfile.read(int(self.headers["content-length"])).decode()))
        key = hashlib.sha256(base64.b64decode(form["ssecurity"]) + base64.b64decode(form["_nonce"])).digest()
        q = json.loads(rc4(key, base64.b64decode(form["data"])))
        if self.down:
            self.close_connection = True
            return
        code, r = 0, None
        if self.path == "/v2/irdevice/controller/info" and q["did"] == "ir.2":
            r = {"ac_state": self.state, "brand_id": 37, "controller_id": 8505}
        elif self.path == "/v2/ircode/controller/functions" and q["controller_id"] == 8505:
            r = {"modes": [{"mode": m, "speeds": [0, 1, 2, 3], "temps": t} for m, t in ((0, [26]), (1, [20, 22]), (2, [0]))]}
        elif self.path == "/v2/irdevice/controller/keys" and q["did"] == "ir.2":
            r = {"keys": [{"key_id": 7, "name": "灯光"}]}
        elif self.path == "/v2/irdevice/controllers" and q["parent_id"] == "1":
            r = {"controllers": [{"did": "ir.2", "model": "miir.aircondition.ir02"}, {"did": "ir.9", "model": "miir.tv.ir01"}]}
        elif self.path == "/v2/irdevice/send_key" and (q["did"], q["controller_id"]) == ("1", 8505):
            self.gateway.held(q["ac_key"])
        elif self.path == "/v2/irdevice/controller/key/click" and (q["did"], q["controller_id"]) == ("ir.2", 8505):
            self.clicks.put(q.get("ac_key") or q["key_id"])
        else:
            code = -8
        body = base64.b64encode(rc4(key, json.dumps({"code": code, "message": "", "result": r}).encode()))
        self.send_response(200)
        self.send_header("content-length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


TOKEN = "0123456789abcdef0123"


class MusicServer(http.server.BaseHTTPRequestHandler):
    """Music Assistant."""
    asked = queue.Queue()

    def log_message(self, *_):
        pass

    def do_POST(self):
        assert self.path == "/api" and self.headers["authorization"] == "Bearer music", self.path
        m = json.loads(self.rfile.read(int(self.headers["content-length"])))
        command, r = m["command"], None
        if command == "players/all":
            r = [{"player_id": i, "provider": "dlna", "available": True, "device_info": {"identifiers": {"ip_address": a}}}
                 for i, a in (("tv", "192.0.2.7"), ("me", "127.0.0.1"))]
        else:
            MusicServer.asked.put((command, m["args"]))
        if command == "music/search":
            r = {"artists": [], "tracks": [] if "没有" in m["args"]["search_query"] else [
                {"name": "晴天", "version": "", "artists": [{"name": "Jay Chou"}], "uri": "s://track/1"},
                {"name": "晴天", "version": "Live", "artists": [{"name": "A"}, {"name": "B"}], "uri": "s://track/2"}]}
        broken = m["args"].get("media") == "s://track/broken"
        body = json.dumps("failed" if broken else r).encode()
        self.send_response(500 if broken else 200)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def main():
    tmp = tempfile.TemporaryDirectory(prefix="lx06-agent-test-")
    path = lambda n: os.path.join(tmp.name, n)
    cloud, audiod, gateway, alarms = Cloud(), Audiod(path("audiod")), Gateway(), Alarms()
    service(path("miot.sock"), gateway.answer)
    service(path("alarm.sock"), alarms.answer)
    model = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Model)
    model.daemon_threads = True
    threading.Thread(target=model.serve_forever, daemon=True).start()

    MiHome.gateway = gateway
    mihome = http.server.ThreadingHTTPServer(("127.0.0.1", 0), MiHome)
    mihome.daemon_threads = True
    threading.Thread(target=mihome.serve_forever, daemon=True).start()

    servers = []
    for handler in (MusicServer, Music):
        servers.append(http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler))
        servers[-1].daemon_threads = True
        threading.Thread(target=servers[-1].serve_forever, daemon=True).start()
    ma, files = (f"http://127.0.0.1:{x.server_address[1]}" for x in servers)

    Path(path("aivs.id")).write_text("device_id = d\nmiot_did = 1\nsn = s\napp_id = a\n")
    Path(path("token")).write_text("t\n")
    Path(path("session")).write_text("s\n")
    Path(path("conf")).write_text(f"""backend = aivs
brain = agent
aivs.url = ws://127.0.0.1:{cloud.port}/speech
aivs.identity = {path('aivs.id')}
aivs.token_file = {path('token')}
aivs.session_file = {path('session')}
ot.enable = 0
audio.socket = {path('sound.sock')}
audiod.dir = {path('audiod')}
miot.socket = {path('miot.sock')}
alarm.socket = {path('alarm.sock')}
hook.dir = {path('hooks')}
wake.sound = none
volume.sound = none
assistant.socket = {path('assistant.sock')}
assistant.allow_uid = {os.getuid()}
""")
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        mcp_port = probe.getsockname()[1]
    # product specifications as the agent caches them, so that nothing is fetched
    home = Path(path("home"))
    (home / "spec").mkdir(parents=True)
    for n, name, kind, prop, fmt, access in ((1, "书房灯", "light", "on", "bool", ["read", "write", "notify"]),
                                             (2, "温度计", "temperature-humidity-sensor", "temperature", "float", ["read"]),
                                             (3, "大门锁", "lock", "on", "bool", ["read", "write"])):
        (home / f"spec/p-{n}.json").write_text(json.dumps({"model": "x", "name": name, "spec": {
            "type": f"urn:miot-spec-v2:device:{kind}:0:x:1", "services": [{"iid": 2, "type": f"urn:miot-spec-v2:service:{kind}:0", "properties": [
                {"iid": 1, "type": f"urn:miot-spec-v2:property:{prop}:0", "format": fmt, "access": access},
                {"iid": 3, "type": "urn:miot-spec-v2:property:lock-action:0", "format": "uint8", "access": [],
                 "value-list": [{"value": 1, "description": "Lock"}, {"value": 2, "description": "Unlock"}]}],
                "events": [{"iid": 1020, "type": "urn:miot-spec-v2:event:lock-event:0", "arguments": [3]}] if kind == "lock" else []}]}}))
    # what the Mi Home account, whose device list fails now, said last: the speaker has moved, and ir.1 is gone
    ac = {"name": "空调", "model": "miir.aircondition.ir02"}
    (home / "account.json").write_text(json.dumps({"home": None, "devices": {
        "1": {"name": "音箱", "model": "xiaomi.wifispeaker.lx06", "room": "客厅"},
        "ir.1": dict(ac, room="客厅"), "ir.2": dict(ac, room="卧室")}}))
    (home / "account.json").chmod(0o600)
    (home / "spec/spec-miir.aircondition.ir02.json").write_text(json.dumps({"model": "x", "name": "", "spec": {
        "type": "urn:miot-spec-v2:device:air-conditioner:0:x:1", "services": []}}))
    code = lambda key: {"code": "c" + key, "freq": 38000}
    (home / "ir.json").write_text(json.dumps({"ir.2": {"set": 8505, "state": MiHome.state, "here": True}}))
    (home / "ir-8505.json").write_text(json.dumps({"can": None, "codes": {k: code(k) for k in ("P1", "M1_T20_S1")}}))
    for f in home.glob("ir*.json"):
        f.chmod(0o600)
    (home / "micloud.json").write_text(json.dumps({"userId": "1", "ssecurity": "c2VjcmV0", "serviceToken": "t", "agent_id": "A"}))
    (home / "micloud.json").chmod(0o600)
    (home / "agent.toml").write_text(f"""provider = "openai-chat"
model = "m"
base_url = "http://127.0.0.1:{model.server_address[1]}/"
api_key = "k"
[music]
url = "{ma}"
token = "music"
[mcp]
listen = "127.0.0.1:{mcp_port}"
[mcp.clients]
test = "{TOKEN}"
""")

    procs = []
    log = open(path("log"), "w")

    def say(text, speaker=None, manual=False):
        cloud.speech.put((text, speaker))
        audiod.utter(manual)
        cloud.expect("Recognize", True)

    def prompt():
        """What the model was asked: (system, user text of this turn, everything)."""
        m = Model.asked.get(timeout=4)
        return m[0]["content"], [x["content"] for x in m if x["role"] == "user"][-1], m

    def write(value, reply, did="lamp", confirmed=False, siid=2, piid=1):
        return ("set", {"d": {"lamp": 1, "sensor": 2, "lock": 3}[did], "p": f"{siid}.{piid}", "v": json.dumps(value),
                        "confirmed": confirmed, "say": reply})

    try:
        procs.append(subprocess.Popen([SOUND, "-d", "null", "-s", path("sound.sock")], stderr=subprocess.DEVNULL))
        while not os.path.exists(path("sound.sock")):
            time.sleep(0.02)
        env = dict(os.environ, LX06_RUN=tmp.name, LX06_AGENT_HOME=str(home),
                   LX06_MIOT_API=f"http://127.0.0.1:{mihome.server_address[1]}")
        procs.append(subprocess.Popen([AGENT], stderr=log, env=env))  # before the assistant: it must keep trying
        procs.append(subprocess.Popen([ASSISTANT, "-c", path("conf")], stderr=log))
        audiod.start()
        end = time.monotonic() + 5
        while not (home / "catalog.json").exists() or "[voice] connected\n" not in Path(path("log")).read_text():
            assert time.monotonic() < end, "agent not ready"
            time.sleep(0.02)

        # a command: one model call, the write is verified, the prepared sentence spoken
        Model.replies.put([write(True, "书房灯打开了。")])
        say("打开书房灯", "小明")
        system, user, _ = prompt()
        assert "#1 书房灯 | 房间:书房 | 类型:light\n    light: 2.1 on (bool,rwn)" in system, system
        assert "位于「书房」" in system and "[说话人: 小明] 打开书房灯" in user, user
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, True)
        cloud.expect("say", "书房灯打开了。")

        # what the devices show when the user begins to speak comes along, but not the lock
        assert "书房“温度计”#2 temperature=21.5" in user and "书房“书房灯”#1 on=false" in user and "#3" not in user, user

        # said differently, the same command needs no model
        time.sleep(0.3)
        gateway.props["lamp", 2, 1] = False
        say("帮我把书房灯打开")
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, True)
        cloud.expect("say", "书房灯打开了。")
        assert Model.asked.empty()

        # a query, a question back, and its answer without the wake word belongs to who was asked
        time.sleep(0.3)
        Model.replies.put([("get", {"d": 2, "p": ["2.1"]})])
        Model.replies.put("现在二十一度半，要开空调吗？")
        say("热不热", "小明")
        prompt()
        _, _, m = prompt()
        assert json.loads(m[-1]["content"])[0]["value"] == 21.5, m[-1]
        cloud.expect("say", "现在二十一度半，要开空调吗？")
        Model.replies.put("好的。")
        say("不用", manual=True)
        assert "[说话人: 小明] 不用" in prompt()[1]
        cloud.expect("say", "好的。")

        # the lock: a yes the user never gave does not count
        time.sleep(0.3)
        Model.replies.put([write(False, "门开了。", "lock", True)])
        Model.replies.put("要打开大门锁吗？")
        say("开门")
        prompt()
        assert "error" in json.loads(prompt()[2][-1]["content"])
        cloud.expect("say", "要打开大门锁吗？")
        Model.replies.put([write(False, "门开了。", "lock", True)])
        say("打开", manual=True)
        prompt()
        assert gateway.writes.get(timeout=4) == ("lock", 2, 1, False)
        cloud.expect("say", "门开了。")

        # the speaker's own volume, without the model; not above the limit
        time.sleep(0.3)
        say("音量调到三十")
        assert gateway.writes.get(timeout=4) == ("", 2, 1, 30)
        cloud.expect("say", "音量30。")
        time.sleep(0.3)
        say("音量调到一百")
        cloud.expect("say", "音量最多只能调到80。")

        # an alarm; one in the past is refused and does not stay behind
        time.sleep(0.3)
        alarm = {"datetime": "2027-01-01T07:00:00", "repeat": "ONCE", "event": "开会", "say": "七点提醒你开会。"}
        Model.replies.put([("set_alarm", dict(alarm, datetime="2020-01-01T07:00:00"))])
        Model.replies.put([("set_alarm", alarm)])
        say("七点提醒我开会")
        prompt()
        assert "error" in json.loads(prompt()[2][-1]["content"])
        cloud.expect("say", "七点提醒你开会。")
        assert [(a["type"], a["datetime"]) for a in alarms.list] == [("REMINDER", alarm["datetime"])]

        # music from the server: the best match begins, and the model sees what it was and what else there is
        time.sleep(0.3)
        Model.replies.put([("play_music", {"query": "周杰伦 晴天"})])
        Model.replies.put("来听周杰伦的晴天。")
        say("放周杰伦的晴天")
        prompt()
        found = json.loads(prompt()[2][-1]["content"])
        assert found == {"ok": True, "starting": "晴天 - Jay Chou", "others": [{"title": "晴天（Live） - A、B", "uri": "s://track/2"}]}, found
        assert MusicServer.asked.get(timeout=4) == ("music/search", {"search_query": "周杰伦 晴天", "media_types": ["track"], "limit": 5})
        assert MusicServer.asked.get(timeout=4) == ("player_queues/play_media", {"queue_id": "me", "media": "s://track/1", "option": "replace"})
        cloud.expect("say", "来听周杰伦的晴天。")

        # the other one, after what plays; nothing found; and one that fails later is owned up to
        time.sleep(0.3)
        Model.replies.put([("play_music", {"uri": "s://track/2", "later": True})])
        Model.replies.put([("play_music", {"query": "没有这首"})])
        Model.replies.put([("play_music", {"uri": "s://track/broken"})])
        Model.replies.put("试试这首。")
        say("下一首放现场版")
        prompt()
        prompt()
        assert MusicServer.asked.get(timeout=4) == ("player_queues/play_media", {"queue_id": "me", "media": "s://track/2", "option": "add"})
        assert json.loads(prompt()[2][-1]["content"]) == {"error": "没有找到"}
        prompt()
        cloud.expect("say", "试试这首。")
        cloud.expect("say", "音乐没能放出来，音乐服务器出了点问题。")
        while not MusicServer.asked.empty():
            MusicServer.asked.get()

        # skipping is the server's while its stream plays; the model knows what plays
        time.sleep(0.3)
        c = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        c.connect(path("assistant.sock"))

        def local(**m):
            c.send(json.dumps(m).encode())
            return json.loads(c.recv(65536))

        assert local(op="media", action="play", url=files + "/long", title="Jay Chou - 晴天", id="dlna-1-1")["ok"]
        while local(op="status")["media"]["state"] != "playing":
            time.sleep(0.05)
        say("下一首")
        assert MusicServer.asked.get(timeout=4) == ("player_queues/next", {"queue_id": "me"})
        time.sleep(0.3)
        Model.replies.put("是晴天。")
        say("这是什么歌")
        assert "音箱在放：Jay Chou - 晴天" in prompt()[1]
        cloud.expect("say", "是晴天。")
        assert local(op="media", action="stop")["ok"]
        c.close()

        # Xiaomi as a tool: acts silently, or takes the turn
        time.sleep(0.3)
        cloud.script["打开客厅空调"] = [("Template", "Toast", {"text": "好的"})]
        Model.replies.put([("ask_xiaomi", {"text": "打开客厅空调", "silent": True})])
        Model.replies.put("已经让小爱去开了。")
        say("客厅空调打开")
        prompt()
        cloud.expect("Nlp", "打开客厅空调", True)
        assert "好的" in prompt()[2][-1]["content"]
        cloud.expect("say", "已经让小爱去开了。")
        time.sleep(0.3)
        Model.replies.put([("ask_xiaomi", {"text": "放周杰伦的歌", "silent": False})])
        say("来点周杰伦")
        prompt()
        cloud.expect("Nlp", "放周杰伦的歌", False)

        # an infrared air conditioner, in any room: one click for the whole state, what is not said stays
        time.sleep(0.3)
        climate = lambda reply, **a: [("set_climate", dict({"d": 4, "say": reply}, **a))]
        Model.replies.put(climate("空调20度。", temperature=20))
        say("卧室空调20度")
        system, user, _ = prompt()
        assert "#4 空调 | 房间:卧室 | 类型:air-conditioner | 红外，用 set_climate，其他功能用 remote 查" in system and "ir.2" not in system, system
        assert "卧室“空调”#4 关着，之前是制热 22度 风速自动 风向自动" in user, user
        cloud.expect("say", "空调20度。")
        assert MiHome.clicks.get(timeout=4) == "M1_T20_S0"
        # learned; and off is off
        time.sleep(0.3)
        say("卧室空调20度")
        cloud.expect("say", "空调20度。")
        assert MiHome.clicks.get(timeout=4) == "M1_T20_S0" and Model.asked.empty()
        time.sleep(0.3)
        Model.replies.put(climate("空调关了。", power=False))
        say("关掉卧室空调")
        prompt()
        cloud.expect("say", "空调关了。")
        # this code is here: sent from here, and the cloud has no part in it
        assert gateway.infrared.get(timeout=4) == ("play", None, "cP1") and MiHome.clicks.empty()
        time.sleep(0.3)
        Model.replies.put([("get", {"d": 4, "p": ["2.1"]})])
        Model.replies.put("之前是二十度。")
        say("卧室空调之前多少度")
        prompt()
        assert "制热 20度" in prompt()[2][-1]["content"]
        cloud.expect("say", "之前是二十度。")
        # its code is here, and nobody at the cloud: it works all the same
        time.sleep(0.3)
        MiHome.down = True
        Model.replies.put(climate("空调二十度低风。", temperature=20, fan="low"))
        say("卧室空调二十度低风")
        prompt()
        cloud.expect("say", "空调二十度低风。")
        assert gateway.infrared.get(timeout=4) == ("play", None, "cM1_T20_S1") and MiHome.clicks.empty()
        assert json.loads((home / "ir.json").read_text())["ir.2"]["state"] == {"direct": 0, "mode": 1, "power_off": 0, "speed": 1, "temperature": 20}
        MiHome.down = False
        # what it cannot do is not sent
        time.sleep(0.3)
        Model.replies.put(climate("自动25度。", mode="auto", temperature=25))
        Model.replies.put("自动模式不能设温度。")
        say("卧室空调自动25度")
        prompt()
        assert "不能设温度" in prompt()[2][-1]["content"]
        cloud.expect("say", "自动模式不能设温度。")
        assert MiHome.clicks.empty()

        # what the short cut leaves out: the model looks what the remote has, and presses that
        for ask, key in (("卧室空调出风口摆动", "M1_T20_S2"), ("关掉卧室空调的灯光", "灯光")):
            time.sleep(0.3)
            Model.replies.put([("remote", {"action": "list", "d": 4})])
            Model.replies.put([("remote", {"action": "send", "d": 4, "name": key, "say": "好了。"})])
            say(ask)
            assert "说做不到之前" in prompt()[0]
            listed = prompt()[2][-1]["content"]
            assert '"now":"M1_T20_S1"' in listed.replace(" ", "") or key == "灯光", listed
            assert "灯光" in listed and "风向" in listed, listed
            cloud.expect("say", "好了。")
            assert MiHome.clicks.get(timeout=4) == {"灯光": 7}.get(key, key)

        # the missing codes are fetched, and only held
        known = ["P1"] + [f"M{m}{t}_S{f}" for m, t in ((0, "_T26"), (1, "_T20"), (1, "_T22"), (2, "")) for f in range(4)]
        other = Path(path("other"))
        other.mkdir()
        (other / "micloud.json").write_text((home / "micloud.json").read_text())
        (other / "ir.json").write_text((home / "ir.json").read_text())
        (other / "ir-8505.json").write_text(json.dumps({"can": None, "codes": {k: code(k) for k in known[2:-1]}}))
        r = subprocess.run([AGENT, "codes"], env=dict(env, LX06_AGENT_HOME=str(other)), stdout=subprocess.PIPE, timeout=20)
        assert r.returncode == 0 and r.stdout == b"3 new, 0 missing\n", r
        assert [gateway.infrared.get(timeout=1) for _ in range(3)] == [("hold", k, None) for k in (known[0], known[1], known[-1])]
        assert json.loads((other / "ir-8505.json").read_text())["codes"] == {k: code(k) for k in known} and gateway.infrared.empty()
        # on demand: the running agent does it, not a second one
        r = subprocess.run([AGENT, "codes"], env=env, stdout=subprocess.PIPE, timeout=5)
        assert r.returncode == 0 and b"the running agent" in r.stdout, r
        wait = time.time() + 5
        while (home / "ir.now").exists():
            assert time.time() < wait, "the agent did not notice"
            time.sleep(0.1)

        # a button of a real remote: learned, announced, in the prompt, sent, then sent without the model
        def sent():  # the agent is still fetching codes, too
            while (x := gateway.infrared.get(timeout=2))[0] == "hold":
                pass
            return x

        time.sleep(0.3)
        Model.replies.put([("remote", {"action": "learn", "name": "电视开机", "say": "请对着我按一下开机键。"})])
        say("学一下电视的开机键")
        assert "学过的按键：（还没有）" in prompt()[0]
        cloud.expect("say", "请对着我按一下开机键。")
        assert sent() == ("learn", "电视开机", None)
        gateway.pressed = "learned-code"
        cloud.expect("say", "电视开机学会了。")
        time.sleep(0.3)
        Model.replies.put([("remote", {"action": "send", "name": "电视开机", "say": "电视打开了。"})])
        say("打开电视")
        assert "学过的按键：电视开机。" in prompt()[0]
        cloud.expect("say", "电视打开了。")
        assert sent() == ("play", None, "learned-code")
        time.sleep(0.3)
        say("打开电视")
        cloud.expect("say", "电视打开了。")
        assert sent() == ("play", None, "learned-code") and Model.asked.empty()
        assert json.loads((home / "buttons.json").read_text()) == {"电视开机": {"code": "learned-code", "freq": 38000}}

        # Bluetooth
        time.sleep(0.3)
        Model.replies.put([("bluetooth", {"action": "connect", "device": "小明", "say": "手机连上了。"})])
        say("连上小明的手机")
        prompt()
        assert gateway.writes.get(timeout=4) == ("bt", "AA:BB:CC:DD:EE:FF")
        cloud.expect("say", "手机连上了。")

        # a learned toggle that fails is not run again blindly: the model hears what happened
        time.sleep(0.3)
        Model.replies.put([("do", {"d": 1, "a": "2.1", "say": "切换了。"})])
        say("切换书房灯")
        prompt()
        cloud.expect("say", "切换了。")
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, "action")
        time.sleep(0.3)
        gateway.toggle_code = -4004
        Model.replies.put("灯没有反应。")
        say("切换书房灯")
        assert "系统已照学过的方式执行过：do " in prompt()[1]
        cloud.expect("say", "灯没有反应。")
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, "action")

        # the model starts while the user is still being listened to; nothing is done before they are done
        time.sleep(0.3)
        cloud.finish.clear()
        cloud.partials = ["关掉", "关掉书房灯"]
        Model.replies.put([write(False, "书房灯关了。")])
        say("关掉书房灯。")
        assert "关掉书房灯" in prompt()[1]
        time.sleep(0.3)
        assert gateway.writes.empty()
        cloud.finish.set()
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, False)
        cloud.expect("say", "书房灯关了。")
        # not what they said in the end
        time.sleep(0.3)
        cloud.finish.clear()
        cloud.partials = ["打开大门锁"]
        Model.replies.put([write(True, "x", "lock")])
        say("打开大门锁的灯")
        prompt()
        Model.replies.put("它没有灯。")
        cloud.finish.set()
        assert "打开大门锁的灯" in prompt()[1]
        cloud.expect("say", "它没有灯。")
        cloud.partials = []

        # "when the door opens": what the lock reports is looked up only now, then listened for
        time.sleep(0.3)
        rule = {"name": "开门时", "d": 3, "speak": "有人开门了。", "task": "打开书房灯", "say": "好，开门就开灯。"}
        Model.replies.put([("list_events", {"d": 3})])
        Model.replies.put([("watch", dict(rule, e="2.9"))])
        Model.replies.put([("watch", dict(rule, e="2.1020", args='{"3":2}'))])
        say("开门的时候开书房灯，并且说有人开门了")
        assert "lock-event" not in prompt()[0], "events stay out of the prompt"
        found = json.loads(prompt()[2][-1]["content"])["events"]
        assert found[0]["e"] == "2.1020" and "2=Unlock" in found[0]["args"]["3"], found
        assert "error" in json.loads(prompt()[2][-1]["content"]), "it has no such event"
        cloud.expect("say", "好，开门就开灯。")
        time.sleep(0.3)
        door = lambda action: gateway.report("event_occured", {"did": "lock", "siid": 2, "eiid": 1020, "arguments": [{"piid": 3, "value": action}]})
        door(1)
        time.sleep(0.2)
        assert Model.asked.empty() and gateway.writes.empty()
        Model.replies.put([("set", {"d": 1, "p": "2.1", "v": "true", "say": "灯开了。"})])  # nobody asked to hear that
        Model.replies.put("好")
        door(2)
        cloud.expect("say", "有人开门了。")
        assert "自动执行" in prompt()[1]
        prompt()
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, True)
        # a rule cannot say yes to itself
        time.sleep(0.3)
        Model.replies.put([("watch", {"name": "灯关时", "d": 1, "p": "2.1", "v": "false", "once": True, "task": "打开大门锁", "say": "好。"})])
        say("关灯后开锁")
        prompt()
        cloud.expect("say", "好。")
        time.sleep(0.3)
        Model.replies.put([write(False, "x", "lock", True)])
        Model.replies.put("好")
        gateway.report("properties_changed", [{"did": "lamp", "siid": 2, "piid": 1, "value": False}])
        prompt()
        assert "error" in json.loads(prompt()[2][-1]["content"])
        assert [r["name"] for r in json.loads((home / "rules.json").read_text())] == ["开门时"], "once"

        # "when somebody touches the light": any change; a value that is missing is not taken for one
        time.sleep(0.3)
        def lamp(on):
            gateway.props["lamp", 2, 1] = on
            gateway.report("properties_changed", [{"did": "lamp", "siid": 2, "piid": 1, "value": on}])
        gateway.props["lamp", 2, 1] = False
        touched = {"name": "动灯时", "d": 1, "p": "2.1", "once": True, "speak": "有人动灯了。", "say": "好的，记下了。"}
        Model.replies.put([("watch", dict(touched, op="="))])
        Model.replies.put([("watch", touched)])
        say("有人动书房灯就告诉我")
        prompt()
        assert "changed" in json.loads(prompt()[2][-1]["content"])["error"]
        cloud.expect("say", "好的，记下了。")
        time.sleep(0.3)
        lamp(False)  # the same again is no change
        lamp(True)
        cloud.expect("say", "有人动灯了。")

        # "on by somebody: off, off by somebody: on": fixed commands need no model, do not wait for the user, and
        # what they do themselves sets off nothing. The first command is not heard and is given once more.
        time.sleep(0.3)
        gateway.props["lamp", 2, 1] = False
        both = [("watch", {"name": n, "d": 1, "p": "2.1", "v": now, "do": [{"tool": "set", "args": json.dumps({"d": 1, "p": "2.1", "v": then})}], "say": "好。"})
                for n, now, then in (("开了就关", "true", "false"), ("关了就开", "false", "true"))]
        Model.replies.put([("watch", dict(both[0][1], do=[{"tool": "set", "args": json.dumps({"d": 3, "p": "2.1", "v": "true"})}]))])
        Model.replies.put([("watch", {k: v for k, v in both[0][1].items() if k != "d"})])  # seen live: only in `do`
        Model.replies.put(both)
        say("书房灯有人开就关掉，有人关就打开")
        prompt()
        assert "error" in json.loads(prompt()[2][-1]["content"]), "nobody could say yes to a lock"
        assert "缺少 d" in json.loads(prompt()[2][-1]["content"])["error"], "and not that it cannot be done"
        cloud.expect("say", "好。")
        time.sleep(0.3)
        assert Model.asked.empty() and gateway.writes.empty()
        thinking = threading.Event()
        Model.replies.put(thinking)
        say("讲个长故事")
        prompt()
        gateway.unheard = 1
        lamp(True)
        assert gateway.writes.get(timeout=3) == ("lamp", 2, 1, False), "while the user is being answered"
        lamp(False)
        time.sleep(0.5)
        assert gateway.writes.empty(), "that was the speaker itself"
        time.sleep(3)
        lamp(True)
        assert gateway.writes.get(timeout=3) == ("lamp", 2, 1, False), "and again somebody"
        Model.replies.put("讲完了。")
        thinking.set()
        assert Model.asked.get(timeout=8)
        cloud.expect("say", "讲完了。")
        rules = json.loads((home / "rules.json").read_text())
        time.sleep(0.3)
        Model.replies.put([("unwatch", {"id": r["id"], "say": "都删了。"}) for r in rules if r["name"] in ("开了就关", "关了就开")])
        say("别管书房灯了")
        prompt()
        cloud.expect("say", "都删了。")

        # a new conversation: said plainly it needs no model, otherwise there is a tool; nothing of the old one is left
        for words, tool in (("开个新对话", False), ("刚才那些你就当没听过", True)):
            time.sleep(0.3)
            Model.replies.put("记住了，暗号是西瓜。")
            say("这次的暗号是西瓜")
            prompt()
            cloud.expect("say", "记住了，暗号是西瓜。")
            time.sleep(0.3)
            if tool:
                Model.replies.put([("clear_conversation", {"say": "好，都清掉了。", "delete": True})])
            say(words)
            if tool:
                assert "西瓜" in str(prompt()[2][1:])
            cloud.expect("say", "好，都清掉了。" if tool else "好，新对话开始了。")
            time.sleep(0.3)
            Model.replies.put("不知道。")
            say("暗号是什么")
            asked = prompt()[2]
            assert "西瓜" not in str(asked) and len(asked) == 2, asked
            cloud.expect("say", "不知道。")
            # the web page still has the old one, unless it was to be forgotten
            kept = [json.loads(x) for f in (home / "talks").iterdir() for x in f.read_text().split("\n") if x]
            assert len([x for x in kept if x["text"] == "这次的暗号是西瓜" and x["reply"] == "记住了，暗号是西瓜。" and x["from"] == "voice"]) == 1, kept

        # what waits and depends on conditions becomes a script: another agent writes it, tries it out and announces it
        time.sleep(0.3)
        gateway.props["lamp", 2, 1] = False
        body = """if get(lamp, "2.1") == false { set(lamp, "2.1", true); }
            save("n", (load("n") ?? 0) + 1);
            if wait_event(door, "2.1020", #{"3": 1}, SECS) == () { say(`第${load("n")}次，门还没关。`); }"""
        def draft(**more):
            return dict({"name": "开门后", "d": 3, "e": "2.1020", "args": '{"3":2}', "devices": '{"door":3,"lamp":1}', "script": body.replace("SECS", "1.5"), "scenes": json.dumps([
                {"about": "没关", "event": {"args": {"3": 2}}, "values": [{"device": "lamp", "p": "2.1", "v": False}]},
                {"about": "关了", "event": {"args": {"3": 2}}, "later": [{"after": 1, "device": "door", "e": "2.1020", "args": {"3": 1}}]}])}, **more)
        Model.replies.put([("automate", {"request": "开门就开书房灯，一会儿没关门就提醒", "say": "我想一下，弄好告诉你。"})])
        Model.replies.put([("list_events", {"d": 3})])
        Model.replies.put([("finish", {})])
        Model.replies.put([("test", draft(script="set(lamb, \"2.1\", true)"))])
        Model.replies.put([("test", draft())])
        Model.replies.put([("finish", {})])
        say("开门就开书房灯，一会儿没关就提醒我")
        cloud.expect("say", "我想一下，弄好告诉你。")
        prompt()
        assert "Rhai" in str(prompt()[2][0])
        prompt()
        assert "error" in json.loads(prompt()[2][-1]["content"]), "nothing was tried yet"
        failed = json.loads(prompt()[2][-1]["content"])
        assert "lamb" in str(failed["scenes"]) and not failed["passed"], failed
        tried = json.loads(prompt()[2][-1]["content"])
        scenes = tried["scenes"]
        assert "第1次" in str(scenes[0]["trace"]) and "第1次" not in str(scenes[1]["trace"]) and gateway.writes.empty(), tried
        assert tried["passed"] and not tried["unseen"] and len(scenes) == 5 and "停在 true" in str(scenes[4]["trace"]), tried
        cloud.expect("say", "“开门后”设好了。")
        time.sleep(3)  # the older rule of the same door may run again
        rules = {r["name"]: r["id"] for r in json.loads((home / "rules.json").read_text())}
        Model.replies.put([("unwatch", {"id": rules["开门时"], "say": "好的。"})])
        say("开门时不用说有人开门了")
        prompt()
        cloud.expect("say", "好的。")
        time.sleep(0.3)
        door(2)
        assert gateway.writes.get(timeout=2) == ("lamp", 2, 1, True)
        cloud.expect("say", "第1次，门还没关。")
        door(2)
        time.sleep(0.5)
        door(1)
        time.sleep(1.5)
        door(2)  # begun anew by the next one, which is taken back
        time.sleep(0.5)
        saved = [r for r in json.loads((home / "rules.json").read_text()) if r["name"] == "开门后"][0]
        assert saved["saved"] == {"n": 3}, saved
        Model.replies.put([("unwatch", {"id": rules["开门后"], "say": "取消了。"})])
        say("别管门了")
        prompt()
        cloud.expect("say", "取消了。")
        assert Model.asked.empty(), "none of that asked the model"

        # what no scene comes to is not accepted, nor an event the lock has never sent, unless the user hears of it.
        # And a script that waits outlives the agent, without doing anything twice.
        time.sleep(0.3)
        patient = 'set(lamp, "2.1", true);\nwait(7);\nsay("时间到了。");'
        def rare(script, args='{"3":9}', scene=9):
            return draft(name="很少见", args=args, script=script, scenes=json.dumps([{"about": "a", "event": {"args": {"3": scene}}}]))
        Model.replies.put([("automate", {"request": "转述的需求", "say": "我想想。"})])
        Model.replies.put(None)
        Model.replies.put([("test", rare(patient, scene=1))])
        Model.replies.put([("test", rare(patient + '\nif event == () { sya("?"); say("x"); }'))])
        Model.replies.put([("test", rare(patient))])
        Model.replies.put([("finish", {})])
        Model.replies.put([("finish", {"doubt": "不过门锁还没这样报过。"})])
        say("门锁报九的时候开灯，过会儿告诉我")
        cloud.expect("say", "我想想。")
        prompt()
        asked = prompt()[2][-1]["content"]
        assert "转述的需求" in asked and "门锁报九的时候开灯，过会儿告诉我" in asked, asked
        assert "想得太久" in prompt()[2][-1]["content"]
        r = json.loads(prompt()[2][-1]["content"])
        assert "没有一个情景会触发" in str(r["wrong"]), r
        r = json.loads(prompt()[2][-1]["content"])
        assert "第 4 行" in r["not_run"][0] and "没有一个情景走到" in str(r["wrong"]), r
        r = json.loads(prompt()[2][-1]["content"])
        assert r["passed"] and "从来不是 9" in r["unseen"][0], r
        assert "没见过" in json.loads(prompt()[2][-1]["content"])["error"]
        cloud.expect("say", "“很少见”设好了。不过门锁还没这样报过。")
        time.sleep(0.3)
        door(9)
        assert gateway.writes.get(timeout=2) == ("lamp", 2, 1, True)
        t = time.monotonic()
        while not list((home / "runs").glob("*")):
            time.sleep(0.05)
        procs[1].kill()
        procs[1].wait(5)
        procs[1] = subprocess.Popen([AGENT], stderr=log, env=env)
        time.sleep(4)
        cloud.expect("say", "时间到了。")
        assert 6 < time.monotonic() - t < 10 and gateway.writes.empty(), "where it was, and to the same end"
        time.sleep(0.3)
        assert not list((home / "runs").glob("*"))
        rule = json.loads((home / "rules.json").read_text())[-1]
        went = json.loads((home / "history.json").read_text())[str(rule["id"])]
        assert "重启过" in str(went) and went[-1]["end"] == "做完了", went
        Model.replies.put([("list_watches", {"id": rule["id"]})])
        Model.replies.put([("unwatch", {"id": rule["id"], "say": "删了。"})])
        say("刚才那个怎么样了，删掉吧")
        prompt()
        assert "时间到了" in prompt()[2][-1]["content"]
        cloud.expect("say", "删了。")
        time.sleep(0.3)
        assert str(rule["id"]) not in json.loads((home / "history.json").read_text())

        # the first sentence does not wait for the rest
        time.sleep(0.3)
        rest = threading.Event()
        Model.replies.put(("今天是晴天。明天", rest, "有雨。"))
        say("说说天气")
        prompt()
        cloud.expect("say", "今天是晴天。")
        rest.set()
        cloud.expect("say", "明天有雨。")
        time.sleep(0.2)
        assert any("今天是晴天。明天有雨。" in f.read_text() for f in (home / "talks").iterdir())

        # a model that does not begin is asked again
        time.sleep(0.3)
        late = threading.Event()
        Model.replies.put(late)
        Model.replies.put("在这里。")
        say("你在哪")
        prompt()
        prompt()
        cloud.expect("say", "在这里。")
        late.set()

        # the model is down after something was done: Xiaomi must not do it again
        time.sleep(0.3)
        Model.replies.put([("bluetooth", {"action": "connect", "device": "", "say": ""})])
        Model.replies.put(400)
        say("连手机")
        prompt()
        prompt()
        assert gateway.writes.get(timeout=4) == ("bt", "AA:BB:CC:DD:EE:FF")
        cloud.expect("say", "抱歉，我这边出错了。")

        # the model is down: Xiaomi answers
        time.sleep(0.5)
        Model.replies.put(400)
        say("讲个笑话")
        prompt()
        cloud.expect("Nlp", "讲个笑话", False)

        # a new wake word does not wait for an answer nobody wants any more
        time.sleep(0.5)
        stuck = threading.Event()
        Model.replies.put(stuck)
        say("写一首长诗")
        prompt()
        time.sleep(0.2)
        Model.replies.put("在的。")
        t = time.monotonic()
        say("在吗")
        _, _, m = prompt()
        assert "写一首长诗" not in json.dumps(m, ensure_ascii=False), "abandoned turns are forgotten"
        cloud.expect("say", "在的。")
        assert time.monotonic() - t < 2
        assert gateway.writes.empty() and Model.asked.empty() and Model.replies.empty()
        stuck.set()

        # another agent, over MCP: its own device numbers, no model, no lock
        def rpc(method, params=None, token=TOKEN):
            req = urllib.request.Request(f"http://127.0.0.1:{mcp_port}/mcp", json.dumps(
                {"jsonrpc": "2.0", "id": 7, "method": method, "params": params or {}}).encode(), {"Authorization": f"Bearer {token}"})
            with urllib.request.urlopen(req, timeout=10) as r:
                m = json.load(r)
            assert m["id"] == 7, m
            return m["result"]

        def tool(name, /, ok=True, **args):
            r = rpc("tools/call", {"name": name, "arguments": args})
            assert r["isError"] != ok, (name, args, r)
            return r["content"][0]["text"]

        try:
            rpc("ping", token="x" * 20)
            raise AssertionError("anybody gets in")
        except urllib.error.HTTPError as e:
            assert e.code == 401
        assert rpc("initialize", {"protocolVersion": "2025-06-18"})["protocolVersion"] == "2025-06-18"
        listed = {t["name"]: t["inputSchema"] for t in rpc("tools/list")["tools"]}
        assert "remember" not in listed and "say" not in listed["watch"]["required"] and set(listed["set"]["properties"]) == {"d", "p", "v"}
        devices = tool("devices")
        ids = {n: re.search(f"#([0-9a-f]{{6}}) {n} ", devices)[1] for n in ("书房灯", "大门锁", "音箱本机")}
        assert "lamp" not in devices and "2.1 on (bool,rwn)" in devices, devices
        assert json.loads(tool("set", d=ids["书房灯"], p="2.1", v="true"))["readback"]["value"] is True
        assert gateway.writes.get(timeout=4) == ("lamp", 2, 1, True)
        tool("set", False, d=ids["大门锁"], p="2.1", v="true")
        tool("set", False, d="1", p="2.1", v="true")
        tool("get", d=ids["书房灯"], p=["2.1"])
        assert tool("list_alarms").startswith("[")
        n = json.loads(tool("watch", name="开灯时", d=ids["书房灯"], p="2.1", v="true", speak="灯开了"))["id"]
        watches = tool("list_watches")
        assert ids["书房灯"] in watches and "lamp" not in watches, watches
        tool("unwatch", id=n)
        n = json.loads(tool("watch", name="灯开着", d=ids["书房灯"], p="2.1", v="true", now=True, speak="灯本来就开着"))["id"]
        cloud.expect("say", "灯本来就开着")
        tool("unwatch", id=n)
        tool("media", False, action="pause")
        tool("say", text="**快递到了**")
        cloud.expect("say", "快递到了")

        # a long conversation: at 60% of the context it is summarized, without anyone waiting for it
        def chat(text, reply):
            time.sleep(0.3)
            Model.replies.put(reply)
            say(text)
            m = prompt()[2]
            cloud.expect("say", reply)
            return m
        while not Model.asked.empty():  # the second try of the abandoned poem still waits for an answer
            Model.asked.get()
            Model.replies.put("没人听了。")
        everything = lambda m: json.dumps(m, ensure_ascii=False)
        logged = lambda what: what in Path(path("log")).read_text()
        assert logged("context 1000 tokens")
        chat("我叫阿明", "你好阿明。")
        Model.tokens = 600
        chat("今天真累", "早点休息。")
        time.sleep(0.2)
        assert Model.asked.empty(), "not yet"
        Model.tokens = 601
        chat("讲个笑话", "从前有座山。")
        m = prompt()[2]
        assert "压缩成一份摘要" in m[-1]["content"] and "我叫阿明" in everything(m) and "今天真累" not in everything(m), m
        Model.replies.put(503)
        Model.replies.put(503)
        prompt()  # tried twice, and again after the next answer; nothing is lost meanwhile
        m = chat("再讲一个", "山里有座庙。")
        assert "我叫阿明" in everything(m) and "从前有座山" in everything(m), m
        prompt()
        slow = threading.Event()
        Model.replies.put(("用户叫", slow, "阿明，讲过笑话。"))
        m = chat("还有呢", "庙里有个和尚。")  # the summary is not there yet
        assert "我叫阿明" in everything(m), m
        Model.tokens = 100
        slow.set()
        time.sleep(0.3)
        m = chat("然后呢", "讲完了。")
        assert m[1]["role"] == "user" and "用户叫阿明，讲过笑话。" in m[1]["content"] and m[2]["role"] == "assistant", m[:3]
        assert "我叫阿明" not in everything(m) and "今天真累" not in everything(m)
        assert all(t in everything(m) for t in ("讲个笑话", "再讲一个", "还有呢", "庙里有个和尚")), m
        time.sleep(0.2)
        assert Model.asked.empty() and logged("became a summary")
        assert gateway.writes.empty() and Model.replies.empty()
        assert all(p.poll() is None for p in procs)
        for f in home.rglob("*"):
            assert f.is_dir() or f.name in ("agent.toml",) or f.parent.name == "spec" or f.stat().st_mode & 0o77 == 0, f
        print("agent: ok")
    except BaseException:
        log.flush()
        print(Path(path("log")).read_text(), file=sys.stderr)
        raise
    finally:
        for p in procs:
            p.terminate()
        for p in procs:
            p.wait(5)


if __name__ == "__main__":
    main()
