//! Devices: MIoT properties and actions, through lx06-miot or, for what it cannot reach, the Mi Home cloud.
use crate::bus;
use crate::catalog::{Catalog, Device, Route, SELF, SENSITIVE};
use crate::climate;
use crate::cloud::Cloud;
use crate::infrared::Infrared;
use serde_json::{json, Value};
use std::collections::{BTreeMap, HashMap};
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// lx06-miot: nobody here answers for this device
const NOT_LOCAL: i64 = -4003;
/// nothing came back over the air; it may have been carried out all the same
const NO_ANSWER: i64 = -704083036;

pub struct Home {
    pub devices: HashMap<String, Device>,
    cloud: Option<Arc<Cloud>>,
    max_volume: i64,
    /// by number in the prompt
    dids: Vec<String>,
    /// what was read when the user began to speak: position -> (when, text)
    states: Mutex<BTreeMap<usize, (Instant, String)>>,
    /// how many of the devices here are still being read
    looking: AtomicUsize,
    ir: Arc<Infrared>,
}

/// Values read ahead are old after this; whoever asks then reads for themselves.
const FRESH: Duration = Duration::from_secs(20);

/// A sensor speaks when it likes, and the gateway forgets with every restart: then what it said last, and when.
fn heard(mut r: Value) -> Value {
    for x in r.as_array_mut().into_iter().flatten().filter(|x| x["code"] != 0 && x["piid"].as_i64().is_some_and(|p| p >= 1000)) {
        let last = x["did"].as_str().and_then(|d| crate::journal::last(d, &format!("{}.{}", x["siid"], x["piid"])));
        if let Some((at, v)) = last {
            (x["code"], x["value"], x["at"]) = (json!(0), v, json!(at));
        }
    }
    r
}

const BATTERY: &str = "battery-level";

/// A property that is only ever told by the device itself, and has not been.
fn silent(x: &Value) -> bool {
    x["code"] != 0 && x["piid"].as_i64().is_some_and(|p| p >= 1000)
}

/// `known`: the cloud's answer. `lasting`: what may be old.
fn fill(r: &mut Value, known: &Value, lasting: &[(i64, i64)], now: i64) {
    for x in r.as_array_mut().into_iter().flatten().filter(|x| silent(x)) {
        let hit = known.as_array().into_iter().flatten().find(|k| k["siid"] == x["siid"] && k["piid"] == x["piid"] && k["code"] == 0 && !k["value"].is_null());
        let old = |t: i64| !(0..crate::journal::HEARD).contains(&(now - t));
        let may = |x: &Value| x["siid"].as_i64().zip(x["piid"].as_i64()).is_some_and(|p| lasting.contains(&p));
        match hit.map(|k| (&k["value"], k["updateTime"].as_i64().filter(|t| *t > 0))) {
            Some((v, t)) if may(x) || t.is_some_and(|t| !old(t)) => {
                (x["code"], x["value"]) = (json!(0), v.clone());
                if let Some(t) = t {
                    x["at"] = json!(crate::journal::when(t));
                }
            }
            _ => x["note"] = json!("它还没有上报过这一项，要等它自己报；不说明离线或没电"),
        }
    }
}

impl Home {
    pub fn new(cat: &Catalog, max_volume: i64, ir: Arc<Infrared>) -> Home {
        Home { devices: cat.devices.iter().map(|d| (d.did.clone(), d.clone())).collect(), cloud: Cloud::load().ok().map(Arc::new), max_volume,
               dids: cat.devices.iter().map(|d| d.did.clone()).collect(), states: Mutex::default(), looking: AtomicUsize::new(0), ir }
    }

    pub fn kind(&self, did: &str) -> Option<&str> {
        self.devices.get(did).map(|d| d.kind.as_str())
    }

    /// The device the model means by a number of the prompt.
    pub fn did(&self, n: usize) -> Option<&str> {
        self.dids.get(n).map(String::as_str)
    }

    /// Read what people ask about; `states()` has it as soon as it is there. Here every device is read on its own:
    /// a sensor's value is known, a switch is asked over the air. The cloud takes them all at once.
    pub fn look(self: &Arc<Self>) {
        let mine = |route: Route| (0..self.dids.len()).filter(|n| {
            let d = &self.devices[&self.dids[*n]];
            d.route == route && !SENSITIVE.contains(&d.kind.as_str()) && !d.state.is_empty()
        }).collect::<Vec<_>>();
        let local: Vec<Vec<usize>> = mine(Route::Local).into_iter().map(|n| vec![n]).collect();
        self.looking.store(local.len(), Ordering::SeqCst);
        for some in local {
            let me = self.clone();
            std::thread::spawn(move || {
                me.read(&some, |params| bus::miot("get_properties", params).map(heard));
                // one of an earlier look may still come in
                let _ = me.looking.try_update(Ordering::SeqCst, Ordering::SeqCst, |n| n.checked_sub(1));
            });
        }
        let (me, some) = (self.clone(), mine(Route::Cloud));
        if self.cloud.is_some() && !some.is_empty() {
            std::thread::spawn(move || me.read(&some, |params| me.cloud.as_ref().unwrap().call("/miotspec/prop/get", &json!({"params": params}))));
        }
        for n in (0..self.dids.len()).filter(|n| self.devices[&self.dids[*n]].route == Route::Infrared) {
            let me = self.clone();
            std::thread::spawn(move || match me.ir.look(me.cloud.as_ref(), &me.dids[n]) {
                Ok(last) => me.saw(n, &climate::describe(&last)),
                Err(e) => crate::log!("[home] states: {e}"),
            });
        }
    }

    fn saw(&self, n: usize, text: &str) {
        let d = &self.devices[&self.dids[n]];
        self.states.lock().unwrap().insert(n, (Instant::now(), format!("{}“{}”#{n} {text}", d.room, d.name)));
    }

    fn cloud(&self) -> Result<&Cloud, String> {
        self.cloud.as_deref().ok_or_else(|| "没有米家账号凭据，无法控制这个设备".into())
    }

    pub fn climate(&self, did: &str, a: &Value) -> Result<Value, String> {
        if self.devices.get(did).is_none_or(|d| d.route != Route::Infrared) {
            return Err("d 不是红外空调，用 get、set、do".into());
        }
        self.ir.climate(self.cloud.as_ref(), did, a)
    }

    fn remote(&self, did: &str) -> Result<bool, String> {
        let d = self.devices.get(did).ok_or("清单里没有这个设备")?;
        if d.route == Route::Local { Err("这个设备不是红外的".into()) } else { Ok(d.route == Route::Infrared) }
    }

    /// Everything an infrared device of Mi Home can do.
    pub fn buttons(&self, did: &str) -> Result<Value, String> {
        self.ir.list(self.cloud.as_ref(), did, self.remote(did)?)
    }

    pub fn press(&self, did: &str, key: &str) -> Result<Value, String> {
        self.ir.press(self.cloud.as_ref(), did, self.remote(did)?, key)
    }

    fn read(&self, some: &[usize], ask: impl Fn(Value) -> Result<Value, String>) {
        let some = || some.iter().map(|n| (*n, &self.dids[*n], &self.devices[&self.dids[*n]].state));
        let params = some().flat_map(|(_, did, state)| state.iter().map(|(s, p, _)| json!({"did": wire(did), "siid": s, "piid": p}))).collect();
        let r = match ask(Value::Array(params)) {
            Ok(r) => r,
            Err(e) => return crate::log!("[home] states: {e}"),
        };
        for (n, did, state) in some() {
            // with its place, and what is missing said aloud: else the model takes the number of another device
            let text: Vec<String> = state.iter().filter_map(|(s, p, name)| {
                let v = r.as_array().into_iter().flatten().find(|x| x["did"] == wire(did) && x["siid"] == *s && x["piid"] == *p && x["code"] == 0);
                if v.is_none() && *p >= 1000 && name == BATTERY {
                    return None; // nearly always, and no reason to worry
                }
                Some(v.map_or(format!("{name}没读到"), |v| format!("{name}={}{}", short(&v["value"]), v["at"].as_str().map(|t| format!("（{t} 上报）")).unwrap_or_default())))
            }).collect();
            self.saw(n, &text.join(" "));
        }
    }

    pub fn states(&self) -> String {
        // typed in the app, a sentence comes at once; a moment here is cheaper than asking the model twice
        let end = Instant::now() + Duration::from_millis(50);
        while self.looking.load(Ordering::SeqCst) > 0 && Instant::now() < end {
            std::thread::sleep(Duration::from_millis(5));
        }
        let s = self.states.lock().unwrap();
        s.values().filter(|(t, _)| t.elapsed() < FRESH).map(|(_, s)| s.as_str()).collect::<Vec<_>>().join("；")
    }

    fn send(&self, did: &str, method: &str, params: Value, path: &str) -> Result<Value, String> {
        if self.devices.get(did).ok_or_else(|| format!("未知设备 {did}"))?.route == Route::Local {
            let mut r = bus::miot(method, params.clone())?;
            if method == "get_properties" {
                r = self.told(did, heard(r));
            }
            let code = if r.is_array() { &r[0]["code"] } else { &r["code"] };
            if code.as_i64() != Some(NOT_LOCAL) || self.cloud.is_none() {
                return Ok(r);
            }
        }
        self.cloud()?.call(path, &json!({"params": params}))
    }

    /// What a sensor has not said here, the cloud may know from before: the charge of a battery is told once in days.
    /// Anything else must be recent; scripts act on it.
    fn told(&self, did: &str, mut r: Value) -> Value {
        let missing: Vec<Value> = r.as_array().into_iter().flatten().filter(|x| silent(x)).map(|x| json!({"did": x["did"], "siid": x["siid"], "piid": x["piid"]})).collect();
        if missing.is_empty() {
            return r;
        }
        let known = self.cloud.as_ref().and_then(|c| c.call("/miotspec/prop/get", &json!({"params": missing})).inspect_err(|e| crate::log!("[home] {e}")).ok()).unwrap_or_default();
        let lasting: Vec<(i64, i64)> = self.devices.get(did).into_iter().flat_map(|d| &d.state).filter(|(_, _, n)| n == BATTERY).map(|(s, p, _)| (*s, *p)).collect();
        fill(&mut r, &known, &lasting, crate::util::now_secs());
        r
    }

    /// One {"siid","piid","code","value"} per pair, in order.
    pub fn get(&self, did: &str, pairs: &[(i64, i64)]) -> Result<Vec<Value>, String> {
        if self.devices.get(did).is_some_and(|d| d.route == Route::Infrared) {
            return Ok(vec![json!({"last_set": climate::describe(&self.ir.state(self.cloud.as_ref(), did)?)})]);
        }
        let params = pairs.iter().map(|(s, p)| json!({"did": wire(did), "siid": s, "piid": p})).collect();
        let r = self.send(did, "get_properties", Value::Array(params), "/miotspec/prop/get")?;
        Ok(pairs.iter().map(|(s, p)| {
            let hit = r.as_array().into_iter().flatten().find(|x| x["siid"] == *s && x["piid"] == *p);
            let mut v = json!({"siid": s, "piid": p, "code": hit.map(|h| &h["code"]), "value": hit.map(|h| &h["value"])});
            for k in ["at", "note"] {
                if let Some(x) = hit.map(|h| &h[k]).filter(|x| !x.is_null()) {
                    v[k] = x.clone();
                }
            }
            v
        }).collect())
    }

    /// {"code", "readback"}: written, then read until the device shows it.
    pub fn set(&self, did: &str, siid: i64, piid: i64, value: Value) -> Result<Value, String> {
        if did == SELF && (siid, piid) == (2, 1) && value.as_i64().is_none_or(|v| v > self.max_volume) {
            return Err(format!("音量最多只能设到 {}", self.max_volume));
        }
        let write = || self.send(did, "set_properties", json!([{"did": wire(did), "siid": siid, "piid": piid, "value": value}]), "/miotspec/prop/set")
            .map(|r| r[0]["code"].clone());
        let mut code = write()?;
        if code == NO_ANSWER {
            // only its answer may be lost. A device that answers now, with another value, is worth a second try
            let now = self.get(did, &[(siid, piid)])?.remove(0);
            if now["code"] == 0 && same(&now["value"], &value) {
                return Ok(json!({"code": 0, "readback": now}));
            }
            if now["code"] == 0 {
                code = write()?;
            }
        }
        if !matches!(code.as_i64(), Some(0 | 1)) {
            return Err(refusal(&code));
        }
        // code 1: accepted, applied later (mesh). An early read would show the old value.
        let deadline = Instant::now() + Duration::from_millis(1500);
        loop {
            let rb = match self.get(did, &[(siid, piid)]) {
                Ok(mut v) => v.remove(0),
                Err(e) => return Ok(json!({"code": code, "readback": e})),
            };
            if same(&rb["value"], &value) || Instant::now() >= deadline {
                return Ok(json!({"code": code, "readback": rb}));
            }
            std::thread::sleep(Duration::from_millis(100));
        }
    }

    pub fn action(&self, did: &str, siid: i64, aiid: i64, args: Value) -> Result<Value, String> {
        let r = self.send(did, "action", json!({"did": wire(did), "siid": siid, "aiid": aiid, "in": args}), "/miotspec/action")?;
        if r["code"].as_i64().unwrap_or(0) < 0 { Err(refusal(&r["code"])) } else { Ok(r) }
    }
}

fn refusal(code: &Value) -> String {
    if *code == NO_ANSWER { "没有收到设备的回应，可能离线或信号不好，不确定有没有执行".into() } else { format!("设备拒绝了，错误码 {code}") }
}

fn wire(did: &str) -> &str {
    if did == SELF { "" } else { did }
}

/// 17.600000381469727 is a float's 17.6.
fn short(v: &Value) -> Value {
    match v.as_f64() {
        Some(x) if v.is_f64() => json!((x * 100.0).round() / 100.0),
        _ => v.clone(),
    }
}

/// 26 and 26.0 are the same setting.
pub fn same(a: &Value, b: &Value) -> bool {
    a == b || matches!((a.as_f64(), b.as_f64()), (Some(x), Some(y)) if (x - y).abs() < 1e-6)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_a_sensor_has_not_said() {
        let now = 1_800_000_000;
        let mut r = json!([{"siid": 2, "piid": 1001, "code": -1}, {"siid": 2, "piid": 1002, "code": -1}, {"siid": 3, "piid": 1003, "code": -1}, {"siid": 2, "piid": 1, "code": -1}]);
        let known = json!([{"siid": 2, "piid": 1001, "code": 0, "value": 17, "updateTime": now - 60}, {"siid": 2, "piid": 1002, "code": 0, "value": 60, "updateTime": now - 7200},
                           {"siid": 3, "piid": 1003, "code": 0, "value": 90, "updateTime": now - 900_000}, {"siid": 2, "piid": 1, "code": 0, "value": 5, "updateTime": now}]);
        fill(&mut r, &known, &[(3, 1003)], now);
        assert_eq!((&r[0]["value"], &r[1]["value"], &r[2]["value"], &r[3]["value"]), (&json!(17), &Value::Null, &json!(90), &Value::Null), "{r}");
        assert!(r[1]["note"].is_string() && r[2]["at"].is_string() && r[3]["note"].is_null());
    }
}
