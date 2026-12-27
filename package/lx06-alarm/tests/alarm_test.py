#!/usr/bin/env python3
"""Host tests for lx06-alarm: rules, persistence, directives, ringing through lx06-sound (-d null)."""
import json
import os
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timedelta

ALARM, SOUND = sys.argv[1], sys.argv[2]


def fail(msg):
    print("FAIL:", msg)
    sys.exit(1)


def check(c, msg):
    if not c:
        fail(msg)


def wait_path(p, t=3):
    end = time.time() + t
    while not os.path.exists(p) and time.time() < end:
        time.sleep(0.02)
    check(os.path.exists(p), "%s missing" % p)


def req(path, obj):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    s.connect(path)
    s.send(json.dumps(obj, ensure_ascii=False).encode())
    s.settimeout(3)
    r = json.loads(s.recv(1 << 20))
    s.close()
    return r


def by_id(lst, i):
    for a in lst["alarms"]:
        if a["id"] == i:
            return a
    return None


def main():
    tmp = tempfile.mkdtemp(prefix="lx06-alarm-test-")
    env = dict(os.environ, TZ="CST-8")
    procs = []
    try:
        snd = os.path.join(tmp, "sound.sock")
        procs.append(subprocess.Popen([SOUND, "-d", "null", "-s", snd, "-v"],
                                      stderr=open(os.path.join(tmp, "sound.err"), "w")))
        wait_path(snd)
        sock = os.path.join(tmp, "alarm.sock")
        store = os.path.join(tmp, "alarms.json")
        work = os.path.join(tmp, "workday.json")
        conf = os.path.join(tmp, "assistant.conf")  # no cloud list report (resource_test covers it)
        with open(conf, "w") as f:
            f.write("alarm.report = 0\n")

        # a stand-in for lx06-miot's bus: lx06-alarm registers there and gets the App's ubus.alarm.* requests
        busp = os.path.join(tmp, "miot.sock")
        bus_srv = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        bus_srv.bind(busp)
        bus_srv.listen(4)
        bus_srv.settimeout(5)

        def start():
            p = subprocess.Popen([ALARM, "-c", conf, "-f", store, "-r", tmp, "-w", work, "-s", sock, "-S", snd, "-b", busp, "-v"],
                                 env=env,
                                 stderr=open(os.path.join(tmp, "alarm.err"), "a"))
            procs.append(p)
            wait_path(sock)
            return p

        p = start()
        bus, _ = bus_srv.accept()
        bus.settimeout(3)
        reg = json.loads(bus.recv(65536))
        check(reg["method"] == "local.register" and "ubus.alarm.*" in reg["params"]["methods"], "registers ubus.alarm.*")
        seq = [100]
        events = []  # local.alarm reports, (id, ringing, kind, text)

        def bus_recv():
            """The next message that is not a local.alarm report; those are collected."""
            while True:
                m = json.loads(bus.recv(65536))
                if m.get("method") != "local.alarm":
                    return m
                check("id" not in m, "local.alarm is a notification")
                e = m["params"]
                events.append((e["id"], e["ringing"], e["kind"], e["text"]))

        def rang(i):
            """The ringing states reported for one entry, in order."""
            bus.setblocking(False)
            try:
                check(False, "unexpected bus message: %s" % bus_recv())
            except BlockingIOError:
                pass
            finally:
                bus.settimeout(3)
            return [e[1:] for e in events if e[0] == i]

        def app(method, params):
            seq[0] += 1
            bus.send(json.dumps({"id": seq[0], "method": "ubus.alarm." + method, "params": params}).encode())
            r = bus_recv()
            check(r["id"] == seq[0] and "result" in r, "%s answered: %s" % (method, r))
            res = r["result"]
            if "info" in res:
                res["info"] = json.loads(res["info"])
            return res

        # the App's alarm object (stock alarmd over mina)
        check(app("alarm_get_volume", {}) == {"code": 0, "info": {"volume": 30}}, "default alarm volume")
        check(app("alarm_set_volume", {"volume": 200})["code"] == 1, "invalid volume")
        check(app("set_volume", {"volume": 0})["code"] == 0, "minimum volume")
        check(req(sock, {"op": "get_volume"})["volume"] == 6, "alarm cannot be silenced by zero")
        check(app("alarm_set_volume", {"volume": 35, "isPreview": 0}) == {"code": 0}, "set alarm volume")
        check(req(sock, {"op": "directive", "name": "AdjustVolume", "payload": {"volume": 5}})["ok"], "adjust volume")
        r = app("alarm_query", {"type": "alarm"})
        check(r == {"code": 0, "info": {"alarm": []}}, "empty alarm list: %s" % r)
        check(app("alarm_query", {"type": "timer"}) == {"code": 1002}, "no timers: 1002")
        check(app("alarm_query", {})["code"] == 1 and app("alarm_query", {"type": "x"})["code"] == 1005, "query errors")
        at = int((datetime.now() + timedelta(days=2)).replace(hour=6, minute=30, second=0, microsecond=0).timestamp())
        r = app("alarm_create", {"type": "alarm", "timestamp": at, "circle": 1, "volume": 40, "event": "跑步"})
        check(r["code"] == 0, "create: %s" % r)
        aid = r["info"]["baby_course"]["id"]
        lst = app("alarm_query", {"type": "alarm"})["info"]["alarm"]
        check(len(lst) == 1 and lst[0]["id"] == aid and lst[0]["circle"] == 1 and lst[0]["status"] == 0 and
              lst[0]["volume"] == 40 and lst[0]["event"] == "跑步", "created alarm listed: %s" % lst)
        check(lst[0]["timestamp"] == at, "EVERYDAY: first ring at the given time (%s)" % lst)
        check(app("alarm_close", {"type": "alarm", "id": aid})["code"] == 0, "close")
        check(app("alarm_query", {"type": "alarm"})["info"]["alarm"][0]["status"] == 1, "closed status 1")
        check(app("alarm_modify", {"type": "alarm", "id": aid, "event": "休息"})["code"] == 0, "edit while closed")
        check(by_id(req(sock, {"op": "list"}), aid)["next"] == "", "edits preserve the closed switch")
        check(app("alarm_open", {"type": "alarm", "id": aid})["code"] == 0, "open")
        r = app("alarm_modify", {"type": "alarm", "id": aid, "timestamp": at, "circle": 6, "extra": "wed fri",
                                  "event": "游泳"})
        check(r["code"] == 0, "modify")
        a = by_id(req(sock, {"op": "list"}), aid)
        check(a["circle"] == "WEEKLY" and a["circle_extra"] == "wed fri" and a["event"] == "游泳" and a["status"] == "OPEN",
              "modified: %s" % a)
        check(app("alarm_delete", {"type": "alarm", "id": "nope"})["code"] == 1004, "delete unknown: 1004")
        check(app("alarm_delete", {"type": "alarm", "id": aid})["code"] == 0, "delete")
        check(app("alarm_query", {"type": "alarm"})["info"]["alarm"] == [], "deleted")
        r = app("alarm_create", {"type": "alarm", "timestamp": at, "status": 1})
        aid = r["info"]["baby_course"]["id"]
        check(by_id(req(sock, {"op": "list"}), aid)["status"] == "CLOSE", "create disabled")
        check(app("alarm_modify", {"type": "alarm", "id": aid, "status": 0.5})["code"] == 1, "invalid switch")
        check(app("alarm_modify", {"type": "alarm", "id": aid, "status": 0})["code"] == 0, "enable by edit")
        check(by_id(req(sock, {"op": "list"}), aid)["next"], "enabled alarm has a next firing time")
        check(app("alarm_delete", {"type": "alarm", "id": aid})["code"] == 0, "delete edited alarm")
        r = app("create", {"type": "timer", "timestamp": int(time.time()) + 600, "event": "泡面"})
        check(r["code"] == 0, "timer create")
        t = app("query", {"type": "timer"})["info"]["timer"]
        check(len(t) == 1 and t[0]["event"] == "泡面" and set(t[0]) == {"id", "timestamp", "volume", "event"},
              "timer listed: %s" % t)
        check(app("delete", {"type": "timer", "id": t[0]["id"]})["code"] == 0, "timer delete")

        # the directive captured on the device (2026-12-19), moved to the future
        tomorrow7 = (datetime.now() + timedelta(days=1)).replace(hour=7, minute=0, second=0, microsecond=0)
        dt = tomorrow7.strftime("%Y-%m-%dT%H:%M:%S+08:00")
        set_alert = {"id": "e7d1ea7c-9eb0-4cd7-9142-9c1a48046d1b", "type": "ALARM", "datetime": dt,
                     "circle": "ONCE", "event": "起床", "reminder": "该起床啦", "repeat_ringing": 0,
                     "advance_reminder": 0,
                     "ringtone": {"type": "music.tag", "request": {"query": "音乐闹钟默认铃声"}},
                     "time_reminder": "现在是上午7点的闹钟响了，该起床啦", "use_year": False, "is_all_day": False}
        r = req(sock, {"op": "directive", "name": "SetAlert", "payload": set_alert})
        check(r["ok"], "SetAlert: %s" % r)
        lst = req(sock, {"op": "list"})
        a = by_id(lst, set_alert["id"])
        check(a and a["next"] == tomorrow7.strftime("%Y-%m-%dT%H:%M:%S"), "ONCE next: %s" % a)
        check(a["status"] == "OPEN" and a["event"] == "起床", "fields kept")
        shown = app("alarm_query", {"type": "alarm"})["info"]["alarm"][0]
        check(shown["ringtone_type"] == "music.tag" and shown["ringtone_query"] == "音乐闹钟默认铃声" and
              shown["time_reminder"] == set_alert["time_reminder"], "App sees voice alarm ringtone and text")

        # repeating rules from a fixed Monday 2027-01-04 08:30 (a past start: next is computed from now)
        base = "2027-01-04T08:30:00+08:00"
        rules = {"EVERYDAY": None, "MONDAY_TO_FRIDAY": None, "WEEKEND": None, "WEEKLY": None, "MONTHLY": None,
                 "YEARLY": None, "WORKDAY": None, "HOLIDAY": None}
        for c in rules:
            r = req(sock, {"op": "set", "alert": {"id": "r-" + c, "type": "ALARM", "datetime": base, "circle": c}})
            check(r["ok"], "set %s" % c)
        lst = req(sock, {"op": "list"})
        n = {c: by_id(lst, "r-" + c)["next"] for c in rules}
        check(n["EVERYDAY"] == "2027-01-04T08:30:00", "EVERYDAY %s" % n["EVERYDAY"])
        check(n["MONDAY_TO_FRIDAY"] == "2027-01-04T08:30:00", "MON-FRI %s" % n["MONDAY_TO_FRIDAY"])
        check(n["WEEKEND"] == "2027-01-09T08:30:00", "WEEKEND %s" % n["WEEKEND"])
        check(n["WEEKLY"] == "2027-01-04T08:30:00", "WEEKLY %s" % n["WEEKLY"])
        check(n["MONTHLY"] == "2027-01-04T08:30:00", "MONTHLY %s" % n["MONTHLY"])
        check(n["YEARLY"] == "2027-01-04T08:30:00", "YEARLY %s" % n["YEARLY"])
        # WEEKLY with circle_extra days (3 = Wednesday, 5 = Friday)
        req(sock, {"op": "set", "alert": {"id": "r-wk35", "type": "ALARM", "datetime": base, "circle": "WEEKLY",
                                          "circle_extra": "3,5"}})
        check(by_id(req(sock, {"op": "list"}), "r-wk35")["next"] == "2027-01-06T08:30:00", "WEEKLY 3,5")
        # the App's form (captured): extra "tue sat" with circle 6
        req(sock, {"op": "set", "alert": {"id": "r-wkts", "type": "ALARM", "datetime": base, "circle": "WEEKLY",
                                          "circle_extra": "tue sat"}})
        check(by_id(req(sock, {"op": "list"}), "r-wkts")["next"] == "2027-01-05T08:30:00", "WEEKLY tue sat")
        # calendar: 2027-01-04 declared a holiday, 2027-01-09 (Saturday) a make-up workday
        with open(work, "w") as f:
            json.dump({"holiday": ["2027-01-04"], "workday": ["2027-01-09"]}, f)
        lst = req(sock, {"op": "list"})
        check(by_id(lst, "r-WORKDAY")["next"] == "2027-01-05T08:30:00", "WORKDAY skips holiday")
        check(by_id(lst, "r-HOLIDAY")["next"] == "2027-01-04T08:30:00", "HOLIDAY on declared holiday")

        # bad input
        check(not req(sock, {"op": "set", "alert": {"id": "x"}})["ok"], "missing datetime rejected")
        check(not req(sock, {"op": "nope"})["ok"], "unknown op rejected")
        check(not req(sock, {"op": "timer", "seconds": 0})["ok"], "zero timer rejected")

        # delete through the directive (payload shape unknown: any "id" counts)
        r = req(sock, {"op": "directive", "name": "DeleteAlerts", "payload": {"alert_items": [{"id": "r-YEARLY"}]}})
        check(r["ok"] and not by_id(req(sock, {"op": "list"}), "r-YEARLY"), "DeleteAlerts")
        check(req(sock, {"op": "delete", "id": "r-MONTHLY"})["ok"], "delete")
        check(not req(sock, {"op": "delete", "id": "r-MONTHLY"})["ok"], "delete twice")

        # Disable a near-term alarm by editing its App switch, then restart before it is due.
        due = int(time.time()) + 3
        r = app("alarm_create", {"type": "alarm", "timestamp": due, "circle": 0})
        disabled = r["info"]["baby_course"]["id"]
        check(app("alarm_modify", {"type": "alarm", "id": disabled, "status": 1})["code"] == 0, "disable by edit")
        check(by_id(req(sock, {"op": "list"}), disabled)["next"] == "", "disabled before restart")

        # persistence across a restart
        p.terminate()
        p.wait(3)
        bus.close()
        os.unlink(sock) if os.path.exists(sock) else None
        p = start()
        bus, _ = bus_srv.accept()
        bus.settimeout(3)
        bus.recv(65536)
        lst = req(sock, {"op": "list"})
        check(by_id(lst, set_alert["id"]) and by_id(lst, "r-wk35") and not by_id(lst, "r-MONTHLY"), "persisted")
        check(app("alarm_get_volume", {})["info"] == {"volume": 40}, "alarm volume persists")
        check(by_id(lst, disabled)["status"] == "CLOSE", "disabled state persists")
        time.sleep(max(0, due + 1 - time.time()))
        check("ringing" not in req(sock, {"op": "list"}), "disabled alarm stayed silent")
        check("alarm: alarm source" not in open(os.path.join(tmp, "sound.err")).read(), "no disabled alarm audio")

        # a 2 s timer rings through lx06-sound (class alarm, beep: no stock tones here), StopAlert ends it,
        # and the one-shot timer is gone afterwards
        r = req(sock, {"op": "timer", "seconds": 2, "event": "泡面"})
        check(r["ok"], "timer")
        tid = r["id"]
        time.sleep(3.5)
        lst = req(sock, {"op": "list"})
        check(lst.get("ringing") == tid, "timer ringing: %s" % lst)
        check(rang(tid) == [(True, "timer", "泡面")], "ringing reported on the bus: %s" % events)
        check("alarm: alarm source" in open(os.path.join(tmp, "sound.err")).read(), "alarm class at lx06-sound")
        check(req(sock, {"op": "directive", "name": "StopAlert", "payload": {}})["ok"], "StopAlert")
        lst = req(sock, {"op": "list"})
        check("ringing" not in lst, "stopped")
        check(rang(tid) == [(True, "timer", "泡面"), (False, "timer", "泡面")], "stop reported once: %s" % events)
        time.sleep(1.2)
        check(not by_id(req(sock, {"op": "list"}), tid), "one-shot timer removed after ringing")
        err = open(os.path.join(tmp, "alarm.err")).read()
        check("stop %s (StopAlert)" % tid in err, "stop logged")

        # a one-shot alarm that rang stays, closed (the App shows it switched off, as stock)
        soon = int(time.time()) + 2
        r = app("alarm_create", {"type": "alarm", "timestamp": soon, "circle": 0, "event": "一次"})
        oid = r["info"]["baby_course"]["id"]
        time.sleep(3.5)
        check(req(sock, {"op": "list"}).get("ringing") == oid, "one-shot ringing")
        req(sock, {"op": "stop"})
        time.sleep(1.2)
        o = [x for x in app("alarm_query", {"type": "alarm"})["info"]["alarm"] if x["id"] == oid]
        check(len(o) == 1 and o[0]["status"] == 1 and o[0]["timestamp"] == soon, "rung one-shot kept closed: %s" % o)
        check(app("alarm_open", {"type": "alarm", "id": oid})["code"] == 0, "reopen")
        o = [x for x in app("alarm_query", {"type": "alarm"})["info"]["alarm"] if x["id"] == oid][0]
        check(o["status"] == 0 and o["timestamp"] == soon + 86400, "reopened for the next day: %s" % o)

        # two timers created in the same second get distinct UUIDs
        a1 = req(sock, {"op": "timer", "seconds": 60, "event": "timer-a"})["id"]
        a2 = req(sock, {"op": "timer", "seconds": 60, "event": "timer-b"})["id"]
        check(a1 != a2 and by_id(req(sock, {"op": "list"}), a1) and by_id(req(sock, {"op": "list"}), a2), "same-second timer UUIDs")
        req(sock, {"op": "delete", "id": a1})
        req(sock, {"op": "delete", "id": a2})

        # simultaneous alarms share one sound stream without dropping either entry;
        # disabling one keeps the other ringing
        due = int(time.time()) + 2
        s1 = app("alarm_create", {"type": "alarm", "timestamp": due, "circle": 0, "event": "first"})["info"]["baby_course"]["id"]
        s2 = app("alarm_create", {"type": "alarm", "timestamp": due, "circle": 0, "event": "second"})["info"]["baby_course"]["id"]
        time.sleep(3.2)
        assert req(sock, {"op": "list"}).get("ringing") in (s1, s2), req(sock, {"op": "list"})
        assert by_id(req(sock, {"op": "list"}), s1) and by_id(req(sock, {"op": "list"}), s2)
        check(app("alarm_close", {"type": "alarm", "id": s1})["code"] == 0, "disable first simultaneous alarm")
        check([e[0] for e in rang(s1)] == [True, False] and [e[0] for e in rang(s2)] == [True],
              "only the disabled entry reported as stopped: %s" % events)
        req(sock, {"op": "stop"})
        check("ringing" not in req(sock, {"op": "list"}), "stop simultaneous group")
        check([e[0] for e in rang(s1)] == [True, False] and [e[0] for e in rang(s2)] == [True, False],
              "each entry reported once: %s" % events)

        # cross-second arrivals queue behind the active group and rotate after 15 s
        t0 = int(time.time()) + 2
        app("alarm_create", {"type": "alarm", "timestamp": t0, "circle": 0, "event": "group-one"})
        time.sleep(2.5)
        app("alarm_create", {"type": "alarm", "timestamp": int(time.time()) + 1, "circle": 0, "event": "group-two"})
        first_id = req(sock, {"op": "list"}).get("ringing")
        check(first_id, "first group ringing")
        rotate_at = time.monotonic() + 15.5
        time.sleep(1.8)
        check(req(sock, {"op": "list"}).get("ringing") == first_id, "second group queued, not preempting")
        time.sleep(max(0, rotate_at - time.monotonic()))
        second_id = req(sock, {"op": "list"}).get("ringing")
        check(second_id != first_id and second_id, "rotated to queued group after 15s")
        req(sock, {"op": "stop"})
        print("alarm tests passed")
    finally:
        for p in procs:
            if p.poll() is None:
                p.kill()
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
