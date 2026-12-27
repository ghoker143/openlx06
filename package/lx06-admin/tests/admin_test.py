#!/usr/bin/env python3
"""lx06-admin as a browser behind the proxy meets it, with a made-up identity provider and agent."""
import base64
import hashlib
import http.client
import http.server
import json
import os
import re
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
from pathlib import Path

ADMIN = sys.argv[1]
SECRET = "s3cr3t/+"


class Idp(http.server.BaseHTTPRequestHandler):
    """Kanidm, as far as it matters: an issuer per client, PKCE, groups by name@domain."""
    claims = {}
    asked = {}

    def log_message(self, *_):
        pass

    def reply(self, status, body):
        body = json.dumps(body).encode()
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        assert self.path == "/oauth2/openid/lx06/.well-known/openid-configuration", self.path
        self.reply(200, {"issuer": f"{self.server.url}/oauth2/openid/lx06", "authorization_endpoint": f"{self.server.url}/ui/oauth2", "token_endpoint": f"{self.server.url}/oauth2/token"})

    def do_POST(self):
        form = dict(urllib.parse.parse_qsl(self.rfile.read(int(self.headers["content-length"])).decode()))
        user, _, secret = base64.b64decode(self.headers["authorization"].split()[1]).decode().partition(":")
        challenge = base64.urlsafe_b64encode(hashlib.sha256(form["code_verifier"].encode()).digest()).decode().rstrip("=")
        if (user, urllib.parse.unquote(secret), form["code"], challenge, form["redirect_uri"]) != ("lx06", SECRET, "c0de", Idp.asked["code_challenge"], Idp.asked["redirect_uri"]):
            return self.reply(400, {"error": "invalid_grant"})
        claims = dict({"iss": f"{self.server.url}/oauth2/openid/lx06", "aud": "lx06", "exp": time.time() + 60, "nonce": Idp.asked["nonce"], "sub": "u-1", "name": "小明"}, **Idp.claims)
        self.reply(200, {"id_token": "h." + base64.urlsafe_b64encode(json.dumps(claims).encode()).decode().rstrip("=") + ".s"})


EVIL = "<script>alert(1)</script>"
TALK = {"exchanges": [{"who": EVIL, "at": 1766505540, "text": EVIL, "reply": "**old** " + EVIL, "tools": [{"name": "set", "args": {"d": EVIL}, "result": "{}", "secs": 0.1, "error": False}]}], "live": False}
SET = {"provider": "anthropic", "model": "m", "base_url": None, "api_key": True, "effort": "", "max_tokens": 100, "timeout": 60, "web_search": True, "max_volume": 60, "music.url": None, "music.token": False,
       "speech.tts.provider": "wyoming", "speech.wyoming.tts": "tcp://h:1", "speech.wyoming.voice": None, "speech.openai.key": True, "speech.brain": "agent", "speech.wake.sound": "/data/a.wav"}
ANSWERS = {
    "status": {"version": "1", "provider": "p", "model": EVIL, "script_model": "m", "search": "messages", "voice": True, "account": {"signed_in": True, "user": "…789", "error": ""}, "rules": 1, "time": "2026-12-23 14:05 x", "clock": True},
    "log": {"lines": ["one", EVIL]},
    "talks": {"talks": [{"id": "17-ab", "at": 1766505540, "title": EVIL, "from": "voice", "count": 1, "live": False}], "days": 7},
    "talk": TALK,
    "rules": {"devices": {"x": "lamp"}, "rules": [{"id": 3, "name": EVIL, "when": {"time": {"minute": 425, "days": [1, 7]}}, "script": EVIL, "devices": {"l": "x"}, "request": EVIL, "history": [{"what": EVIL}]},
                                                  {"id": 4, "name": "", "off": True, "when": {"property": {"did": "x", "siid": 2, "piid": 1, "op": ">", "value": 5}}, "do": [{"tool": "set", "args": {"d": "x", "v": EVIL}}]},
                                                  {"id": 5, "name": "e", "when": {"event": {"did": "", "siid": 2, "eiid": 9, "args": {"3": 1}}}}]},
    "rule.trial": {"scenes": [{"about": EVIL, "trace": [EVIL], "error": EVIL}]},
    "memory": {"facts": [{"id": 1, "about": "A", "text": EVIL}], "skills": [{"reply": EVIL, "scope": EVIL, "phrases": [EVIL]}]},
    "config": {"set": SET, "talk_days": 7},
    "voices": {"voices": ["zh-1", EVIL]},
    "mcp": {"clients": [{"name": EVIL, "created": 1, "used": 0, "fixed": True}], "listen": "0.0.0.0:8765"},
    "account": {"account": {"signed_in": False}, "error": "", "login": {"state": "waiting", "until": 9999999999, "qr": ["101", "010", "111"]}},
    "mcp.add": {"token": "t0ken"},
}
go_on = threading.Event()


def agent(path, got):
    srv = socket.socket(socket.AF_UNIX)
    srv.bind(path)
    srv.listen(8)

    def client(c):
        m = json.loads(c.makefile().readline())
        got.append(m)
        if m["op"] == "chat":
            c.sendall(b'{"text":"**gu","round":0}\n{"wait":true}\n')
            go_on.wait(5)
            for x in ({"text": "t** <b>", "round": 0}, {"doing": "set"}, {"tool": TALK["exchanges"][0]["tools"][0]}, {"text": "end", "round": 1}, {"done": True, "talk": "18-cd", "reply": "x"}):
                c.sendall(json.dumps(x).encode() + b"\n")
        elif m["op"] == "rule.remove":
            c.sendall(b'{"error":"This automation is gone."}\n')
        else:
            c.sendall(json.dumps(ANSWERS.get(m["op"], {"ok": True})).encode() + b"\n")
        c.close()

    while True:
        threading.Thread(target=client, args=(srv.accept()[0],), daemon=True).start()


def main():
    tmp = tempfile.TemporaryDirectory(prefix="lx06-admin-test-")
    idp = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Idp)
    idp.url = f"http://127.0.0.1:{idp.server_address[1]}"
    threading.Thread(target=idp.serve_forever, daemon=True).start()
    got, sock = [], os.path.join(tmp.name, "agent.sock")
    threading.Thread(target=agent, args=(sock, got), daemon=True).start()
    with socket.socket() as probe:
        probe.bind(("127.0.0.1", 0))
        port = probe.getsockname()[1]
    url = f"http://127.0.0.1:{port}"
    conf = Path(tmp.name, "admin.toml")
    settings = f'url = "{url}"\nlisten = "127.0.0.1:{port}"\nproxy = ["127.0.0.1"]\nissuer = "{idp.url}/oauth2/openid/lx06"\nclient_id = "lx06"\nclient_secret = "{SECRET}"\ngroup = "lx06_admins"\n'
    env = dict(os.environ, LX06_ADMIN_HOME=tmp.name, LX06_ADMIN_SOCKET=sock)

    def start():
        p = subprocess.Popen([ADMIN], env=env, stderr=subprocess.PIPE, text=True)
        first = p.stderr.readline()
        assert " on 127.0.0.1" in first, first
        threading.Thread(target=lambda: [log.append(x) for x in p.stderr], daemon=True).start()
        return p

    def ask(method, path, body=None, cookie="", **headers):
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        c.request(method, path, body, {"Cookie": cookie, "X-Forwarded-For": "1.1.1.1, 192.168.1.9", **headers})
        r = c.getresponse()
        r.data = r.read().decode()
        r.cookies = dict(x.split(";")[0].split("=", 1) for x in r.headers.get_all("set-cookie") or [])
        return r

    def sign_in(claims, code="c0de", browser=None):
        Idp.claims = claims
        r = ask("GET", "/login")
        assert r.status == 303, r.data
        to = urllib.parse.urlparse(r.headers["location"])
        q = Idp.asked = dict(urllib.parse.parse_qsl(to.query))
        assert to.path == "/ui/oauth2" and q["code_challenge_method"] == "S256" and q["scope"] == "openid profile groups" and q["redirect_uri"] == f"{url}/callback", q
        back = f"/callback?code={code}&state={q['state']}"
        return back, ask("GET", back, cookie=f"login={r.cookies['login'] if browser is None else browser}")

    def post(cookie, path, origin=url, **fields):
        return ask("POST", path, urllib.parse.urlencode(fields), cookie=f"session={cookie}", Origin=origin, **{"Content-Type": "application/x-www-form-urlencoded"})

    def page(cookie, path):
        r = ask("GET", path, cookie=f"session={cookie}")
        assert "<script>" not in r.data, r.data
        return r

    def done(cookie, path, where, said, **fields):
        r = post(cookie, path, **fields)
        assert r.status == 303 and r.headers["location"] == where, (r.status, r.headers["location"], r.data)
        text = page(cookie, where).data
        assert said in text and said not in page(cookie, where).data, "said once"

    def asked(op):
        found = [m for m in got if m["op"] == op]
        got.clear()
        assert len(found) == 1, (op, found)
        return {k: v for k, v in found[0].items() if k != "op"}

    log = []
    conf.write_text(settings)
    p = start()
    try:
        # nobody in particular
        r = ask("GET", "/")
        assert r.status == 303 and r.headers["location"] == "/login" and "frame-ancestors 'none'" in r.headers["content-security-policy"]
        assert post("", "/talks/clear").status == 401 and post("x" * 43, "/talks/clear").status == 401 and page("x" * 43, "/memory").headers["location"] == "/login" and not got
        assert ask("GET", "/callback?code=c0de&state=made-up", cookie="login=x").status == 403
        assert ask("GET", "/admin.toml").headers["location"] == "/login"

        # not a member; the code of somebody else; somebody else's browser
        assert "is not an administrator of this speaker" in sign_in({"groups": ["friends@idm"]})[1].data
        member = {"groups": ["0f-uuid", "lx06_admins@idm.example.com"]}
        r = sign_in(member, code="other")[1]
        assert r.status == 403 and "invalid_grant" in r.data
        assert sign_in(member, browser="")[1].status == 403 and sign_in(member, browser="x")[1].status == 403
        assert sign_in(dict(member, nonce="old"))[1].status == 403

        # strangers who begin and never finish keep nobody out
        assert {ask("GET", "/login").status for _ in range(150)} == {303}
        back, r = sign_in(member)
        assert r.status == 303 and r.headers["location"] == "/", r.data
        raw = [x for x in r.headers.get_all("set-cookie") if x.startswith("session=")][0]
        assert "HttpOnly" in raw and "SameSite=Lax" in raw
        me = r.cookies["session"]
        assert ask("GET", back, cookie="login=x").status == 403, "once only"

        # every page there is; what comes from elsewhere is text on all of them (page())
        for path, has in {"/": "All ", "/log": "one", "/talks": "Kept for 7 days", "/talks/17-ab": "<strong>old</strong>", "/rules": "Mon, Sun 07:05", "/rules/3": "alert", "/memory": "Learned", "/settings": "this browser", "/account": "M4 4h1v1h-1z"}.items():
            x = page(me, path)
            assert x.status == 200 and has in x.data and x.data.rstrip().endswith("</html>"), (path, x.data)
        assert 'http-equiv="refresh"' in page(me, "/account").data and "lamp 2.1 &gt; 5" in page(me, "/rules").data and "the speaker reports event 2.9 {&quot;3&quot;:1}" in page(me, "/rules").data
        assert page(me, "/admin.toml").status == 404 and page(me, "/talks/now").headers["location"] == "/talks"
        got.clear()

        # what others would like to have done
        assert post(me, "/talks/clear", origin="https://evil.example").status == 403 and post(me, "/talks/clear", origin="null").status == 403
        assert ask("PUT", "/talks/clear", cookie=f"session={me}", Origin=url).status == 405
        assert page(me, "/talks/clear").status == 200 and not [m for m in got if m["op"] == "talks.clear"], "looking does nothing"
        got.clear()

        done(me, "/rules/off", "/rules", "Switched off.", id=3, off="1")
        assert asked("rule.off") == {"id": 3, "off": True}
        done(me, "/rules/remove", "/rules", "This automation is gone.", id=3)
        done(me, "/memory/set", "/memory", "Saved.", id=1, about="小明", text="a+b & c")
        assert asked("memory.set") == {"id": 1, "about": "小明", "text": "a+b & c"}
        done(me, "/talks/remove", "/talks", "Deleted.", id="17-ab")
        assert post(me, "/tokens/add", name=" pc ").status == 303 and asked("mcp.add") == {"name": "pc"}
        assert "t0ken" in page(me, "/settings").data and "t0ken" not in page(me, "/settings").data

        # settings: only what has changed; fewer days only after a question
        form = {"provider": "anthropic", "model": "m", "max_tokens": 100, "timeout": 60, "web_search": 1, "max_volume": 60}
        done(me, "/settings/model", "/settings", "Nothing has changed.", **form)
        got.clear()
        done(me, "/settings/model", "/settings", "Saved and in use.", **dict(form, model="n", api_key="K"))
        assert asked("config.set") == {"set": {"model": "n", "api_key": "K"}}
        speech = {"speech.tts.provider": "wyoming", "speech.wyoming.tts": "tcp://h:1", "speech.brain": "agent", "speech.wake.sound": "/data/a.wav"}
        shown = page(me, "/settings").data
        assert '<option value="zh-1">' in shown and '<option value="/data/a.wav" selected>' in shown and asked("voices") == {"address": "tcp://h:1"}
        done(me, "/settings/speech", "/settings", "Nothing has changed.", **speech)
        got.clear()
        done(me, "/settings/speech", "/settings", "Saved and in use.", **dict(speech, **{"speech.wyoming.voice": "zh-1"}))
        assert asked("config.set") == {"set": {"speech.wyoming.voice": "zh-1"}}
        kept = {k: SET.pop(k) for k in list(SET) if k.startswith("speech.")}  # the voice service is away
        assert "Sound after the wake word" not in page(me, "/settings").data and "Sound after the wake word" in shown
        SET.update(kept)
        assert "older than 3 days" in post(me, "/settings/days", days=3).data and not [m for m in got if m["op"] == "talk_days"]
        got.clear()
        done(me, "/settings/days", "/settings", "Saved.", days=3, sure=1)
        assert asked("talk_days") == {"days": 3}

        # a conversation: written as it comes, to everybody who looks, and only sent once
        assert post(me, "/talks/send", talk="17-ab", text="hi", who="somebody").headers["location"] == "/talks/now"

        def follow():
            c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
            c.request("GET", "/talks/now", headers={"Cookie": f"session={me}"})
            r, text = c.getresponse(), b""
            assert r.headers["x-accel-buffering"] == "no"
            while b"<strong>gu" not in text:
                text += r.read1()
            return r, text.decode()

        first, second = follow(), follow()
        assert "Stop" in first[1] and 'class="ask"' not in first[1] and "alert(1)" in first[1]
        done(me, "/talks/send", "/talks", "still being worked on", text="once more")
        go_on.set()
        for r, text in (first, second):
            text += r.read().decode()
            assert "<strong>gut</strong> &lt;b&gt;</div>" in text and "<div>end</div>" in text and 'value="18-cd"' in text and 'class="ask"' in text and text.endswith("</html>") and "<script>" not in text and "<!--" not in text, text
        assert asked("chat") == {"talk": "17-ab", "text": "hi", "who": "小明"}
        assert "<strong>gut</strong>" in page(me, "/talks/now").data and 'class="ask"' in page(me, "/talks/now").data
        got.clear()
        post(me, "/talks/send", talk="18-cd", text="and")
        while "Stop" in page(me, "/talks/now").data.split('class="ask"')[0] and not [m for m in got if m["op"] == "chat"]:
            pass
        assert not [m for m in got if m["op"] == "talk"], "it is still here"
        time.sleep(0.2)
        assert page(me, "/talks/now").data.count("<strong>gut</strong>") == 2
        done(me, "/talks/remove", "/talks", "Deleted.", id="18-cd")
        assert page(me, "/talks/now").headers["location"] == "/talks"

        # sessions
        other = sign_in(member)[1].cookies["session"]
        text = page(me, "/settings").data
        assert text.count("192.168.1.9") == 2 and me not in text and other not in text
        post(me, "/sessions/end", id=re.search(r'action="/sessions/end"><input type="hidden" name="id" value="([^"]+)"', text)[1])
        signed_in = lambda c: page(c, "/memory").status == 200
        assert not signed_in(other) and signed_in(me)
        other = sign_in(member)[1].cookies["session"]
        post(me, "/sessions/clear")
        assert not signed_in(other) and signed_in(me)
        assert post(me, "/logout").headers["location"] == "/bye" and "signed out" in ask("GET", "/bye").data
        assert not signed_in(me)

        # too much of everything, and what no browser sends
        me = sign_in(member)[1].cookies["session"]
        assert post(me, "/talks/send", text="x" * 70000).status == 413
        for raw, status in ((b"GET / HTTP/1.1\r\nX: " + b"x" * 20000 + b"\r\n\r\n", b"431"), (b"nonsense\r\n\r\n", b"400"), (b"POST /logout HTTP/1.1\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\nab", b"400")):
            with socket.create_connection(("127.0.0.1", port), 10) as c:
                c.sendall(raw)
                assert status in c.recv(4096).split(b"\r\n")[0], raw[:60]
        time.sleep(0.1)
        assert SECRET not in "".join(log) and me not in "".join(log) and "t0ken" not in "".join(log) and any("小明: /rules/off" in x for x in log), log

        # only the proxy
        p.terminate()
        p.wait(5)
        conf.write_text(re.sub('proxy = .*', 'proxy = ["10.0.0.1"]', settings))
        p = start()
        try:
            ask("GET", "/")
            raise AssertionError("anybody gets an answer")
        except (http.client.HTTPException, ConnectionError):
            pass
        print("admin: ok")
    finally:
        p.terminate()
        p.wait(5)


if __name__ == "__main__":
    main()
