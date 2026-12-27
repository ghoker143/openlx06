//! What the devices really report. The public specification says what a product could report; this is what the ones
//! in this home did, so that a rule is not built on an event that never comes. Kept in HOME/journal.json.
use crate::util::{load_json, local_parts, now_secs};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, VecDeque};
use std::sync::{LazyLock, Mutex};

/// of each event and property
const LAST: usize = 10;
/// different values of an argument that are counted; more is a time or a measurement, not a choice
const CHOICES: usize = 12;
/// of devices, and of events and properties of one
const MANY: usize = 60;
/// Flash wears: events are written after a minute at the latest, mere values after half an hour (s).
const SOON: i64 = 60;
const LATER: i64 = 1800;
/// this much makes "never seen" mean something
const DAYS: i64 = 3 * 86400;
const TIMES: u64 = 3;
/// a sensor speaks up every ten minutes or so
pub const HEARD: i64 = 3600;

#[derive(Serialize, Deserialize, Default, Clone)]
struct Kind {
    n: u64,
    /// when, and the value or the arguments
    last: VecDeque<(i64, Value)>,
    /// argument -> value -> how often; null: too many to count
    #[serde(default, skip_serializing_if = "BTreeMap::is_empty")]
    args: BTreeMap<String, Option<BTreeMap<String, u64>>>,
}

#[derive(Serialize, Deserialize, Default, Clone)]
struct Device {
    #[serde(default)]
    events: BTreeMap<String, Kind>,
    #[serde(default)]
    properties: BTreeMap<String, Kind>,
}

#[derive(Serialize, Deserialize, Default)]
pub struct Journal {
    /// listening since
    since: i64,
    devices: BTreeMap<String, Device>,
    #[serde(skip)]
    written: i64,
    /// something new: 1 a value, 2 an event
    #[serde(skip)]
    dirty: u8,
}

pub static JOURNAL: LazyLock<Mutex<Journal>> = LazyLock::new(|| Mutex::new(load_json(&path())));

fn path() -> std::path::PathBuf {
    crate::config::home("journal.json")
}

pub fn when(t: i64) -> String {
    let (_, m, d, h, mi, s, _) = local_parts(t);
    format!("{m:02}-{d:02} {h:02}:{mi:02}:{s:02}")
}

impl Journal {
    /// A report on the bus. `id` is "2.1020".
    pub fn note(&mut self, now: i64, did: &str, id: &str, value: &Value, event: bool) {
        if now < crate::util::CLOCK_SET {
            return;
        }
        if self.since == 0 {
            self.since = now;
        }
        if self.devices.len() >= MANY && !self.devices.contains_key(did) {
            return;
        }
        let d = self.devices.entry(did.into()).or_default();
        let kinds = if event { &mut d.events } else { &mut d.properties };
        if kinds.len() >= MANY && !kinds.contains_key(id) {
            return;
        }
        let k = kinds.entry(id.into()).or_default();
        k.n += 1;
        k.last.push_back((now, value.clone()));
        if k.last.len() > LAST {
            k.last.pop_front();
        }
        for (a, v) in value.as_object().into_iter().flatten().filter(|_| event) {
            let tally = k.args.entry(a.clone()).or_insert_with(|| Some(BTreeMap::new()));
            if let Some(t) = tally {
                *t.entry(v.to_string()).or_default() += 1;
                if t.len() > CHOICES {
                    *tally = None;
                }
            }
        }
        self.dirty = self.dirty.max(1 + event as u8);
    }

    pub fn write(&mut self, now: i64) {
        if self.dirty == 0 || now - self.written < if self.dirty == 2 { SOON } else { LATER } {
            return;
        }
        (self.written, self.dirty) = (now, 0);
        if let Err(e) = crate::util::write_private(&path(), json!(self).to_string().as_bytes()) {
            crate::log!("[journal] not saved: {e}");
        }
    }

    /// The last value it has reported, unless that is too long ago to go by.
    fn last(&self, now: i64, did: &str, id: &str) -> Option<(String, Value)> {
        let (t, v) = self.devices.get(did)?.properties.get(id)?.last.back()?;
        (0..HEARD).contains(&(now - t)).then(|| (when(*t), v.clone()))
    }

    /// What this device has reported, with the last `n` of each.
    pub fn seen(&self, did: &str, n: usize) -> Value {
        if self.since == 0 {
            return json!("还没有开始记录");
        }
        let show = |k: &BTreeMap<String, Kind>| -> Value {
            k.iter().map(|(id, k)| {
                let last: Vec<Value> = k.last.iter().rev().take(n).map(|(t, v)| json!([when(*t), v])).collect();
                let mut v = json!({"times": k.n, "last": last});
                let args: BTreeMap<_, _> = k.args.iter().filter_map(|(a, t)| Some((a, t.as_ref()?))).collect();
                if !args.is_empty() {
                    v["values"] = json!(args);
                }
                (id.clone(), v)
            }).collect::<serde_json::Map<_, _>>().into()
        };
        let none = Device::default();
        let d = self.devices.get(did).unwrap_or(&none);
        json!({"since": when(self.since), "events": show(&d.events), "properties": show(&d.properties)})
    }

    /// Why this event may never come: it, or one with these arguments, has not been seen. `sure`: only if there was
    /// enough to see.
    pub fn doubt(&self, now: i64, did: &str, id: &str, args: &BTreeMap<String, Value>, sure: bool) -> Option<String> {
        let long = self.since > 0 && now - self.since >= DAYS;
        let Some(k) = self.devices.get(did).and_then(|d| d.events.get(id)) else {
            let since = if self.since == 0 { "还没有开始记录".into() } else { format!("从 {} 开始记录", when(self.since)) };
            return (long || !sure).then(|| format!("从没收到过它的事件 {id}（{since}）"));
        };
        if sure && !long && k.n < TIMES {
            return None;
        }
        args.iter().find_map(|(a, v)| {
            let seen = match k.args.get(a) {
                Some(None) => return None,
                Some(Some(t)) => t.keys().cloned().collect::<Vec<_>>(),
                None => vec![],
            };
            let known = seen.iter().any(|s| serde_json::from_str(s).is_ok_and(|s: Value| crate::home::same(&s, v)));
            (!known).then(|| format!("收到过 {} 次事件 {id}，参数 {a} 从来不是 {v}（见过的值：{}）", k.n, if seen.is_empty() { "没有这个参数".into() } else { seen.join("、") }))
        })
    }
}

fn seen(did: &str, n: usize) -> Value {
    JOURNAL.lock().unwrap().seen(did, n)
}

/// The public specification of a device (catalog::events), and what of it is real.
pub fn compare(mut spec: Value, did: &str, n: usize) -> Value {
    let seen = seen(did, n);
    let never = never(&spec["events"], &seen["events"]);
    if !never.is_empty() {
        spec["never"] = json!(never);
    }
    spec["seen"] = seen;
    spec
}

/// The choices of the specification that did not come although the event did: "2.1020 参数 1: 1=Indoor". That is
/// easily missed in a list of what came.
fn never(events: &Value, seen: &Value) -> Vec<String> {
    let mut out = vec![];
    for e in events.as_array().into_iter().flatten() {
        let id = e["e"].as_str().unwrap_or("");
        if seen[id]["times"].as_u64().is_none_or(|n| n < TIMES) {
            continue;
        }
        for (a, text) in e["args"].as_object().into_iter().flatten() {
            let choices = text.as_str().and_then(|t| Some(t.split_once('{')?.1.split_once('}')?.0)).unwrap_or("");
            let missing: Vec<&str> = choices.split(", ").filter(|c| c.split_once('=').is_some_and(|(v, _)| seen[id]["values"][a][v].is_null())).collect();
            if !missing.is_empty() {
                out.push(format!("{id} 参数 {a}: {}", missing.join(", ")));
            }
        }
    }
    out
}

/// (when, value)
pub fn last(did: &str, id: &str) -> Option<(String, Value)> {
    JOURNAL.lock().unwrap().last(now_secs(), did, id)
}

pub fn doubt(did: &str, id: &str, args: &BTreeMap<String, Value>, sure: bool) -> Option<String> {
    JOURNAL.lock().unwrap().doubt(now_secs(), did, id, args, sure)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_last_value_for_a_while() {
        let (mut j, t) = (Journal::default(), 1_800_000_000);
        j.note(t, "s", "2.1002", &json!(63), false);
        j.note(t + 60, "s", "2.1002", &json!(64), false);
        assert_eq!(j.last(t + 600, "s", "2.1002").unwrap().1, 64);
        assert!(j.last(t + 60 + HEARD, "s", "2.1002").is_none() && j.last(t, "s", "2.1002").is_none() && j.last(t, "s", "2.1").is_none());
    }

    #[test]
    fn a_lock_that_says_nothing_from_inside() {
        let (mut j, t) = (Journal::default(), 1_800_000_000);
        let of = |a: &str, v: i64| BTreeMap::from([(a.to_string(), json!(v))]);
        assert!(j.doubt(t, "L", "2.1020", &of("1", 1), false).is_some() && j.doubt(t, "L", "2.1020", &of("1", 1), true).is_none());
        j.note(5, "L", "2.1020", &json!({}), true);
        assert_eq!(j.since, 0, "the clock is not set yet");
        for i in 0..20 {
            j.note(t + i, "L", "2.1020", &json!({"1": 2, "3": 2, "5": i}), true);
        }
        assert!(j.doubt(t, "L", "2.1020", &of("1", 1), true).unwrap().contains("20 次"));
        assert!(j.doubt(t, "L", "2.1020", &of("1", 2), false).is_none() && j.doubt(t, "L", "2.1020", &of("5", 999), false).is_none(), "times are not counted");
        assert!(j.doubt(t, "L", "3.1", &of("1", 1), true).is_none() && j.doubt(t + DAYS, "L", "3.1", &of("1", 1), true).is_some());
        let s = j.seen("L", 2);
        assert_eq!((&s["events"]["2.1020"]["times"], s["events"]["2.1020"]["last"].as_array().unwrap().len()), (&json!(20), 2));
        let spec = json!([{"e": "2.1020", "args": {"1": "2.1 position (uint8,) {1=Indoor, 2=Outdoor}", "5": "2.5 time (uint32,) [0..9]"}}, {"e": "3.1", "args": {"1": "x {1=A}"}}]);
        assert_eq!(never(&spec, &s["events"]), ["2.1020 参数 1: 1=Indoor"]);
        let again: Journal = serde_json::from_str(&json!(j).to_string()).unwrap();
        assert_eq!(again.seen("L", 9), j.seen("L", 9));
    }
}
