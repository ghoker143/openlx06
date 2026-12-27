#!/usr/bin/env python3
"""lx06-ir on a fake bus, "sending" into a file: what is held is reported and not sent."""
import json
import os
import socket
import subprocess
import sys
import tempfile
import time

CODE = ("mcwAAGWACTNJqAIU1AEGWTGbTYAhQA3AQ8BjwIfAQ8BDwO/Bd8APwA/AD8APwA/AD8APwA/AD8APwA/AD8OHwEPAD8APwA/AD8AP"
        "wA/AD8APwA/AD8APwA/AD8APwA/AD8APwA/AD8APwA/AD8APwA/AD8APwA/AD8APwA/Lb8AjyDPA88CHwKvAZ8BnwEPBi8APwA/AD8APwA/AD8APwA/AD8APwA/AD8APwA/AD8QjxRPAZ8BDwKqUoIA=")  # an air conditioner's "off"


def main():
    with tempfile.TemporaryDirectory(prefix="lx06-ir-test-") as tmp:
        bus, lirc = os.path.join(tmp, "miot.sock"), os.path.join(tmp, "lirc")
        open(lirc, "w").close()
        srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        srv.bind(bus)
        srv.listen(1)
        srv.settimeout(5)
        p = subprocess.Popen([sys.argv[1], "-b", bus, "-d", lirc], stderr=subprocess.DEVNULL)
        try:
            c = srv.accept()[0]
            c.settimeout(5)
            get = lambda: json.loads(c.recv(65536))
            assert get()["method"] == "local.register"

            def ask(method, **params):
                c.send(json.dumps({"id": 7, "method": "miIO." + method, "params": params}).encode())
                r = get()
                assert r["id"] == 7, r
                return r.get("result") == ["ok"]

            def play(**params):
                """(was it sent, what was reported)"""
                os.truncate(lirc, 0)
                assert ask("ir_play", code=CODE, freq=38000, **params)
                r = get()
                assert r["method"] == "local.ir" and r["params"]["code"], r
                return os.path.getsize(lirc) > 0, r["params"].get("ac_key"), r["params"].get("held")

            assert play() == (True, None, None)
            assert ask("ir_hold", ac_key="M1_T20_S1", ms=5000)
            assert play() == (True, None, None), "one that is not named is not the one"
            assert play(ac_key="P1") == (True, "P1", None), "nor is another setting"
            assert play(ac_key="M1_T20_S1") == (False, "M1_T20_S1", True)
            assert play(ac_key="M1_T20_S1") == (True, "M1_T20_S1", None), "once"
            assert not ask("ir_hold", ms=5000), "what the user does cannot be held"
            assert ask("ir_hold", ac_key="P1", ms=50)
            time.sleep(0.1)
            assert play(ac_key="P1") == (True, "P1", None), "too late"
            assert not ask("ir_hold", ac_key="P1") and not ask("ir_hold", ac_key="x" * 40, ms=1000)
            assert all(ask("ir_hold", ac_key=f"M1_T{t}", ms=5000) for t in range(8)) and not ask("ir_hold", ac_key="P1", ms=5000)
            assert ask("ir_hold", ac_key="M1_T3", ms=5000), "again is not one more"
        finally:
            p.terminate()
            p.wait(5)
    print("ir: ok")


main()
