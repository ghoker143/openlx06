//! Buttons of real remotes, learned by pointing them at the speaker: television, fan, whatever is infrared.
//! HOME/buttons.json: by the name the user gave. Sent from here, without Xiaomi.
use crate::config::home;
use crate::voice::Voice;
use crate::{bus, log};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::collections::BTreeMap;
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

const FILE: &str = "buttons.json";
const MAX: usize = 200;
/// how long the user has to press the button
const PATIENCE: Duration = Duration::from_secs(30);
const PAUSE: Duration = Duration::from_millis(300);

#[derive(Serialize, Deserialize, Clone)]
struct Code {
    code: String,
    freq: i64,
}

#[derive(Default)]
struct Known {
    codes: BTreeMap<String, Code>,
    /// the one being learned
    learning: Option<String>,
}

#[derive(Default)]
pub struct Buttons {
    known: Mutex<Known>,
}

impl Buttons {
    pub fn load() -> Arc<Buttons> {
        let codes = crate::util::load_json(&home(FILE));
        Arc::new(Buttons { known: Mutex::new(Known { codes, learning: None }) })
    }

    /// For the prompt.
    pub fn names(&self) -> String {
        let k = self.known.lock().unwrap();
        if k.codes.is_empty() { "（还没有）".into() } else { k.codes.keys().cloned().collect::<Vec<_>>().join("、") }
    }

    fn save(k: &Known) -> Result<(), String> {
        crate::util::write_private(&home(FILE), serde_json::to_string(&k.codes).unwrap().as_bytes()).map_err(|e| format!("没有存下：{e}"))
    }

    pub fn send(&self, name: &str, times: i64) -> Result<Value, String> {
        let c = self.known.lock().unwrap().codes.get(name).cloned().ok_or("没有学过这个按键，名字要与学过的一致")?;
        for i in 0..times.clamp(1, 10) {
            if i > 0 {
                std::thread::sleep(PAUSE);
            }
            bus::miot("miIO.ir_play", json!({"code": c.code, "freq": c.freq}))?;
        }
        Ok(json!({"ok": true}))
    }

    pub fn forget(&self, name: &str) -> Result<Value, String> {
        let mut k = self.known.lock().unwrap();
        k.codes.remove(name).ok_or("没有学过这个按键")?;
        Self::save(&k).map(|_| json!({"ok": true}))
    }

    /// Listen from now on; the user is told aloud how it went.
    pub fn learn(self: &Arc<Self>, name: &str) -> Result<Value, String> {
        let name = name.trim().to_string();
        if name.is_empty() || name.chars().count() > 20 {
            return Err("要给按键起个 20 字以内的名字，例如“电视开机”".into());
        }
        let mut k = self.known.lock().unwrap();
        if let Some(n) = &k.learning {
            return Err(format!("正在学“{n}”，等它结束"));
        }
        if k.codes.len() >= MAX && !k.codes.contains_key(&name) {
            return Err("学过的按键太多了，先删掉一些".into());
        }
        bus::miot("miIO.ir_learn", json!({"key": name}))?;
        k.learning = Some(name.clone());
        drop(k);
        let me = self.clone();
        std::thread::spawn(move || {
            let r = Self::wait(&name);
            let mut k = me.known.lock().unwrap();
            k.learning = None;
            let said = r.and_then(|code| {
                k.codes.insert(name.clone(), Code { code, freq: 38000 }); // the receiver does not tell the carrier
                Self::save(&k)
            });
            log!("[ir] button {name:?}: {said:?}");
            Voice::announce(match said {
                Ok(()) => format!("{name}学会了。"),
                Err(e) => format!("{name}没学会，{e}。"),
            });
        });
        Ok(json!({"ok": true, "listening_seconds": PATIENCE.as_secs()}))
    }

    fn wait(name: &str) -> Result<String, String> {
        let end = Instant::now() + PATIENCE;
        while Instant::now() < end {
            std::thread::sleep(PAUSE);
            let r = bus::miot("miIO.ir_read", json!({"key": name})).map_err(|e| {
                log!("[ir] {e}");
                "接收被打断了".to_string()
            })?;
            if let Some(code) = r["code"].as_str().filter(|c| !c.is_empty()) {
                return Ok(code.into());
            }
        }
        let _ = bus::miot("miIO.ir_learn_stop", json!({"key": name}));
        Err("没有收到遥控器的信号".into())
    }
}
