//! What there is to control: the gateway's own devices (lx06-miot), described by the public MIoT specifications.
//! Nothing of this is configured: what the owner calls them and in which rooms they and this speaker are is asked
//! from the cloud again and again with the speaker's own identity (`sync_account`). A Mi Home login (cloud.rs), if
//! there is one, adds the devices the gateway does not have and the place of the home. The last answer is kept in
//! HOME/account.json, the result in HOME/catalog.json, specifications in HOME/spec/.
use crate::cloud::Cloud;
use crate::config::home;
use crate::log;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, BTreeSet};
use std::time::Duration;

/// The speaker itself.
pub const SELF: &str = "self";
/// Kinds whose writes need a spoken yes.
pub const SENSITIVE: [&str; 2] = ["lock", "camera"];

#[derive(Serialize, Deserialize, Clone, PartialEq, Debug)]
pub enum Route {
    /// lx06-miot answers for it: the speaker itself, BLE and mesh devices
    Local,
    Cloud,
    /// an air conditioner's remote in the Mi Home app (climate.rs)
    Infrared,
}

#[derive(Serialize, Deserialize, Clone, Debug)]
pub struct Device {
    pub did: String,
    pub name: String,
    pub room: String,
    pub kind: String,
    pub route: Route,
    /// what is read when the user begins to speak: siid, piid, name
    pub state: Vec<(i64, i64, String)>,
    /// what the gateway can translate, as far as it has ever said
    #[serde(default)]
    pub props: BTreeSet<(i64, i64)>,
}

#[derive(Serialize, Deserialize, Clone, Default)]
pub struct Catalog {
    /// the speaker's room
    pub room: String,
    pub devices: Vec<Device>,
    /// for the prompt
    pub text: String,
}

const SELF_TEXT: &str = "- #0 音箱本机 | 类型:speaker\n    speaker: 2.1 volume (uint8,rwn) [0..100 step 1]\n    microphone: 4.1 mute (bool,rwn)";
/// Properties people ask about.
const STATE: [&str; 13] = ["on", "temperature", "relative-humidity", "target-temperature", "target-humidity", "brightness", "volume",
                           "playing-state", "mode", "heat-level", "fault", "status", "battery-level"];

/// Not worth asking a switch or lamp for over the air, one by one, whenever somebody begins to speak.
const NOT_OVER_THE_AIR: [&str; 3] = ["mode", "fault", "status"];

fn short(urn: &str) -> &str {
    urn.split(':').nth(3).unwrap_or(urn)
}

fn fmt_prop(siid: i64, p: &Value) -> String {
    let acc: String = p["access"].as_array().into_iter().flatten()
        .filter_map(|a| a.as_str().and_then(|s| s.chars().next())).collect();
    let mut rng = String::new();
    if let Some(vl) = p["value-list"].as_array().filter(|a| !a.is_empty()) {
        let items: Vec<String> = vl.iter().map(|v| format!("{}={}", v["value"], v["description"].as_str().unwrap_or(""))).collect();
        rng = format!(" {{{}}}", items.join(", "));
    } else if let Some(r) = p["value-range"].as_array().filter(|a| a.len() >= 3) {
        rng = format!(" [{}..{} step {}]", r[0], r[1], r[2]);
    }
    let unit = match p["unit"].as_str() {
        Some(u) if u != "none" => format!(" {u}"),
        _ => String::new(),
    };
    format!("{siid}.{} {} ({},{acc}){rng}{unit}", p["iid"], short(p["type"].as_str().unwrap_or("")), p["format"].as_str().unwrap_or(""))
}

/// The lines below a device: its services. `only`: what the gateway knows how to translate.
fn describe(spec: &Value, only: Option<&BTreeSet<(i64, i64)>>) -> String {
    let mut out = String::new();
    for s in spec["services"].as_array().into_iter().flatten() {
        let name = short(s["type"].as_str().unwrap_or(""));
        let siid = s["iid"].as_i64().unwrap_or(0);
        if name == "device-information" {
            continue;
        }
        let mut items: Vec<String> = s["properties"].as_array().into_iter().flatten()
            .filter(|p| p["access"].as_array().is_some_and(|a| !a.is_empty()))
            .filter(|p| only.is_none_or(|o| o.contains(&(siid, p["iid"].as_i64().unwrap_or(0)))))
            .map(|p| fmt_prop(siid, p)).collect();
        if only.is_none() {
            items.extend(s["actions"].as_array().into_iter().flatten()
                .map(|a| format!("动作{siid}.{} {}(in:{})", a["iid"], short(a["type"].as_str().unwrap_or("")), a["in"])));
        }
        if !items.is_empty() {
            out += &format!("\n    {name}: {}", items.join("; "));
        }
    }
    out
}

/// What to read ahead: the main service, the climate around it, the battery.
fn state(spec: &Value, only: Option<&BTreeSet<(i64, i64)>>) -> Vec<(i64, i64, String)> {
    let services = || spec["services"].as_array().into_iter().flatten().filter(|s| short(s["type"].as_str().unwrap_or("")) != "device-information");
    let main = services().filter_map(|s| s["iid"].as_i64()).min();
    let mut out = vec![];
    for s in services() {
        let siid = s["iid"].as_i64().unwrap_or(0);
        if Some(siid) != main && !["environment", "battery", "play-control"].contains(&short(s["type"].as_str().unwrap_or(""))) {
            continue;
        }
        for p in s["properties"].as_array().into_iter().flatten() {
            let (piid, name) = (p["iid"].as_i64().unwrap_or(0), short(p["type"].as_str().unwrap_or("")));
            let readable = p["access"].as_array().is_some_and(|a| a.iter().any(|a| a == "read"));
            if readable && STATE.contains(&name) && only.is_none_or(|o| o.contains(&(siid, piid))) {
                out.push((siid, piid, name.to_string()));
            }
        }
    }
    out
}

/// Without a specification: the bare numbers.
fn describe_raw(props: &Value) -> String {
    let v: Vec<String> = props.as_array().into_iter().flatten()
        .map(|p| format!("{}.{} ({})", p["siid"], p["piid"], p["format"].as_str().unwrap_or(""))).collect();
    if v.is_empty() { String::new() } else { format!("\n    未知含义: {}", v.join("; ")) }
}

fn between<'a>(s: &'a str, a: &str, end: &[char]) -> Option<&'a str> {
    let s = &s[s.find(a)? + a.len()..];
    Some(&s[..s.find(end)?])
}

struct Specs(ureq::Agent);

impl Specs {
    fn page(&self, path: &str) -> Result<String, String> {
        self.0.get(&format!("https://home.miot-spec.com/{path}")).call().map_err(|e| e.to_string())?
            .into_string().map_err(|e| e.to_string())
    }

    /// {"model","name","spec"} of a product. `key`: "p/<product id>" or "spec/<model>".
    fn get(&self, key: &str) -> Result<Value, String> {
        if !key.chars().all(|c| c.is_ascii_alphanumeric() || "/._-".contains(c)) || key.contains("..") {
            return Err("bad product".into());
        }
        let file = home(&format!("spec/{}.json", key.replace('/', "-")));
        if let Some(v) = std::fs::read_to_string(&file).ok().and_then(|s| serde_json::from_str(&s).ok()) {
            return Ok(v);
        }
        let mut name = String::new();
        let model = match key.strip_prefix("spec/") {
            Some(m) => m.to_string(),
            None => {
                let page = self.page(key)?;
                name = page.find("<h1").and_then(|i| between(&page[i..], ">", &['<'])).unwrap_or("").trim().to_string();
                between(&page, "href=\"/spec/", &['"']).ok_or("no such product")?.to_string()
            }
        };
        let page = self.page(&format!("spec/{model}"))?;
        let urn = between(&page, "urn:miot-spec-v2:device:", &['"', '<', '&', ' ', '\n']).ok_or("no specification")?;
        let spec: Value = self.0.get("https://miot-spec.org/miot-spec-v2/instance")
            .query("type", &format!("urn:miot-spec-v2:device:{urn}")).call().map_err(|e| e.to_string())?
            .into_json().map_err(|e| e.to_string())?;
        let v = json!({"model": model, "name": name, "spec": spec});
        let _ = crate::util::write_private(&file, v.to_string().as_bytes());
        Ok(v)
    }
}

/// The gateway's devices, as lx06-miot reports them (empty while it is still starting).
pub fn gateway() -> Vec<Value> {
    match crate::bus::miot("local.catalog", Value::Null) {
        Ok(v) => v["devices"].as_array().cloned().unwrap_or_default(),
        Err(e) => {
            log!("[catalog] gateway: {e}");
            vec![]
        }
    }
}

fn specs() -> Specs {
    Specs(ureq::AgentBuilder::new().timeout(Duration::from_secs(30)).user_agent("lx06-catalog/1.0").build())
}

/// What a device reports to this speaker, looked up when it is asked for: too much for the prompt.
pub fn events(did: &str) -> Result<Value, String> {
    let g = gateway().into_iter().find(|g| g["did"] == did).ok_or("这个设备的变化不经过音箱，没法监听；定时可以")?;
    let key = match account()["devices"][did]["model"].as_str() {
        Some(m) => format!("spec/{m}"),
        None => format!("p/{}", g["pdid"]),
    };
    let spec = specs().get(&key).map_err(|e| format!("查不到它的规格: {e}"))?["spec"].take();
    let (mut events, mut props) = (vec![], vec![]);
    for s in spec["services"].as_array().into_iter().flatten() {
        let siid = s["iid"].as_i64().unwrap_or(0);
        let of = |iid: &Value| s["properties"].as_array().into_iter().flatten().find(|p| p["iid"] == *iid);
        // mesh devices send values only
        for e in s["events"].as_array().into_iter().flatten().filter(|_| g["type"] == "beacon") {
            let args: BTreeMap<String, String> = e["arguments"].as_array().into_iter().flatten()
                .filter_map(|a| Some((a.to_string(), fmt_prop(siid, of(a)?)))).collect();
            events.push(json!({"e": format!("{siid}.{}", e["iid"]), "name": short(e["type"].as_str().unwrap_or("")), "args": args}));
        }
        for p in g["properties"].as_array().into_iter().flatten().filter(|p| p["siid"] == siid) {
            props.extend(of(&p["piid"]).map(|p| fmt_prop(siid, p)));
        }
    }
    Ok(json!({"events": events, "properties": props}))
}

fn props(g: &Value) -> BTreeSet<(i64, i64)> {
    g["properties"].as_array().into_iter().flatten().filter_map(|p| Some((p["siid"].as_i64()?, p["piid"].as_i64()?))).collect()
}

/// `old`: for some time after its start the gateway names a sensor without what it measures; that is not forgotten.
pub fn build(gateway: &[Value], old: &Catalog) -> Catalog {
    let specs = specs();
    // did -> what the Mi Home account says
    let mut known: BTreeMap<String, Value> = serde_json::from_value(account()["devices"].take()).unwrap_or_default();
    let me = my_did();
    let room = known.remove(&me).and_then(|d| d["room"].as_str().map(str::to_string)).unwrap_or_default();
    let mut cat = Catalog { text: SELF_TEXT.into(), ..Default::default() };
    cat.devices.push(Device { did: SELF.into(), name: "音箱本机".into(), room: room.clone(), kind: "speaker".into(), route: Route::Local,
                              state: vec![(2, 1, "volume".into())], props: BTreeSet::new() });
    cat.room = room;

    let mut seen: BTreeMap<String, usize> = BTreeMap::new();
    for g in gateway {
        let did = g["did"].as_str().unwrap_or("").to_string();
        let account = known.remove(&did).unwrap_or_default();
        let key = match account["model"].as_str() {
            Some(m) => format!("spec/{m}"),
            None => format!("p/{}", g["pdid"]),
        };
        let product = specs.get(&key).unwrap_or_else(|e| {
            log!("[catalog] {key}: {e}");
            Value::Null
        });
        let mut name = [&account["name"], &product["name"], &g["name"]].iter()
            .filter_map(|n| n.as_str()).find(|n| !n.is_empty()).unwrap_or("未知设备").to_string();
        let n = seen.entry(name.clone()).or_default();
        *n += 1;
        if *n > 1 {
            name = format!("{name}{n}号");
        }
        let mut only = props(g);
        only.extend(old.devices.iter().filter(|d| d.did == did).flat_map(|d| &d.props));
        let body = if product.is_null() { describe_raw(&g["properties"]) } else { describe(&product["spec"], Some(&only)) };
        let mut ahead = state(&product["spec"], Some(&only));
        if g["type"] == "mesh" {
            ahead.retain(|(_, _, name)| !NOT_OVER_THE_AIR.contains(&name.as_str()));
        }
        cat.add(did, name, &account, short(product["spec"]["type"].as_str().unwrap_or("")), Route::Local, &body, ahead);
        cat.devices.last_mut().unwrap().props = only;
    }
    // without a model nothing is known but the name: a gateway device that has gone
    for (did, account) in known.into_iter().filter(|(_, d)| d["model"].is_string()) {
        let name = account["name"].as_str().unwrap_or("").to_string();
        if account["model"].as_str().is_some_and(|m| m.starts_with(crate::climate::MODEL)) {
            cat.add(did, name, &account, "air-conditioner", Route::Infrared, " | 红外，用 set_climate，其他功能用 remote 查", vec![]);
            continue;
        }
        let spec = specs.get(&format!("spec/{}", account["model"].as_str().unwrap_or(""))).unwrap_or_default()["spec"].take();
        cat.add(did, name, &account, short(spec["type"].as_str().unwrap_or("")), Route::Cloud, &describe(&spec, None), state(&spec, None));
    }
    cat
}

impl Catalog {
    fn add(&mut self, did: String, name: String, account: &Value, kind: &str, route: Route, body: &str, state: Vec<(i64, i64, String)>) {
        let room = account["room"].as_str().unwrap_or("").to_string();
        let flag = if SENSITIVE.contains(&kind) { " [写操作需用户口头确认]" } else { "" };
        self.text += &format!("\n- #{} {name} | 房间:{} | 类型:{}{flag}{body}", self.devices.len(),
                              if room.is_empty() { "未知" } else { &room }, if kind.is_empty() { "未知" } else { kind });
        self.devices.push(Device { did, name, room, kind: kind.into(), route, state, props: BTreeSet::new() });
    }

    pub fn load() -> Option<Catalog> {
        serde_json::from_str(&std::fs::read_to_string(home("catalog.json")).ok()?).ok()
    }

    pub fn save(&self) {
        if let Err(e) = crate::util::write_private(&home("catalog.json"), serde_json::to_string(self).unwrap().as_bytes()) {
            log!("[catalog] not saved: {e}");
        }
    }

    /// Does it show the devices the gateway has now, and all that they can do?
    pub fn matches(&self, gateway: &[Value]) -> bool {
        gateway.iter().all(|g| self.devices.iter().any(|d| g["did"] == d.did.as_str() && props(g).is_subset(&d.props)))
            && self.devices.iter().filter(|d| d.route == Route::Local && d.did != SELF).all(|d| gateway.iter().any(|g| g["did"] == d.did.as_str()))
    }
}

pub fn my_did() -> String {
    crate::bus::miot("local.status", Value::Null).ok().and_then(|s| s["did"].as_str().map(str::to_string)).unwrap_or_default()
}

/// {"home": where it is, "devices": {did: {"name","model","room"}}}, as last heard.
pub fn account() -> Value {
    std::fs::read_to_string(home("account.json")).ok().and_then(|s| serde_json::from_str(&s).ok()).unwrap_or_default()
}

/// Ask again: the account if somebody is signed in, else the speaker's own identity. Has anything changed?
pub fn sync_account(gateway: &[Value]) -> Result<bool, String> {
    let (old, me) = (account(), my_did());
    if me.is_empty() {
        return Err("the gateway is not ready".into()); // and nothing it does not answer for is gone
    }
    let mine = Cloud::load().and_then(|c| inventory(&c, &me));
    *crate::admin::ACCOUNT_ERROR.lock().unwrap() = mine.as_ref().err().filter(|_| home("micloud.json").exists()).and_then(|e| e.split('；').next()).unwrap_or_default().into(); // the rest is a hint for the model
    let new = match mine {
        Ok(v) => v,
        Err(e) => {
            if home("micloud.json").exists() {
                log!("[catalog] Mi Home: {e}");
            }
            let mut known = old.clone();
            let mut dids: BTreeSet<String> = gateway.iter().filter_map(|g| g["did"].as_str().map(str::to_string)).collect();
            dids.insert(me);
            dids.extend(known["devices"].as_object().into_iter().flat_map(|d| d.keys().cloned()));
            let mut places = vec![];
            for some in dids.into_iter().collect::<Vec<_>>().chunks(50) {
                let r = crate::bus::miot("local.places", json!({"dids": some}))?;
                places.extend(r.as_array().cloned().unwrap_or_default());
            }
            locate(&mut known, &places);
            known
        }
    };
    if new == old {
        return Ok(false);
    }
    crate::util::write_private(&home("account.json"), new.to_string().as_bytes()).map_err(|e| e.to_string())?;
    Ok(true)
}

/// Put the speaker's answers into what is known. What the home does not know any more is gone.
fn locate(account: &mut Value, places: &[Value]) {
    if !account["devices"].is_object() {
        *account = json!({"home": account["home"], "devices": {}});
    }
    let devices = account["devices"].as_object_mut().unwrap();
    devices.retain(|did, _| places.iter().any(|p| p["did"] == did.as_str()));
    for p in places {
        let Some(did) = p["did"].as_str() else { continue };
        let d = devices.entry(did).or_insert_with(|| json!({}));
        d["name"] = p["name"].clone();
        d["room"] = p["room"].clone();
    }
}

fn inventory(cloud: &Cloud, me: &str) -> Result<Value, String> {
    let homes = cloud.call("/v2/homeroom/gethome", &json!({"fg": true, "fetch_share": true, "fetch_share_dev": true, "limit": 300, "app_ver": 7}))?;
    let list = cloud.call("/home/device_list", &json!({"getVirtualModel": true, "getHuamiDevices": 1, "get_split_device": false, "support_smart_home": true}))?;
    Ok(digest(&homes, &list, me))
}

/// What we need of the account's homes and device list.
fn digest(homes: &Value, list: &Value, me: &str) -> Value {
    let empty = vec![];
    let homes = homes["homelist"].as_array().unwrap_or(&empty);
    let has = |v: &Value, did: &str| v["dids"].as_array().is_some_and(|a| a.iter().any(|d| d == did));
    let rooms = |h: &Value| h["roomlist"].as_array().cloned().unwrap_or_default();
    let mine = homes.iter().find(|h| has(h, me) || rooms(h).iter().any(|r| has(r, me)))
        .or(if homes.len() == 1 { homes.first() } else { None });
    let place = mine.filter(|h| h["latitude"].as_f64().is_some_and(|x| x != 0.0))
        .map(|h| json!({"latitude": h["latitude"], "longitude": h["longitude"], "city_id": h["city_id"], "address": h["address"]}));
    let devices: BTreeMap<&str, Value> = list["list"].as_array().into_iter().flatten().filter_map(|d| {
        let did = d["did"].as_str()?;
        let room = homes.iter().flat_map(rooms).find(|r| has(r, did)).map(|r| r["name"].clone());
        Some((did, json!({"name": d["name"], "model": d["model"], "room": room})))
    }).collect();
    json!({"home": place, "devices": devices})
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_account_tells_where_everything_is() {
        let homes = json!({"homelist": [
            {"latitude": 1.0, "longitude": 1.0, "roomlist": [{"name": "店", "dids": ["9"]}]},
            {"latitude": 31.2, "longitude": 121.4, "city_id": 7, "address": "上海", "roomlist": [
                {"name": "书房", "dids": ["1", "ir.1"]}, {"name": "卧室", "dids": ["2", "ir.2", "ir.3", "ir.4"]}]}]});
        let ac = |did: &str| json!({"did": did, "name": "空调", "model": "miir.aircondition.ir02"});
        let list = json!({"list": [{"did": "1", "name": "音箱", "model": "xiaomi.wifispeaker.lx06"}, ac("ir.1"), ac("ir.2")]});
        let mut a = digest(&homes, &list, "1");
        assert_eq!((&a["home"]["city_id"], &a["devices"]["1"]["room"]), (&json!(7), &json!("书房")));
        // by the speaker's own identity: renamed, moved, gone, and one the login did not list
        let places = [json!({"did": "1", "name": "音箱", "room": "客厅"}), json!({"did": "ir.2", "name": "大空调", "room": "卧室"}),
                      json!({"did": "blt.1", "name": "灯", "room": "客厅"})];
        locate(&mut a, &places);
        assert_eq!(a["devices"], json!({"1": {"name": "音箱", "model": "xiaomi.wifispeaker.lx06", "room": "客厅"},
                                        "ir.2": {"name": "大空调", "model": "miir.aircondition.ir02", "room": "卧室"},
                                        "blt.1": {"name": "灯", "room": "客厅"}}));
        assert_eq!(a["home"]["city_id"], 7);
        let mut none = Value::Null;
        locate(&mut none, &places[..1]);
        assert_eq!(none["devices"]["1"]["room"], "客厅");
    }

    #[test]
    fn a_sensor_the_gateway_knows_little_of_yet() {
        let _home = crate::util::test_home();
        let spec = json!({"model": "x", "name": "温湿度计", "spec": {"type": "urn:miot-spec-v2:device:temperature-humidity-sensor:1", "services": [
            {"iid": 2, "type": "urn:miot-spec-v2:service:temperature-humidity-sensor:1", "properties": [
                {"iid": 1002, "type": "urn:miot-spec-v2:property:relative-humidity:1", "format": "uint8", "access": ["read", "notify"]}]}]}});
        std::fs::create_dir_all(home("spec")).unwrap();
        std::fs::write(home("spec/p-9.json"), spec.to_string()).unwrap();
        let g = |props: Value| [json!({"did": "blt.1", "pdid": 9, "type": "beacon", "properties": props})];
        let (early, late) = (g(json!([])), g(json!([{"siid": 2, "piid": 1002, "format": "integer"}])));
        let first = build(&early, &Catalog::default());
        assert!(first.matches(&early) && !first.matches(&late) && !first.text.contains("2.1002"));
        let c = build(&late, &first);
        assert!(c.matches(&late) && c.matches(&early) && c.text.contains("2.1002 relative-humidity"), "{}", c.text);
        assert_eq!(c.devices[1].state, [(2, 1002, "relative-humidity".to_string())]);
        assert!(build(&early, &c).text.contains("2.1002"), "after a restart of the gateway");
    }

    #[test]
    fn describes_what_the_gateway_translates() {
        let spec = json!({"services": [
            {"iid": 1, "type": "urn:miot-spec-v2:service:device-information:1", "properties": []},
            {"iid": 2, "type": "urn:miot-spec-v2:service:light:1", "properties": [
                {"iid": 1, "type": "urn:miot-spec-v2:property:on:1", "format": "bool", "access": ["read", "write", "notify"]},
                {"iid": 2, "type": "urn:miot-spec-v2:property:brightness:1", "format": "uint8", "access": ["read", "write"],
                 "unit": "percentage", "value-range": [1, 100, 1]}],
             "actions": [{"iid": 1, "type": "urn:miot-spec-v2:action:toggle:1", "in": []}]}]});
        assert_eq!(describe(&spec, None),
                   "\n    light: 2.1 on (bool,rwn); 2.2 brightness (uint8,rw) [1..100 step 1] percentage; 动作2.1 toggle(in:[])");
        assert_eq!(describe(&spec, Some(&BTreeSet::from([(2, 1)]))), "\n    light: 2.1 on (bool,rwn)");
        assert_eq!(state(&spec, None), [(2, 1, "on".to_string()), (2, 2, "brightness".to_string())]);
    }
}
