#!/usr/bin/env python3
"""lx06-agent as the web page (lx06-admin) meets it: its socket, against a fake model, gateway and Xiaomi account."""
import http.server
import json
import os
import queue
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

sys.argv += ["", ""]
from agent_test import Gateway, Model, service  # noqa: E402

AGENT = sys.argv[1]


class Account(http.server.BaseHTTPRequestHandler):
    """account.xiaomi.com: the phone scans as soon as `scanned` is set."""
    scanned = threading.Event()

    def log_message(self, *_):
        pass

    def do_GET(self):
        base, cookie = f"http://127.0.0.1:{self.server.server_address[1]}", None
        if self.path.startswith("/longPolling/loginUrl"):
            body = {"loginUrl": f"{base}/scan?ticket=T1CKET", "lp": f"{base}/lp", "timeout": 60}
        elif self.path == "/lp":
            Account.scanned.wait(10)
            body = {"ssecurity": "c2Vj", "userId": 123456789, "passToken": "PA55", "location": f"{base}/sts"}
        else:
            body, cookie = {}, "serviceToken=S3RVICE; Path=/"
        body = ("&&&START&&&" + json.dumps(body)).encode()
        self.send_response(200)
        if cookie:
            self.send_header("Set-Cookie", cookie)
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)


def server(handler):
    s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), handler)
    s.daemon_threads = True
    threading.Thread(target=s.serve_forever, daemon=True).start()
    return f"http://127.0.0.1:{s.server_address[1]}"


def main():
    tmp = tempfile.TemporaryDirectory(prefix="lx06-web-test-")
    path = lambda n: os.path.join(tmp.name, n)
    gateway = Gateway()
    service(path("miot.sock"), gateway.answer)
    service(path("alarm.sock"), lambda m, _: {"ok": True, "alarms": []})
    said = queue.Queue()
    speech = {"brain": "agent", "tts.provider": "xiaomi", "wake.sound": "stock", "openai.key": False}
    refuse = queue.Queue()  # what the trials of a voice fail with

    def assistant(m, _):
        if m["op"] == "config":
            return {"op": "config", "ok": True, "set": speech}
        if m["op"] == "config.set":
            speech.update(m["set"])
        if "with" in m and not refuse.empty():
            said.put(m)
            return {"op": "say", "ok": False, "error": refuse.get()}
        if m["op"] not in ("brain", "status"):
            said.put(m)
        return {"op": m["op"], "ok": True, "active": True, "media": {}}
    service(path("assistant.sock"), assistant)
    home = Path(path("home"))
    (home / "spec").mkdir(parents=True)
    for n, name, kind, prop, fmt in ((1, "书房灯", "light", "on", "bool"), (2, "温度计", "temperature-humidity-sensor", "temperature", "float"), (3, "大门锁", "lock", "on", "bool")):
        (home / f"spec/p-{n}.json").write_text(json.dumps({"model": "x", "name": name, "spec": {
            "type": f"urn:miot-spec-v2:device:{kind}:0:x:1", "services": [{"iid": 2, "type": f"urn:miot-spec-v2:service:{kind}:0", "properties": [
                {"iid": 1, "type": f"urn:miot-spec-v2:property:{prop}:0", "format": fmt, "access": ["read", "write", "notify"]}]}]}}))
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        mcp_port = probe.getsockname()[1]
    conf = home / "agent.toml"
    conf.write_text(f'provider = "openai-chat"\nmodel = "m"  # the good one\nbase_url = "{server(Model)}/"\napi_key = "k"\n[mcp]\nlisten = "127.0.0.1:{mcp_port}"\n')
    env = dict(os.environ, LX06_RUN=tmp.name, LX06_AGENT_HOME=str(home), LX06_ADMIN_SOCKET=path("admin.sock"), LX06_MI_ACCOUNT=server(Account), LX06_MIOT_API="http://127.0.0.1:9")
    log = open(path("log"), "w")

    def start():
        p = subprocess.Popen([AGENT], stderr=log, env=env)
        end = time.monotonic() + 8
        while True:
            try:
                if (home / "catalog.json").exists() and api("status"):
                    time.sleep(0.2)
                    return p
            except (ConnectionError, FileNotFoundError):
                pass
            assert time.monotonic() < end, "agent not ready"
            time.sleep(0.05)

    def lines(op, **args):
        with socket.socket(socket.AF_UNIX) as s:
            s.settimeout(30)
            s.connect(path("admin.sock"))
            s.sendall(json.dumps(dict(args, op=op)).encode() + b"\n")
            for x in s.makefile():
                yield json.loads(x)

    def api(op, **args):
        r, = lines(op, **args)
        return r

    def chat(text, *replies, talk=None):
        for r in replies:
            Model.replies.put(r)
        out = [x for x in lines("chat", text=text, talk=talk, who="小明") if "wait" not in x]
        return out, [Model.asked.get(timeout=2) for _ in replies]

    def mcp(token):
        req = urllib.request.Request(f"http://127.0.0.1:{mcp_port}/mcp", b'{"jsonrpc":"2.0","id":1,"method":"ping"}', {"Authorization": f"Bearer {token}"})
        try:
            return urllib.request.urlopen(req, timeout=5).status
        except urllib.error.HTTPError as e:
            return e.code

    Model.search = "油价要涨。"
    p = start()
    try:
        # the endpoint is found to search the web, though it does so in another way than it talks
        end = time.monotonic() + 8
        while api("status")["search"] != "messages":
            assert time.monotonic() < end, api("status")
            time.sleep(0.1)
        probes = len(Model.searched)
        out, (first, m) = chat("油价会变吗", [("web_search", {"query": "国内油价明天调整吗"}), ("web_fetch", {"url": server(Model)})], "要涨。")
        assert "用 web_search 搜索" in first[0]["content"] and {"web_search", "web_fetch", "weather"} <= set(Model.tools), Model.tools
        assert json.loads(m[-2]["content"]) == {"answer": "油价要涨。", "sources": [{"title": "新闻", "url": "https://news/"}]}, m
        assert "只允许访问公网地址" in m[-1]["content"] and Model.searched[probes:] == ["国内油价明天调整吗"], m

        assert os.stat(path("admin.sock")).st_mode & 0o777 == 0o660

        # a conversation: what is done shows as it happens, and is kept
        out, (first, second) = chat("把书房灯打开", [("set", {"d": 1, "p": "2.1", "v": "true"})], "**灯**开了。\n- 读回是 true")
        assert gateway.writes.get(timeout=2) == ("lamp", 2, 1, True)
        assert "后台网页" in first[0]["content"] and "直接合成语音" not in first[0]["content"] and "[说话人: 小明] 把书房灯打开" in first[-1]["content"], first
        tool = [x["tool"] for x in out if "tool" in x][0]
        assert tool["name"] == "set" and tool["args"]["d"] == "书房灯" and not tool["error"] and '"value":true' in tool["result"], tool
        assert "".join(x.get("text", "") for x in out) == out[-1]["reply"] == "**灯**开了。\n- 读回是 true", out
        talk = out[-1]["talk"]
        kept = api("talk", id=talk)["exchanges"]
        assert [(x["text"], x["from"], x["who"], x["tools"][0]["name"]) for x in kept] == [("把书房灯打开", "web", "小明", "set")], kept
        assert api("talks")["talks"][0]["title"] == "把书房灯打开" and api("talks")["days"] == 7

        # the lock stays shut, whoever insists; the assistant is reached through the other brain
        out, (_, m) = chat("开门", [("set", {"d": 3, "p": "2.1", "v": "true", "confirmed": True}), ("media", {"action": "stop"}), ("ask_xiaomi", {"text": "放首歌"})], "不行。", talk=talk)
        assert "不能操作" in m[-3]["content"] and "error" not in m[-2]["content"] + m[-1]["content"] and gateway.writes.empty(), m
        assert said.get(timeout=1)["op"] == "media" and said.get(timeout=1)["silent"] is True and said.empty()
        assert "把书房灯打开" in str(m), "the same conversation"

        # an automation: written while we watch, with its trial; off, on, gone
        lamp = lambda v: gateway.listener.send(json.dumps({"method": "local.event", "params": {"method": "properties_changed", "params": [{"did": "lamp", "siid": 2, "piid": 1, "value": v}], "from": "blegw"}}).encode())
        lamp(True)
        lamp(False)
        draft = {"name": "开灯就关", "d": 1, "p": "2.1", "op": "=", "v": "true", "devices": '{"lamp":1}', "script": 'set(lamp, "2.1", false);', "scenes": json.dumps([{"about": "开了", "event": {"value": True, "old": False}}])}
        out, _ = chat("开灯马上关掉", [("automate", {"request": "书房灯一开就关", "say": "x"})], [("test", draft)], [("finish", {"doubt": "x"})], "写好了。")
        assert any("The trial passed" in x.get("note", "") for x in out) and "设好了" in str([x for x in out if "tool" in x]), out
        all_ = api("rules")
        r, = all_["rules"]
        assert (r["name"], r["request"], all_["devices"]["lamp"]) == ("开灯就关", "书房灯一开就关", "书房灯"), all_
        assert api("rule.trial", id=r["id"])["scenes"][0]["about"] == "开了"
        lamp(False)
        lamp(True)
        assert gateway.writes.get(timeout=2) == ("lamp", 2, 1, False)
        time.sleep(0.5)
        api("rule.off", id=r["id"], off=True)
        lamp(False)
        lamp(True)
        time.sleep(0.5)
        assert gateway.writes.empty() and api("rules")["rules"][0]["off"] and len(api("rules")["rules"][0]["history"]) == 1
        api("rule.off", id=r["id"], off=False)
        time.sleep(0.3)
        lamp(False)
        lamp(True)
        assert gateway.writes.get(timeout=2) == ("lamp", 2, 1, False)
        api("rule.remove", id=r["id"])
        assert api("rules")["rules"] == [] and "error" in api("rule.trial", id=r["id"]) and "error" in api("rule.remove", id=r["id"])

        # one that looks something up, and never hands it to the model that acts
        lamp(False)
        draft = dict(draft, name="开灯报油价", script='say(web_search("油价"));', scenes=json.dumps([{"about": "开了", "event": {"value": True, "old": False}, "answers": ["不变"]}]))
        bad = dict(draft, script='task(web_search("油价"));')
        out, asked = chat("开灯时报油价", [("automate", {"request": "书房灯一开就报油价", "say": "x"})], [("test", bad)], [("test", draft)], [("finish", {"doubt": "x"})], "写好了。")
        assert "web_search(" in asked[1][0]["content"] and "不能用 task" in asked[2][-1]["content"], asked[2]
        while not said.empty():
            said.get()
        lamp(True)
        assert "油价要涨" in str(said.get(timeout=5)) and Model.searched[-1] == "油价"
        r, = api("rules")["rules"]
        assert "web_search 油价 -> 油价要涨" in str(r["history"]) or time.sleep(0.5) or "油价要涨" in str(api("rules")["rules"][0]["history"])
        api("rule.remove", id=r["id"])

        # memory: the next sentence knows
        api("memory.add", about="小明", text="怕冷")
        fact, = api("memory")["facts"]
        api("memory.set", id=fact["id"], about="小明", text="怕热")
        assert "error" in api("memory.set", id=99, about="", text="x") and "error" in api("memory.add", about="", text="长" * 121)
        assert "(小明) 怕热" in chat("你好", "好")[1][0][0]["content"]
        api("memory.remove", what=f"m{fact['id']}")
        assert "怕热" not in chat("你好", "好")[1][0][0]["content"]

        # stop; one at a time
        stuck, seen = threading.Event(), queue.Queue()
        Model.replies.put(stuck)
        threading.Thread(target=lambda: [seen.put(x) for x in lines("chat", text="写长诗", who="")], daemon=True).start()
        Model.asked.get(timeout=2)
        assert "still being worked on" in api("chat", text="在吗")["error"]
        api("chat.stop")
        assert seen.get(timeout=2)["error"] == "Stopped."
        stuck.set()

        # tokens for other agents count at once, and so does taking them back
        token = api("mcp.add", name="笔记本")["token"]
        end = time.monotonic() + 3
        while True:
            try:
                assert mcp(token) == 200
                break
            except (ConnectionError, urllib.error.URLError):
                assert time.monotonic() < end
                time.sleep(0.1)
        assert mcp("x" * 48) == 401 and token not in (home / "mcp.json").read_text() and token not in str(api("mcp")) and api("mcp")["clients"][0]["used"]
        api("mcp.revoke", name="笔记本")
        assert mcp(token) == 401

        # signing in to Mi Home
        assert api("account")["account"] == {"signed_in": False}
        qr = api("account.login")
        assert qr["state"] == "waiting" and len(qr["qr"]) == len(qr["qr"][0]) > 20 and api("account")["login"]["state"] == "waiting"
        Account.scanned.set()
        end = time.monotonic() + 5
        while api("account")["login"]["state"] != "done":
            assert time.monotonic() < end, api("account")
            time.sleep(0.1)
        assert json.loads((home / "micloud.json").read_text())["passToken"] == "PA55"
        assert api("account")["account"]["user"] == "…789" and not any(x in str(api("account")) for x in ("PA55", "S3RVICE", "c2Vj", "123456"))

        # settings: no secret comes out or is sent elsewhere, nothing is saved that does not work
        before = conf.read_text()
        shown = api("config")
        assert shown["set"]["api_key"] is True and shown["set"]["model"] == "m"
        assert "entered again" in api("config.set", set={"base_url": "http://127.0.0.1:9"})["error"]
        assert "Not saved" in api("config.set", set={"base_url": "http://127.0.0.1:9", "api_key": "k2"})["error"]
        assert "Not saved" in api("config.set", set={"music.url": "http://127.0.0.1:9", "music.token": "t"})["error"]
        assert conf.read_text() == before and p.poll() is None
        Model.replies.put("好")
        Model.replies.put("好")
        assert api("config.set", set={"effort": "low", "max_volume": 50}) == {"ok": True, "restart": True}
        assert p.wait(5) == 0 and "# the good one" in conf.read_text() and conf.stat().st_mode & 0o77 == 0
        while not Model.asked.empty():
            Model.asked.get()
        p = start()
        assert api("config")["set"]["max_volume"] == 50

        # those of the voice service: a voice is heard before it is saved, the rest needs no trial
        while not said.empty():
            said.get()
        shown = api("config")["set"]
        assert shown["speech.wake.sound"] == "stock" and shown["speech.tts.provider"] == "xiaomi" and shown["speech.openai.key"] is False, shown
        assert api("config.set", set={"speech.wake.sound": "none"}) == {"ok": True}
        assert said.get(timeout=1) == {"op": "config.set", "set": {"wake.sound": "none"}} and api("config")["set"]["speech.wake.sound"] == "none"
        assert "belong" in api("config.set", set={"speech.wake.sound": "none", "model": "m"})["error"]
        voice = {"speech.tts.provider": "wyoming", "speech.wyoming.tts": "tcp://127.0.0.1:1"}
        refuse.put("failed")
        assert "no sound" in api("config.set", set=voice)["error"] and "with" in said.get(timeout=1) and said.empty() and speech["tts.provider"] == "xiaomi"
        refuse.put("busy")
        assert api("config.set", set=voice) == {"ok": True}
        assert [said.get(timeout=1)["op"] for _ in range(3)] == ["say", "say", "config.set"] and speech["tts.provider"] == "wyoming"
        # the voices of a Wyoming server, the Chinese ones first
        with socket.create_server(("127.0.0.1", 0)) as wy:
            def describe():
                with wy.accept()[0] as c:
                    assert json.loads(c.makefile("rb").readline())["type"] == "describe"
                    data = json.dumps({"asr": [], "tts": [{"name": "t", "voices": [{"name": "en_US-a"}, {"name": "zh_CN-b"}]}]}).encode()
                    c.sendall(json.dumps({"type": "info", "data_length": len(data)}).encode() + b"\n" + data)
            threading.Thread(target=describe, daemon=True).start()
            assert api("voices", address=f"tcp://127.0.0.1:{wy.getsockname()[1]}") == {"voices": ["zh_CN-b", "en_US-a"]}
        assert api("voices", address="tcp://127.0.0.1:1") == {"voices": []} == api("voices", address="junk")
        assert api("status")["search"] == "messages" and len(Model.searched) == probes + 2, "still known"

        # an old conversation goes on after the restart; deleted, it is gone for the model too
        _, (m,) = chat("刚才做了什么", "开了灯。", talk=talk)
        assert "把书房灯打开" in str(m) and "**灯**开了。" in str(m) and "用过工具：set" in str(m), m
        api("talk.remove", id=talk)
        time.sleep(0.2)
        out, _ = chat("还在吗", talk=talk)
        assert "is gone" in out[0]["error"] and "error" in api("talk", id="../agent")
        talk = chat("你好", "好")[0][-1]["talk"]
        api("talk_days", days=0)
        assert api("talks") == {"days": 0, "talks": []} and not list((home / "talks").iterdir())
        out, (m,) = chat("我刚说了什么", "你好。", talk=talk)
        assert "] 你好" in str(m) and out[-1]["talk"] == talk, "it goes on, but is not kept"
        assert not list((home / "talks").iterdir())

        assert "error" in api("no such thing") and any("[agent]" in x for x in api("log")["lines"])
        assert Model.replies.empty() and Model.asked.empty() and gateway.writes.empty()
        print("web: ok")
    except BaseException:
        log.flush()
        print(Path(path("log")).read_text(), file=sys.stderr)
        raise
    finally:
        p.terminate()
        p.wait(5)


if __name__ == "__main__":
    main()
