//! The infrared remotes and their codes. A setting whose code is here is sent from here, network or not: Xiaomi has no
//! part in it and is not told. Only without the code the cloud sends it. `gather` fetches all codes that are missing
//! in the background: lx06-ir holds them back by name, so nothing is sent, and what the user does is not touched.
//! HOME/ir.json: the remotes; HOME/ir-<code set>.json: what it can do, and its codes.
use crate::cloud::Cloud;
use crate::config::home;
use crate::{bus, climate, log};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::{BTreeMap, HashMap};
use std::sync::{mpsc, Arc, Mutex};
use std::time::{Duration, Instant};

/// what the cloud said about a remote is good for this long
const FRESH: Duration = Duration::from_secs(20);
/// how long the cloud may keep the user waiting when we can do without it
const PATIENCE: Duration = Duration::from_secs(1);
/// between two codes gathered
const PACE: Duration = Duration::from_millis(500);

#[derive(Serialize, Deserialize, Clone, PartialEq, Default)]
struct Remote {
    /// the code set
    set: i64,
    /// how it was set last, from here or elsewhere, as the cloud's `ac_state`
    state: Value,
    /// the `ac_state` the cloud gave last: when it changes, somebody used the app or Xiaomi
    #[serde(default)]
    cloud: Value,
    /// it is this speaker that sends for it
    #[serde(default)]
    here: bool,
}

#[derive(Serialize, Deserialize, Clone)]
struct Code {
    code: String,
    freq: i64,
}

#[derive(Serialize, Deserialize, Default)]
struct Set {
    /// the cloud's `functions`
    can: Value,
    /// by `ac_key`
    codes: BTreeMap<String, Code>,
}

#[derive(Default)]
struct Known {
    remotes: BTreeMap<String, Remote>,
    sets: BTreeMap<i64, Set>,
    /// when the cloud was last heard about a remote
    heard: HashMap<String, Instant>,
}

#[derive(Default)]
pub struct Infrared {
    known: Mutex<Known>,
}

fn read<T: serde::de::DeserializeOwned + Default>(file: &str) -> T {
    std::fs::read_to_string(home(file)).ok().and_then(|s| serde_json::from_str(&s).ok()).unwrap_or_default()
}

fn write(file: &str, v: &impl Serialize) {
    if let Err(e) = crate::util::write_private(&home(file), serde_json::to_string(v).unwrap().as_bytes()) {
        log!("[ir] {file} not saved: {e}");
    }
}

fn file(set: i64) -> String {
    format!("ir-{set}.json")
}

impl Known {
    fn update(&mut self, did: &str, change: impl FnOnce(&mut Remote)) {
        let old = self.remotes.get(did).cloned();
        let r = self.remotes.entry(did.into()).or_default();
        change(r);
        if old.as_ref() != Some(r) {
            write("ir.json", &self.remotes);
        }
    }
}

impl Infrared {
    pub fn load() -> Arc<Infrared> {
        let remotes: BTreeMap<String, Remote> = read("ir.json");
        let sets = remotes.values().map(|r| (r.set, read(&file(r.set)))).collect();
        Arc::new(Infrared { known: Mutex::new(Known { remotes, sets, heard: HashMap::new() }) })
    }

    /// Ask the cloud how a remote is set, and once what its code set can do.
    fn ask(&self, cloud: &Cloud, did: &str) -> Result<(), String> {
        let mut info = cloud.call("/v2/irdevice/controller/info", &json!({"did": did}))?;
        let set = info["controller_id"].as_i64().ok_or("云端没有这个遥控器的码库")?;
        if self.known.lock().unwrap().sets.get(&set).is_none_or(|s| s.can.is_null()) {
            let can = cloud.call("/v2/ircode/controller/functions", &json!({"controller_id": set}))?;
            let mut k = self.known.lock().unwrap();
            let s = k.sets.entry(set).or_insert_with(|| read(&file(set)));
            s.can = can;
            write(&file(set), s);
        }
        let mut k = self.known.lock().unwrap();
        k.update(did, |r| {
            let said = info["ac_state"].take();
            if r.set != set || r.cloud != said {
                (r.set, r.state, r.cloud) = (set, said.clone(), said);
            }
        });
        k.heard.insert(did.into(), Instant::now());
        Ok(())
    }

    /// How a remote is set, for whoever has a moment: what was done elsewhere is noticed here.
    pub fn look(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str) -> Result<Value, String> {
        self.refresh(cloud, did).map(|r| r.state)
    }

    /// How a remote is set, for whoever is in a hurry.
    pub fn state(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str) -> Result<Value, String> {
        self.remote(cloud, did).map(|r| r.state)
    }

    fn remote(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str) -> Result<Remote, String> {
        let known = self.known.lock().unwrap().remotes.get(did).filter(|r| r.here && r.set != 0).cloned();
        known.map_or_else(|| self.refresh(cloud, did), Ok)
    }

    fn refresh(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str) -> Result<Remote, String> {
        let known = || self.known.lock().unwrap().remotes.get(did).filter(|r| r.set != 0).cloned();
        if self.known.lock().unwrap().heard.get(did).is_some_and(|t| t.elapsed() < FRESH) {
            return known().ok_or_else(|| "没有这个遥控器".into());
        }
        let Some(cloud) = cloud.cloned() else { return known().ok_or_else(|| "没有米家账号凭据，无法控制这个设备".into()) };
        let (tx, rx) = mpsc::channel();
        let (me, id) = (self.clone(), did.to_string());
        std::thread::spawn(move || tx.send(me.ask(&cloud, &id)));
        let old = known();
        match rx.recv_timeout(if old.is_some() { PATIENCE } else { Duration::from_secs(20) }) {
            Ok(Ok(())) => known().ok_or_else(|| "没有这个遥控器".into()),
            Ok(Err(e)) => old.ok_or(e),
            Err(_) => old.ok_or_else(|| "米家没有回应".into()),
        }
    }

    /// Set an air conditioner. Nobody hears back from it: `ok` is that the code was sent, or that the cloud has it sent.
    pub fn climate(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str, a: &Value) -> Result<Value, String> {
        let r = self.remote(cloud, did)?;
        let key = climate::key(&r.state, &self.known.lock().unwrap().sets.get(&r.set).ok_or("没有它的码库")?.can, a)?;
        self.set(cloud, did, r, key)
    }

    /// What a remote can do, all of it: whatever the tools made for a kind of device leave out.
    pub fn list(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str, air: bool) -> Result<Value, String> {
        let keys = Self::keys(cloud, did);
        if !air {
            return Ok(json!({"keys": keys?}));
        }
        let r = self.remote(cloud, did)?;
        let can = self.known.lock().unwrap().sets.get(&r.set).ok_or("没有它的码库")?.can.clone();
        Ok(json!({"now": climate::now(&r.state), "off": r.state["power_off"] == 1, "can": can, "name": climate::HELP, "keys": keys.unwrap_or_default()}))
    }

    /// The single buttons Mi Home has for a remote: key_id and name.
    fn keys(cloud: Option<&Arc<Cloud>>, did: &str) -> Result<Vec<Value>, String> {
        let r = cloud.ok_or("没有米家账号凭据，查不到它的按键")?.call("/v2/irdevice/controller/keys", &json!({"did": did}))?;
        Ok(r["keys"].as_array().into_iter().flatten().map(|k| {
            json!({"id": k["key_id"].as_i64().or(k["id"].as_i64()), "name": k["display_name"].as_str().or(k["name"].as_str())})
        }).collect())
    }

    /// Press any one of them.
    pub fn press(self: &Arc<Self>, cloud: Option<&Arc<Cloud>>, did: &str, air: bool, key: &str) -> Result<Value, String> {
        if air {
            let r = self.remote(cloud, did)?;
            let can = self.known.lock().unwrap().sets.get(&r.set).ok_or("没有它的码库")?.can.clone();
            if key == "P0" || climate::keys(&can, &r.state).iter().any(|k| k == key) {
                return self.set(cloud, did, r, key.into());
            }
        }
        let id = Self::keys(cloud, did)?.iter().find(|k| k["name"] == key || k["id"].to_string() == key).and_then(|k| k["id"].as_i64())
            .ok_or("这个遥控器没有这个键，先用 list 查")?;
        let cloud = cloud.ok_or("没有米家账号凭据")?;
        let set = cloud.call("/v2/irdevice/controller/info", &json!({"did": did}))?["controller_id"].take();
        cloud.call("/v2/irdevice/controller/key/click", &json!({"did": did, "controller_id": set, "key_id": id}))?;
        Ok(json!({"ok": true}))
    }

    fn set(&self, cloud: Option<&Arc<Cloud>>, did: &str, r: Remote, key: String) -> Result<Value, String> {
        let code = self.known.lock().unwrap().sets.get(&r.set).and_then(|s| s.codes.get(&key)).filter(|_| r.here).cloned();
        let here = code.is_some();
        if let Some(c) = code {
            bus::miot("miIO.ir_play", json!({"code": c.code, "freq": c.freq}))?;
        } else {
            let cloud = cloud.ok_or("没有米家账号凭据，这个设定的红外码也还没存下")?;
            cloud.call("/v2/irdevice/controller/key/click", &json!({"did": did, "controller_id": r.set, "ac_key": key}))?;
        }
        self.known.lock().unwrap().update(did, |r| {
            r.state = climate::after(&r.state, &key);
            if !here {
                r.cloud = r.state.clone();
            }
        });
        Ok(json!({"ok": true, "sent": key, "from": if here { "here" } else { "cloud" }}))
    }

    /// One code, by asking the cloud to have this speaker send it. Nothing is sent: it is held.
    fn fetch(cloud: &Cloud, me: &str, set: i64, key: &str) -> Result<Code, String> {
        let bus = |e: std::io::Error| format!("设备服务: {e}");
        let c = bus::Conn::open("miot").map_err(bus)?;
        c.send(&json!({"id": 1, "method": "local.subscribe", "params": {"events": ["local.ir"]}})).map_err(bus)?;
        // long: one that comes very late must not switch anything on
        bus::miot("miIO.ir_hold", json!({"ac_key": key, "ms": 600_000}))?;
        cloud.call("/v2/irdevice/send_key", &json!({"did": me, "controller_id": set, "ac_key": key}))?;
        let end = Instant::now() + Duration::from_secs(5);
        loop {
            let m = c.recv(Some(end)).map_err(|_| "没有收到码")?;
            let p = &m["params"]["params"];
            let p = if p.is_object() { p } else { &m["params"] };
            if p["ac_key"] == key && p["held"] == true {
                let code = p["code"].as_str().ok_or("空的码")?.to_string();
                return Ok(Code { code, freq: p["freq"].as_i64().unwrap_or(38000) });
            }
        }
    }

    /// Fetch the codes that are missing for the remotes this speaker sends for: how many came, how many are still missing.
    pub fn gather(&self) -> Result<(usize, usize), String> {
        let cloud = Cloud::load()?;
        let me = crate::catalog::my_did();
        if me.is_empty() {
            return Err("the gateway is not ready".into());
        }
        let list = cloud.call("/v2/irdevice/controllers", &json!({"parent_id": me}))?;
        let mine: Vec<&str> = list["controllers"].as_array().into_iter().flatten()
            .filter(|c| c["model"].as_str().is_some_and(|m| m.starts_with(climate::MODEL))).filter_map(|c| c["did"].as_str()).collect();
        {
            let mut k = self.known.lock().unwrap();
            for did in k.remotes.keys().cloned().collect::<Vec<_>>() {
                let here = mine.contains(&did.as_str());
                k.update(&did, |r| r.here = here);
            }
        }
        let (mut n, mut left) = (0, 0);
        for did in mine {
            self.ask(&cloud, did)?;
            let (set, missing) = {
                let mut k = self.known.lock().unwrap();
                k.update(did, |r| r.here = true);
                let r = &k.remotes[did];
                let s = &k.sets[&r.set];
                (r.set, climate::keys(&s.can, &r.state).into_iter().filter(|key| !s.codes.contains_key(key)).collect::<Vec<_>>())
            };
            let (total, mut failed) = (missing.len(), 0);
            for (i, key) in missing.into_iter().enumerate() {
                let r = Self::fetch(&cloud, &me, set, &key);
                let mut k = self.known.lock().unwrap();
                let s = k.sets.get_mut(&set).unwrap();
                let error = match r {
                    Ok(c) => {
                        s.codes.insert(key, c);
                        (n, failed) = (n + 1, 0);
                        None
                    }
                    Err(e) => {
                        (left, failed) = (left + 1, failed + 1);
                        Some(e).filter(|_| failed == 3)
                    }
                };
                // not every time: it is flash
                if error.is_some() || i % 100 == 99 || i + 1 == total {
                    write(&file(set), s);
                }
                drop(k);
                if let Some(e) = error {
                    return Err(format!("{n} new, then {e}"));
                }
                std::thread::sleep(PACE);
            }
        }
        Ok((n, left))
    }
}

/// Fetch the missing codes now, for whoever does not want to wait: the running agent does it if there is one, since
/// two would overwrite each other's files. What to tell the user.
pub fn now() -> Result<String, String> {
    match lock()? {
        Some(_lock) => Infrared::load().gather().map(|(new, missing)| format!("{new} new, {missing} missing")),
        None => {
            let sets: BTreeMap<String, Remote> = read("ir.json");
            let have: usize = sets.values().map(|r| r.set).collect::<std::collections::BTreeSet<_>>().into_iter()
                .map(|s| read::<Set>(&file(s)).codes.len()).sum();
            crate::util::write_private(&home(NOW), b"").map_err(|e| e.to_string())?;
            Ok(format!("the running agent fetches them now, {have} are saved; its progress is in the log"))
        }
    }
}

/// exists when somebody wants the codes now
const NOW: &str = "ir.now";

/// On the directory, held by the one process that fetches codes; None: another one has it.
fn lock() -> Result<Option<std::fs::File>, String> {
    let f = std::fs::File::open(home("")).map_err(|e| e.to_string())?;
    match f.try_lock() {
        Ok(()) => Ok(Some(f)),
        Err(std::fs::TryLockError::WouldBlock) => Ok(None),
        Err(std::fs::TryLockError::Error(e)) => Err(e.to_string()),
    }
}

/// Fetch codes until none is missing, then look now and then whether there is a new remote.
pub fn watch(ir: Arc<Infrared>) {
    const LONG: u64 = 1800;
    let (mut error, mut wait) = (String::new(), 30);
    let _lock = loop {
        match lock() {
            Ok(Some(f)) => break f,
            _ => std::thread::sleep(Duration::from_secs(5)),
        }
    };
    loop {
        let end = Instant::now() + Duration::from_secs(wait);
        while Instant::now() < end && std::fs::remove_file(home(NOW)).is_err() {
            std::thread::sleep(Duration::from_secs(1));
        }
        if !home("micloud.json").exists() {
            wait = 60;
            continue;
        }
        let r = ir.gather();
        wait = match &r {
            Ok((_, 0)) => LONG,
            Ok((n, _)) if *n > 0 => 30,
            _ => (wait * 2).min(LONG),
        };
        match r {
            Ok((0, _)) => error.clear(),
            Ok((n, left)) => log!("[ir] {n} new codes, {left} missing"),
            Err(e) if e != error => {
                log!("[ir] codes: {e}");
                error = e;
            }
            Err(_) => {}
        }
    }
}
