//! What the web page can do (package/lx06-admin, which only checks who is there and passes the requests on). A
//! connection per request on a Unix socket: one line of JSON, answered with one or, for a conversation, many. The
//! directory of the socket belongs to us and the group of lx06-admin.
//! No secret is ever given out: whether there is one is all the page learns.
use crate::brain::Web;
use crate::config::{self, home, Config};
use crate::mcp::Clients;
use crate::memory::Memory;
use crate::rules::{self, Shared};
use crate::voice::Voice;
use crate::{account, bus, log, music, talks, writer};
use serde_json::{json, Value};
use std::io::{BufRead, BufReader, Read, Write};
use std::os::unix::fs::PermissionsExt;
use std::os::unix::net::{UnixListener, UnixStream};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{self, Sender};
use std::sync::{Arc, Mutex};
use std::time::Duration;

const MAX_REQUEST: u64 = 64 * 1024;
const MAX_TEXT: usize = 8000;
/// what the settings of lx06-assistant begin with here
const SPEECH: &str = "speech.";

/// What the other threads have to do about it.
pub enum Task {
    Chat { talk: Option<String>, who: String, text: String, out: Sender<Value> },
    /// a conversation was deleted; empty: all
    Forget(String),
    Catalog(crate::catalog::Catalog),
}

pub struct Admin {
    pub conf: Config,
    pub clients: Arc<Clients>,
    pub rules: Shared,
    pub voice: Voice,
    pub web: Arc<Web>,
    /// to the brain of the web page
    pub chat: Mutex<Sender<Task>>,
    /// to that of the voice
    pub forget: Box<dyn Fn(String) + Send + Sync>,
    /// a conversation on the web page is being answered
    pub busy: Arc<AtomicBool>,
}

/// Did the Mi Home account answer the last time? Its error, or nothing.
pub static ACCOUNT_ERROR: Mutex<String> = Mutex::new(String::new());

pub fn start(a: Admin) {
    let path = std::env::var("LX06_ADMIN_SOCKET").unwrap_or_else(|_| "/run/lx06-admin/agent.sock".into());
    if !std::path::Path::new(&path).parent().is_some_and(|d| d.is_dir()) {
        return; // no web page on this system
    }
    let _ = std::fs::remove_file(&path);
    let l = match UnixListener::bind(&path).and_then(|l| std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o660)).map(|_| l)) {
        Ok(l) => l,
        Err(e) => return log!("[admin] {path}: {e}"),
    };
    let a = Arc::new(a);
    std::thread::spawn(move || {
        for s in l.incoming() {
            let Ok(s) = s else { std::thread::sleep(Duration::from_millis(100)); continue };
            let a = a.clone();
            std::thread::spawn(move || {
                let _ = a.client(s);
            });
        }
    });
}

impl Admin {
    fn client(&self, mut s: UnixStream) -> std::io::Result<()> {
        s.set_read_timeout(Some(Duration::from_secs(5)))?;
        s.set_write_timeout(Some(Duration::from_secs(20)))?;
        let mut line = String::new();
        BufReader::new((&s).take(MAX_REQUEST)).read_line(&mut line)?;
        let Ok(m) = serde_json::from_str::<Value>(&line) else { return writeln!(s, "{}", json!({"error": "The request makes no sense."})) };
        if m["op"] == "chat" {
            return self.chat(&m, &mut s);
        }
        let r = self.run(&m);
        let restart = matches!(&r, Ok(v) if v["restart"] == true);
        writeln!(s, "{}", r.unwrap_or_else(|e| json!({"error": e})))?;
        if restart {
            drop(s);
            self.restart();
        }
        Ok(())
    }

    /// lx06-supervise starts us again, with the new settings; scripts go on where they were.
    fn restart(&self) {
        log!("[admin] new settings, starting again");
        for _ in 0..600 {
            if self.voice.alive(0) && !self.busy.load(Ordering::SeqCst) {
                break;
            }
            std::thread::sleep(Duration::from_millis(100));
        }
        std::process::exit(0);
    }

    fn chat(&self, m: &Value, s: &mut UnixStream) -> std::io::Result<()> {
        let text = m["text"].as_str().unwrap_or("").trim().to_string();
        if text.is_empty() || text.len() > MAX_TEXT {
            return writeln!(s, "{}", json!({"error": "The message is empty or too long."}));
        }
        // the last answer may have ended a moment ago
        let free = || !self.busy.swap(true, Ordering::SeqCst);
        if !(0..10).any(|i| {
            std::thread::sleep(Duration::from_millis(if i > 0 { 50 } else { 0 }));
            free()
        }) {
            return writeln!(s, "{}", json!({"error": "The last message is still being worked on. Wait for it or stop it."}));
        }
        let (out, rx) = mpsc::channel();
        let task = Task::Chat { talk: m["talk"].as_str().map(str::to_string), who: m["who"].as_str().unwrap_or("").into(), text, out };
        if self.chat.lock().unwrap().send(task).is_err() {
            self.busy.store(false, Ordering::SeqCst);
            return writeln!(s, "{}", json!({"error": "Conversations are not running."}));
        }
        loop {
            match rx.recv_timeout(Duration::from_secs(10)) {
                Ok(v) => writeln!(s, "{v}")?,
                // so that nothing on the way believes the connection dead
                Err(mpsc::RecvTimeoutError::Timeout) => writeln!(s, "{}", json!({"wait": true}))?,
                Err(_) => return Ok(()),
            }
        }
    }

    fn run(&self, m: &Value) -> Result<Value, String> {
        let s = |k: &str| m[k].as_str().unwrap_or("");
        let id = || m["id"].as_u64().map(|n| n as u32).ok_or("The id is missing.");
        let ok = |_| json!({"ok": true});
        match s("op") {
            "status" => {
                let mut account = account::shown();
                account["error"] = json!(*ACCOUNT_ERROR.lock().unwrap());
                Ok(json!({
                    "version": env!("CARGO_PKG_VERSION"), "provider": self.conf.provider, "model": self.conf.model, "script_model": self.conf.writer().model,
                    "voice": self.voice.active(), "account": account, "music": self.conf.music.is_some(), "search": crate::search::shown(&self.conf),
                    "rules": self.rules.lock().unwrap().list().as_array().map_or(0, Vec::len),
                    "time": crate::util::local_stamp(), "clock": crate::util::now_secs() >= crate::util::CLOCK_SET, "busy": self.busy.load(Ordering::SeqCst),
                }))
            }
            "log" => Ok(json!({"lines": crate::util::recent()})),

            "config" => {
                let c = Config::load()?;
                let mut set = c.shown();
                // those of the voice service, while it is there
                for (k, v) in bus::assistant(json!({"op": "config"}), 3).unwrap_or_default()["set"].as_object().into_iter().flatten() {
                    set[format!("{SPEECH}{k}")] = v.clone();
                }
                Ok(json!({"set": set, "talk_days": talks::days()}))
            }
            "config.set" if m["set"].as_object().is_some_and(|s| s.keys().any(|k| k.starts_with(SPEECH))) => speech(&m["set"]),
            "config.set" => self.configure(&m["set"]),
            "voices" => Ok(json!({"voices": voices(s("address")).unwrap_or_default()})),
            "talk_days" => talks::set_days(m["days"].as_u64().and_then(|n| u32::try_from(n).ok()).ok_or("That is not a number of days.")?).map(ok),

            "account" => Ok(json!({"account": account::shown(), "error": *ACCOUNT_ERROR.lock().unwrap(), "login": account::web_login_state()})),
            "account.login" => account::web_login(),

            "memory" => Ok(Memory::load().all()),
            "memory.add" => Memory::load().remember(s("about"), s("text")),
            "memory.set" => Memory::load().correct(id()?, s("about"), s("text")),
            // a fact ("m3") or a phrase that has been learned
            "memory.remove" => Memory::load().forget(s("what")),

            "rules" => {
                let rules = self.rules.lock().unwrap();
                let mut all = rules.list();
                for r in all.as_array_mut().into_iter().flatten() {
                    r["history"] = rules.history(r["id"].as_u64().unwrap_or(0) as u32);
                }
                drop(rules);
                let names = crate::catalog::Catalog::load().unwrap_or_default().devices.into_iter().map(|d| (d.did, json!(if d.name.starts_with(&d.room) { d.name.clone() } else { format!("{}{}", d.room, d.name) }))).collect::<serde_json::Map<_, _>>();
                Ok(json!({"rules": all, "devices": names}))
            }
            "rule.trial" => std::fs::read_to_string(rules::trial(id()?)).ok().and_then(|t| serde_json::from_str(&t).ok()).ok_or_else(|| "No trial was kept for this one.".into()),
            "rule.off" => rules::put_aside(&self.rules, id()?, m["off"] == true).map(ok),
            "rule.remove" => self.rules.lock().unwrap().remove(id()?).map(ok),

            "talks" => Ok(json!({"talks": talks::list(), "days": talks::days()})),
            "talk" => talks::read(s("id")).map(|t| json!({"exchanges": t, "live": talks::live(s("id"))})),
            "talk.remove" => {
                talks::remove(s("id"))?;
                self.forget(s("id"));
                Ok(ok(()))
            }
            "talks.clear" => {
                talks::clear();
                self.forget("");
                Ok(ok(()))
            }
            "chat.stop" => {
                self.web.stop();
                Ok(ok(()))
            }

            "mcp" => Ok(json!({"clients": self.clients.shown(), "listen": self.conf.mcp.listen})),
            "mcp.add" => self.clients.add(s("name")).map(|t| json!({"token": t})),
            "mcp.revoke" => self.clients.revoke(s("name")).map(ok),
            x => Err(format!("There is no operation {x}.")),
        }
    }

    fn forget(&self, id: &str) {
        (self.forget)(id.into());
        let _ = self.chat.lock().unwrap().send(Task::Forget(id.into()));
    }

    /// Nothing is saved that does not work.
    fn configure(&self, set: &Value) -> Result<Value, String> {
        static ONE: Mutex<()> = Mutex::new(());
        let _one = ONE.lock().unwrap();
        let path = home("agent.toml");
        let old = std::fs::read_to_string(&path).map_err(|e| format!("agent.toml: {e}"))?;
        let (text, new) = config::change(&old, set)?;
        if text == old {
            return Ok(json!({"ok": true}));
        }
        let was = Config::load()?;
        let of = |c: &Config| (c.provider.clone(), c.model.clone(), c.base_url.clone(), c.api_key.clone(), c.effort.clone(), c.max_tokens);
        let ask = |what: &str, c: Config| writer::answer(&Config { timeout: c.timeout.max(60), ..c }, "只回答一个字：好").map_err(|e| format!("Not saved, {what} gave no proper answer: {e}"));
        let (talks, writes) = (of(&new) != of(&was), of(&new.writer()) != of(&was.writer()));
        // two at a time: thinking models take a while
        std::thread::scope(|t| {
            let w = t.spawn(|| if writes { ask("the script model", new.writer()) } else { Ok(String::new()) });
            let a = if talks { ask("the model", new.clone()) } else { Ok(String::new()) };
            a.and(w.join().unwrap_or_else(|_| Err("The check failed.".into())))
        })?;
        if let Some(m) = new.music.as_ref().filter(|m| was.music.as_ref().is_none_or(|w| (&w.url, &w.token) != (&m.url, &m.token))) {
            music::check(m).map_err(|e| format!("Not saved: {e}"))?;
        }
        // it may have been changed by hand meanwhile
        if std::fs::read_to_string(&path).ok().as_deref() != Some(&old) {
            return Err("agent.toml has just been changed elsewhere. Reload and try again.".into());
        }
        crate::util::write_private(&path, text.as_bytes()).map_err(|e| format!("Could not be written: {e}"))?;
        Ok(json!({"ok": true, "restart": true}))
    }
}

/// Settings of lx06-assistant, which keeps them itself. A new voice has to be heard before it is saved.
fn speech(set: &Value) -> Result<Value, String> {
    let set: serde_json::Map<String, Value> = set.as_object().into_iter().flatten().map(|(k, v)| {
        let k = k.strip_prefix(SPEECH).ok_or("These settings do not belong together.")?;
        Ok((k.to_string(), v.clone()))
    }).collect::<Result<_, String>>()?;
    if set.keys().any(|k| ["tts.", "wyoming.", "openai."].iter().any(|p| k.starts_with(p))) {
        let say = json!({"op": "say", "text": "好的，以后我就用这个声音说话。", "with": set});
        let mut r = bus::assistant(say.clone(), 60);
        for _ in 0..15 {
            if !r.as_ref().is_err_and(|e| e == "busy") {
                break;
            }
            std::thread::sleep(Duration::from_secs(1));
            r = bus::assistant(say.clone(), 60);
        }
        r.map_err(|e| match e.as_str() {
            "busy" => "Not saved: the speaker is busy, so the voice could not be tried. Try again in a moment.".into(),
            "failed" => "Not saved: no sound came from this voice. Are the address, the key, the model and the voice right?".into(),
            _ => format!("Not saved: {e}"),
        })?;
    }
    bus::assistant(json!({"op": "config.set", "set": set}), 5).map_err(|e| format!("Not saved: {e}"))?;
    log!("[admin] new settings for the voice service");
    // it starts again
    std::thread::sleep(Duration::from_secs(1));
    if (0..30).any(|_| {
        std::thread::sleep(Duration::from_millis(500));
        bus::assistant(json!({"op": "config"}), 2).is_ok()
    }) {
        Ok(json!({"ok": true}))
    } else {
        Err("Saved, but the voice service has not come back yet. Its log is in /var/log/messages.".into())
    }
}

/// The voices of a Wyoming server (tcp://host:port), as it describes them.
fn voices(address: &str) -> Option<Vec<String>> {
    let at = address.trim().trim_start_matches("tcp://");
    let to = std::net::ToSocketAddrs::to_socket_addrs(at).ok()?.next()?;
    let mut s = std::net::TcpStream::connect_timeout(&to, Duration::from_secs(1)).ok()?;
    s.set_read_timeout(Some(Duration::from_secs(2))).ok()?;
    s.write_all(b"{\"type\":\"describe\"}\n").ok()?;
    let mut s = BufReader::new(s.take(4 << 20));
    let mut line = String::new();
    s.read_line(&mut line).ok()?;
    let mut m: Value = serde_json::from_str(&line).ok()?;
    if let Some(n) = m["data_length"].as_u64().filter(|n| *n > 0) {
        let mut data = vec![];
        (&mut s).take(n).read_to_end(&mut data).ok()?;
        m["data"] = serde_json::from_slice(&data).ok()?;
    }
    let mut all: Vec<String> = m["data"]["tts"].as_array()?.iter().flat_map(|t| t["voices"].as_array().into_iter().flatten())
        .filter_map(|v| v["name"].as_str().map(str::to_string)).collect();
    // those that speak Chinese first
    all.sort_by_key(|n| !n.to_lowercase().starts_with("zh"));
    all.truncate(500);
    Some(all)
}
