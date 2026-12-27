//! "When the door opens, turn on the light": what the user asked to be done later, by the model's `watch` tool.
//! A rule waits for an event or a value of a device that reports to this speaker, or for a time. It says a fixed
//! sentence, carries out fixed commands at once, runs a script (script.rs), hands a sentence to the model, or all
//! of it. Kept in HOME/rules.json, and how it went the last times in HOME/history.json.
//! What a rule does itself sets off no rule: "on, so turn it off" and "off, so turn it on" would never end.
use crate::bus::{self, Conn};
use crate::journal::JOURNAL;
use crate::log;
use crate::script::{Report, Run};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, HashMap, VecDeque};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const MAX_RULES: usize = 30;
/// how many times a rule was due are remembered
const HISTORY: usize = 5;
/// one event may be reported more than once
const PAUSE: Duration = Duration::from_secs(3);
/// the longest an action takes, and how long after it the device reports what came of it
const ACTION: Duration = Duration::from_secs(12);
const AFTER_ACTION: Duration = Duration::from_secs(3);

#[derive(Serialize, Deserialize, Clone, PartialEq, Debug)]
#[serde(rename_all = "snake_case")]
pub enum When {
    /// `args`: argument number -> value it must have
    Event { did: String, siid: i64, eiid: i64, args: BTreeMap<String, Value> },
    /// it begins to be so; op is = > or <, or "changed": any other value than before (`value` is null)
    Property { did: String, siid: i64, piid: i64, op: String, value: Value },
    /// minute of the day; days 1 (Monday) to 7, empty: every day
    Time { minute: i64, days: Vec<i64> },
}

/// A tool of the model with its arguments; `d` is a did.
#[derive(Serialize, Deserialize, Clone, PartialEq, Debug)]
pub struct Step {
    pub tool: String,
    pub args: Value,
}

#[derive(Serialize, Deserialize, Clone, PartialEq, Debug)]
pub struct Rule {
    pub id: u32,
    /// in the user's words: "开门时"
    pub name: String,
    pub when: When,
    /// said as it is, without the model
    pub speak: String,
    /// carried out as they are, without the model
    #[serde(default, rename = "do")]
    pub steps: Vec<Step>,
    /// for the model to do
    pub task: String,
    pub once: bool,
    /// it counts too if it is so already, when the rule is made or the speaker comes back
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub now: bool,
    /// for `now`: it is so, and that has been dealt with
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub was: bool,
    /// run without the model, see script.rs
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub script: String,
    /// due again while the script still runs: let it go on, instead of beginning anew
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub keep: bool,
    /// put aside by the user: it is due for nobody
    #[serde(default, skip_serializing_if = "std::ops::Not::not")]
    pub off: bool,
    /// what the user asked for, if somebody had to think about it
    #[serde(default, skip_serializing_if = "String::is_empty")]
    pub request: String,
    /// what the script calls them -> did
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub devices: BTreeMap<String, String>,
    /// what the script wants to remember
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    pub saved: BTreeMap<String, Value>,
}

impl Rule {
    pub fn new(name: &str, when: When) -> Rule {
        Rule { id: 0, name: name.into(), when, speak: String::new(), steps: vec![], task: String::new(), once: false, now: false, was: false, script: String::new(), keep: false, off: false, request: String::new(),
               devices: BTreeMap::new(), saved: BTreeMap::new() }
    }
}

/// A rule whose time has come, and what brought it about, as its script sees it.
pub struct Due {
    pub rule: Rule,
    pub event: Value,
}

#[derive(Default)]
pub struct Rules {
    list: Vec<Rule>,
    /// the last value a property rule has seen. Unknown: not here
    seen: HashMap<u32, Value>,
    ran: HashMap<u32, Instant>,
    /// devices a rule makes do something: until then, what they report is our own doing
    ours: HashMap<String, Instant>,
    /// scripts at work
    pub runs: HashMap<u32, Run>,
    /// the last minute looked at
    minute: i64,
    /// found to be so by asking, not by a report
    late: Vec<Due>,
    /// how it went, by rule
    history: BTreeMap<u32, VecDeque<Value>>,
}

pub type Shared = Arc<Mutex<Rules>>;

fn path() -> std::path::PathBuf {
    crate::config::home("rules.json")
}

/// How its script did when it was tried out.
pub fn trial(id: u32) -> std::path::PathBuf {
    crate::config::home("tests").join(format!("{id}.json"))
}

fn past() -> std::path::PathBuf {
    crate::config::home("history.json")
}

/// Is it time, now that `old` became `new`?
fn begins(op: &str, old: &Value, new: &Value, want: &Value) -> bool {
    match op {
        "changed" => !crate::home::same(old, new),
        _ => !holds(op, old, want) && holds(op, new, want),
    }
}

/// Would this set the rule off, if it comes from its device? `event` as its script sees it.
pub fn sets_off(when: &When, event: &Value) -> bool {
    match when {
        When::Event { args, .. } => args.iter().all(|(k, v)| crate::home::same(&event["args"][k], v)),
        When::Property { op, value, .. } => begins(op, &event["old"], &event["value"], value),
        When::Time { .. } => true,
    }
}

pub fn holds(op: &str, now: &Value, want: &Value) -> bool {
    match (op, now.as_f64(), want.as_f64()) {
        (">", Some(a), Some(b)) => a > b,
        ("<", Some(a), Some(b)) => a < b,
        ("=", ..) => crate::home::same(now, want),
        _ => false,
    }
}

/// {"3": 2}: the arguments of an event by number
fn args_of(p: &Value) -> serde_json::Map<String, Value> {
    p["arguments"].as_array().into_iter().flatten().map(|a| (a["piid"].to_string(), a["value"].clone())).collect()
}

impl Rules {
    pub fn load() -> Rules {
        Rules { list: crate::util::load_json(&path()), history: crate::util::load_json(&past()), ..Default::default() }
    }

    fn save(&self) -> Result<(), String> {
        crate::util::write_private(&path(), json!(self.list).to_string().as_bytes()).map_err(|e| format!("Could not be written: {e}"))
    }

    /// How it went, for whoever wonders later: "why did the light not go on last night".
    pub fn record(&mut self, id: u32, what: Value) {
        if !self.list.iter().any(|r| r.id == id) {
            return;
        }
        let h = self.history.entry(id).or_default();
        h.push_back(what);
        if h.len() > HISTORY {
            h.pop_front();
        }
        self.save_history();
    }

    fn save_history(&self) {
        if let Err(e) = crate::util::write_private(&past(), json!(self.history).to_string().as_bytes()) {
            log!("[rule] history not saved: {e}");
        }
    }

    pub fn history(&self, id: u32) -> Value {
        json!(self.history.get(&id).cloned().unwrap_or_default())
    }

    pub fn list(&self) -> Value {
        // one for once is off the list while its script still runs
        let gone = self.runs.values().map(|x| &x.rule).filter(|r| !self.list.iter().any(|x| x.id == r.id));
        self.list.iter().chain(gone).map(|r| {
            let mut v = json!(r);
            if self.runs.contains_key(&r.id) {
                v["running"] = json!(true);
            }
            v
        }).collect()
    }

    pub fn find(&self, id: u32) -> Option<Rule> {
        self.list.iter().find(|r| r.id == id).cloned()
    }

    pub fn load_value(&self, id: u32, key: &str) -> Value {
        self.list.iter().find(|r| r.id == id).and_then(|r| r.saved.get(key).cloned()).unwrap_or_default()
    }

    pub fn save_value(&mut self, id: u32, key: &str, v: Value) -> Result<(), String> {
        let Some(r) = self.list.iter_mut().find(|r| r.id == id) else { return Ok(()) };
        if r.saved.get(key) == Some(&v) {
            return Ok(());
        }
        if r.saved.len() >= 20 && !r.saved.contains_key(key) || v.to_string().len() > 2000 {
            return Err("记的东西太多".into());
        }
        r.saved.insert(key.into(), v);
        self.save()
    }

    /// Has the user not taken it back? One that runs once is off the list as soon as it is due.
    pub fn stands(&self, r: &Rule) -> bool {
        r.once || self.list.iter().any(|x| x.id == r.id && x.when == r.when && x.task == r.task)
    }

    fn add(&mut self, mut r: Rule) -> Result<Rule, String> {
        if self.list.len() >= MAX_RULES {
            return Err("已经交代了太多事，先用 unwatch 删掉不要的".into());
        }
        r.id = self.list.iter().map(|r| r.id).chain(self.runs.keys().copied()).max().unwrap_or(0) + 1;
        self.list.push(r.clone());
        if let Err(e) = self.save() {
            self.list.pop();
            return Err(e);
        }
        // the number may have belonged to a rule that is gone
        self.seen.remove(&r.id);
        self.ran.remove(&r.id);
        let _ = std::fs::remove_file(trial(r.id));
        if self.history.remove(&r.id).is_some() {
            self.save_history();
        }
        Ok(r)
    }

    pub fn remove(&mut self, id: u32) -> Result<(), String> {
        let n = self.list.len();
        self.list.retain(|r| r.id != id);
        if self.runs.remove(&id).is_some() && self.list.len() == n {
            return Ok(());
        }
        if self.list.len() == n {
            return Err(format!("没有编号 {id}，用 list_watches 看看"));
        }
        if self.history.remove(&id).is_some() {
            self.save_history();
        }
        let _ = std::fs::remove_file(trial(id));
        self.save()
    }

    fn put_aside(&mut self, id: u32, off: bool) -> Result<Rule, String> {
        let r = self.list.iter_mut().find(|r| r.id == id).ok_or("This automation is gone.")?;
        // back again it begins like a new one
        (r.off, r.was) = (off, false);
        let r = r.clone();
        self.seen.remove(&id);
        if off {
            self.runs.remove(&id);
        }
        self.save().map(|_| r)
    }

    /// A rule is about to set this: the value is no news then.
    fn set_by_us(&mut self, d: &str, s: i64, p: i64, v: &Value) {
        let mut turned = false;
        for r in &mut self.list {
            let When::Property { did, siid, piid, op, value } = &r.when else { continue };
            if did == d && (*siid, *piid) == (s, p) {
                self.seen.insert(r.id, v.clone());
                turned |= r.now && std::mem::replace(&mut r.was, holds(op, v, value)) != r.was;
            }
        }
        self.save_if(turned);
    }

    fn save_if(&self, turned: bool) {
        if let Err(e) = if turned { self.save() } else { Ok(()) } {
            log!("[rule] {e}");
        }
    }

    /// How it is now, asked for. What is so already is no news, except to a rule that wants to know.
    fn found(&mut self, id: u32, v: &Value) {
        self.seen.entry(id).or_insert_with(|| v.clone());
        let Some(r) = self.list.iter_mut().find(|r| r.id == id && r.now) else { return };
        let When::Property { op, value, .. } = &r.when else { return };
        let is = holds(op, v, value);
        if std::mem::replace(&mut r.was, is) == is {
            return;
        }
        if let Err(e) = self.save() {
            log!("[rule] {e}");
        }
        if is {
            let due = self.run(vec![(id, json!({"value": v, "old": null}))]);
            self.late.extend(due);
        }
    }

    fn ids_of(&self, d: &str) -> Vec<u32> {
        self.list.iter().filter(|r| matches!(&r.when, When::Property { did, .. } if did == d)).map(|r| r.id).collect()
    }

    fn run(&mut self, ids: Vec<(u32, Value)>) -> Vec<Due> {
        let mut out = vec![];
        for (id, event) in ids {
            let Some(rule) = self.find(id).filter(|r| !r.off) else { continue };
            // a script may be counting
            if rule.script.is_empty() && self.ran.get(&id).is_some_and(|t| t.elapsed() < PAUSE) {
                continue;
            }
            self.ran.insert(id, Instant::now());
            if rule.script.is_empty() {
                self.record(id, json!({"at": crate::util::local_stamp(), "event": event})); // a script tells more, at its end
            }
            out.push(Due { rule, event });
        }
        if out.iter().any(|d| d.rule.once) {
            self.list.retain(|r| !(r.once && out.iter().any(|d| d.rule.id == r.id)));
            if let Err(e) = self.save() {
                log!("[rule] {e}");
            }
        }
        out
    }

    /// A report on the bus.
    fn report(&mut self, method: &str, p: &Value) -> Vec<Due> {
        let mut ids = vec![];
        if !self.runs.is_empty() {
            let report = |x: &Value, iid: &str, value: Value, event: bool| Report { did: x["did"].as_str().unwrap_or("").into(), id: format!("{}.{}", x["siid"], x[iid]), value, event };
            let all: Vec<Report> = match method {
                "event_occured" => vec![report(p, "eiid", args_of(p).into(), true)],
                "properties_changed" => p.as_array().into_iter().flatten().map(|x| report(x, "piid", x["value"].clone(), false)).collect(),
                _ => vec![],
            };
            self.runs.values().for_each(|run| all.iter().for_each(|r| run.tell(r)));
        }
        self.ours.retain(|_, until| Instant::now() < *until);
        let mut turned = false;
        for r in &mut self.list {
            match &r.when {
                When::Event { did, siid, eiid, args } if method == "event_occured" => {
                    let given = |k: &str| p["arguments"].as_array().into_iter().flatten().find(|a| a["piid"].to_string() == k).map(|a| &a["value"]);
                    if p["did"] == did.as_str() && p["siid"] == *siid && p["eiid"] == *eiid && !self.ours.contains_key(did)
                        && args.iter().all(|(k, v)| given(k).is_some_and(|x| crate::home::same(x, v))) {
                        ids.push((r.id, json!({"args": args_of(p)})));
                    }
                }
                When::Property { did, siid, piid, op, value } if method == "properties_changed" => {
                    for x in p.as_array().into_iter().flatten() {
                        if x["did"] == did.as_str() && x["siid"] == *siid && x["piid"] == *piid {
                            let new = &x["value"];
                            let old = self.seen.insert(r.id, new.clone());
                            let begins = if r.now {
                                let (is, was) = (holds(op, new, value), r.was);
                                r.was = is;
                                turned |= is != was;
                                is && !was
                            } else {
                                old.as_ref().is_some_and(|old| begins(op, old, new, value))
                            };
                            if begins && !self.ours.contains_key(did) {
                                ids.push((r.id, json!({"value": new, "old": old})));
                            }
                        }
                    }
                }
                _ => {}
            }
        }
        self.save_if(turned);
        self.run(ids)
    }

    /// Minutes that have begun since the last call. A clock that jumps (it is set after boot) makes up for nothing.
    fn clock(&mut self, now: i64) -> Vec<Due> {
        let m = (now + crate::util::TZ_OFFSET).div_euclid(60);
        let since = std::mem::replace(&mut self.minute, m);
        if since == 0 || m <= since || m - since > 3 {
            return vec![];
        }
        let ids = self.list.iter().filter(|r| match &r.when {
            When::Time { minute, days } => (since + 1..=m).any(|m| {
                let day = (m.div_euclid(1440) + 3).rem_euclid(7) + 1; // 1970-01-01 was a Thursday
                m.rem_euclid(1440) == *minute && (days.is_empty() || days.contains(&day))
            }),
            _ => false,
        }).map(|r| (r.id, json!({}))).collect();
        self.run(ids)
    }
}

pub fn add(rules: &Shared, r: Rule) -> Result<u32, String> {
    let r = rules.lock().unwrap().add(r)?;
    let (rules, id) = (rules.clone(), r.id);
    std::thread::spawn(move || look(&rules, &r));
    Ok(id)
}

/// Switch a rule off, script and all, or on again.
pub fn put_aside(rules: &Shared, id: u32, off: bool) -> Result<(), String> {
    let r = rules.lock().unwrap().put_aside(id, off)?;
    if !off {
        let rules = rules.clone();
        std::thread::spawn(move || look(&rules, &r));
    }
    Ok(())
}

/// How is it now? Asked over the air, so nobody has to wait for it; what is
/// reported meanwhile is newer.
fn look(rules: &Shared, r: &Rule) {
    let When::Property { did, siid, piid, .. } = &r.when else { return };
    if let Ok(v) = bus::miot("get_properties", json!([{"did": did, "siid": siid, "piid": piid}])) {
        if v[0]["code"] == 0 {
            rules.lock().unwrap().found(r.id, &v[0]["value"]);
        }
    }
}

/// `act` is a command a rule gives, not the user: what comes of it sets off no rule.
pub fn by_itself<T>(rules: &Shared, tool: &str, a: &Value, act: impl FnOnce() -> Result<T, String>) -> Result<T, String> {
    let did = a["d"].as_str().unwrap_or("");
    let (target, value) = (crate::brain::address(&a["p"]).ok(), crate::brain::value(&a["v"]).ok());
    match (tool, target, value) {
        ("set", Some((s, p)), Some(v)) => {
            rules.lock().unwrap().set_by_us(did, s, p, &v);
            let r = act();
            if r.is_err() {
                // who knows how it is now
                let again: Vec<Rule> = {
                    let mut all = rules.lock().unwrap();
                    let ids = all.ids_of(did);
                    all.seen.retain(|id, _| !ids.contains(id));
                    all.list.iter().filter(|r| ids.contains(&r.id)).cloned().collect()
                };
                again.iter().for_each(|r| look(rules, r));
            }
            r
        }
        ("do", ..) => {
            rules.lock().unwrap().ours.insert(did.into(), Instant::now() + ACTION);
            let r = act();
            rules.lock().unwrap().ours.insert(did.into(), Instant::now() + AFTER_ACTION);
            r
        }
        _ => act(),
    }
}

/// What a device reported is remembered, whether a rule wants it or not.
fn journal(method: &str, p: &Value) {
    let (mut j, now) = (JOURNAL.lock().unwrap(), crate::util::now_secs());
    let mut note = |x: &Value, iid: &str, v: Value, event| {
        if let Some(did) = x["did"].as_str() {
            j.note(now, did, &format!("{}.{}", x["siid"], x[iid]), &v, event);
        }
    };
    match method {
        "event_occured" => note(p, "eiid", args_of(p).into(), true),
        "properties_changed" => p.as_array().into_iter().flatten().for_each(|x| note(x, "piid", x["value"].clone(), false)),
        _ => {}
    }
}

/// Listen for good, and pass on what is due.
pub fn watch(rules: Shared, due: impl Fn(Due)) {
    let tick = |rules: &Shared| {
        let due_now = {
            let mut r = rules.lock().unwrap();
            let late = std::mem::take(&mut r.late);
            late.into_iter().chain(r.clock(crate::util::now_secs())).collect::<Vec<_>>()
        };
        due_now.into_iter().for_each(&due);
        JOURNAL.lock().unwrap().write(crate::util::now_secs());
    };
    loop {
        if let Ok(c) = Conn::open("miot") {
            let _ = c.send(&json!({"id": 1, "method": "local.subscribe", "params": {"events": ["event_occured", "properties_changed"]}}));
            // what was known may have changed while nobody listened
            let all = {
                let mut r = rules.lock().unwrap();
                r.seen.clear();
                r.list.clone()
            };
            let known = rules.clone();
            std::thread::spawn(move || all.iter().for_each(|r| look(&known, r)));
            loop {
                let left = (60 - crate::util::now_secs().rem_euclid(60) as u64).min(2);
                match c.recv(Some(Instant::now() + Duration::from_secs(left))) {
                    Ok(m) if m["method"] == "local.event" => {
                        let p = &m["params"];
                        journal(p["method"].as_str().unwrap_or(""), &p["params"]);
                        let due_now = rules.lock().unwrap().report(p["method"].as_str().unwrap_or(""), &p["params"]);
                        due_now.into_iter().for_each(&due);
                    }
                    Ok(_) => {}
                    Err(e) if matches!(e.kind(), std::io::ErrorKind::WouldBlock | std::io::ErrorKind::TimedOut) => {}
                    Err(_) => break,
                }
                tick(&rules);
            }
        }
        tick(&rules);
        std::thread::sleep(Duration::from_secs(1));
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn rules(when: Vec<When>) -> Rules {
        let list = when.into_iter().zip(1..).map(|(when, id)| Rule { id, speak: "x".into(), ..Rule::new("", when) }).collect();
        Rules { list, ..Default::default() }
    }

    #[test]
    fn the_door_opens() {
        let args = BTreeMap::from([("3".to_string(), json!(2))]);
        let mut r = rules(vec![When::Event { did: "lock".into(), siid: 2, eiid: 1020, args }]);
        let event = |action: i64| json!({"did": "lock", "siid": 2, "eiid": 1020, "arguments": [{"piid": 1, "value": 2}, {"piid": 3, "value": action}]});
        assert!(r.report("event_occured", &event(1)).is_empty());
        assert_eq!(r.report("event_occured", &event(2)).len(), 1);
        assert!(r.report("event_occured", &event(2)).is_empty(), "not in circles");
    }

    #[test]
    fn a_value_begins_to_be_so() {
        let mut r = rules(vec![When::Property { did: "s".into(), siid: 2, piid: 1, op: ">".into(), value: json!(28) }]);
        let mut at = |v: f64| r.report("properties_changed", &json!([{"did": "s", "siid": 2, "piid": 1, "value": v}])).len();
        assert_eq!([at(29.0), at(27.0), at(28.5), at(29.0)], [0, 0, 1, 0], "nothing is known at first");
    }

    #[test]
    fn it_may_be_so_already() {
        let _home = crate::util::test_home();
        let mut r = rules(vec![When::Property { did: "s".into(), siid: 2, piid: 1, op: ">".into(), value: json!(65) }]);
        r.found(1, &json!(66));
        assert!(r.late.is_empty(), "no news");
        r.list[0].now = true;
        r.found(1, &json!(66));
        assert_eq!(r.late.len(), 1);
        r.found(1, &json!(67)); // the speaker was away
        assert_eq!(r.late.len(), 1, "dealt with");
        let kept: Rule = serde_json::from_str(&json!(r.list[0]).to_string()).unwrap();
        assert!(kept.was);
        let mut at = |v: i64| {
            r.ran.clear();
            r.report("properties_changed", &json!([{"did": "s", "siid": 2, "piid": 1, "value": v}])).len()
        };
        assert_eq!([at(68), at(60), at(66)], [0, 0, 1]);
        assert_eq!(r.history(1).as_array().unwrap().len(), 2);
    }

    #[test]
    fn put_aside_and_back() {
        let _home = crate::util::test_home();
        let mut r = rules(vec![When::Property { did: "s".into(), siid: 2, piid: 1, op: ">".into(), value: json!(65) }]);
        r.list[0].now = true;
        r.put_aside(1, true).unwrap();
        r.found(1, &json!(66));
        assert!(r.late.is_empty(), "switched off");
        r.put_aside(1, false).unwrap();
        r.found(1, &json!(66));
        assert_eq!(r.late.len(), 1, "like a new one");
        assert!(r.put_aside(9, true).is_err());
    }

    #[test]
    fn any_change() {
        let mut r = rules(vec![When::Property { did: "s".into(), siid: 2, piid: 1, op: "changed".into(), value: Value::Null }]);
        let mut at = |v: bool| {
            r.ran.clear();
            r.report("properties_changed", &json!([{"did": "s", "siid": 2, "piid": 1, "value": v}])).len()
        };
        assert_eq!([at(true), at(true), at(false), at(false), at(true)], [0, 0, 1, 0, 1], "repeated reports are no change");
    }

    #[test]
    fn what_rules_do_sets_off_no_rule() {
        let when = |v: bool| When::Property { did: "s".into(), siid: 2, piid: 1, op: "=".into(), value: json!(v) };
        let shared: Shared = Arc::new(Mutex::new(rules(vec![when(true), when(false)])));
        let at = |v: bool| {
            let mut r = shared.lock().unwrap();
            r.ran.clear();
            r.report("properties_changed", &json!([{"did": "s", "siid": 2, "piid": 1, "value": v}])).iter().map(|d| d.rule.id).collect::<Vec<_>>()
        };
        let set = |v: &str| by_itself(&shared, "set", &json!({"d": "s", "p": "2.1", "v": v}), || Ok(())).unwrap();
        at(false);
        assert_eq!(at(true), [1], "somebody turned it on");
        set("false");
        assert!(at(false).is_empty(), "that was us");
        assert_eq!(at(true), [1], "and again somebody");
        set("false");
        at(false);
        by_itself(&shared, "do", &json!({"d": "s", "a": "2.1"}), || Ok(())).unwrap();
        assert!(at(true).is_empty(), "toggled by us");
        shared.lock().unwrap().ours.clear();
        assert_eq!(at(false), [2]);
        let r = shared.lock().unwrap().list[0].clone();
        assert!(shared.lock().unwrap().stands(&r));
        shared.lock().unwrap().list.remove(0);
        assert!(!shared.lock().unwrap().stands(&r), "taken back");
    }

    #[test]
    fn times() {
        let mut r = rules(vec![When::Time { minute: 7 * 60, days: vec![2] }]);
        let seven = 1797894000; // Tuesday 2026-12-22 07:00
        assert!(r.clock(5).is_empty() && r.clock(seven).is_empty(), "the clock was set");
        assert!(r.clock(seven - 60).is_empty());
        assert_eq!(r.clock(seven + 1).len(), 1);
        assert!(r.clock(seven + 30).is_empty());
        r.clock(seven + 86399);
        assert!(r.clock(seven + 86400).is_empty(), "Wednesday");
    }
}
