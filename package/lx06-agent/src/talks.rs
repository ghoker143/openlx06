//! What was said and done, for the web page: one file per conversation in HOME/talks, one line per exchange. The model
//! of the voice never sees any of it again. Kept for as many days as the user wants (HOME/settings.json), 0: not at all.
use crate::config::home;
use crate::log;
use crate::util::{load_json, now_secs, CLOCK_SET};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::io::Write;
use std::os::unix::fs::OpenOptionsExt;
use std::path::PathBuf;
use std::sync::Mutex;
use std::time::{Duration, UNIX_EPOCH};

/// all conversations together; /data has little room
const MAX_BYTES: u64 = 2 * 1024 * 1024;
/// one conversation; what is said after that is not kept
const MAX_TALK: u64 = 256 * 1024;
pub const MAX_DAYS: u32 = 365;

#[derive(Serialize, Deserialize)]
struct Settings {
    talk_days: u32,
}

impl Default for Settings {
    fn default() -> Settings {
        Settings { talk_days: 7 }
    }
}

/// One thing at a time with the files; the voice's conversation and when it was last heard of.
static LIVE: Mutex<(String, i64)> = Mutex::new((String::new(), 0));

fn dir() -> PathBuf {
    home("talks")
}

fn file(id: &str) -> Result<PathBuf, String> {
    let ok = !id.is_empty() && id.len() < 40 && id.bytes().all(|b| b.is_ascii_hexdigit() || b == b'-');
    if ok { Ok(dir().join(format!("{id}.jsonl"))) } else { Err("There is no such conversation.".into()) }
}

pub fn days() -> u32 {
    load_json::<Settings>(&home("settings.json")).talk_days
}

pub fn set_days(n: u32) -> Result<(), String> {
    if n > MAX_DAYS {
        return Err(format!("At most {MAX_DAYS} days."));
    }
    crate::util::write_private(&home("settings.json"), json!(Settings { talk_days: n }).to_string().as_bytes()).map_err(|e| format!("Could not be written: {e}"))?;
    purge(now_secs());
    Ok(())
}

pub fn new_id() -> String {
    format!("{}-{}", now_secs(), crate::util::random_bytes(4).iter().map(|b| format!("{b:02x}")).collect::<String>())
}

/// Add an exchange. `from` is "voice" or "web".
pub fn add(id: &str, from: &str, exchange: Value) {
    let mut live = LIVE.lock().unwrap();
    if from == "voice" {
        *live = (id.into(), now_secs());
    }
    if days() == 0 {
        return;
    }
    let write = || -> Result<(), String> {
        let p = file(id)?;
        std::fs::create_dir_all(dir()).map_err(|e| e.to_string())?;
        if std::fs::metadata(&p).is_ok_and(|m| m.len() > MAX_TALK) {
            return Ok(());
        }
        let mut x = exchange;
        x["at"] = json!(now_secs());
        x["from"] = json!(from);
        // the line before may have been cut off with the power
        std::fs::OpenOptions::new().append(true).create(true).mode(0o600).open(p)
            .and_then(|mut f| f.write_all(format!("\n{x}").as_bytes())).map_err(|e| e.to_string())
    };
    if let Err(e) = write() {
        log!("[talks] not saved: {e}");
    }
}

pub fn read(id: &str) -> Result<Vec<Value>, String> {
    let s = std::fs::read(file(id)?).map_err(|_| "This conversation is gone.")?;
    Ok(String::from_utf8_lossy(&s).lines().filter_map(|l| serde_json::from_str(l).ok()).collect())
}

/// Is the user in the middle of it, at the speaker?
pub fn live(id: &str) -> bool {
    let l = LIVE.lock().unwrap();
    l.0 == id && now_secs() - l.1 < 300
}

/// (id, when it was last added to, bytes), the newest first
fn all() -> Vec<(String, i64, u64)> {
    let mut v: Vec<_> = std::fs::read_dir(dir()).into_iter().flatten().flatten().filter_map(|f| {
        let id = f.file_name().to_str()?.strip_suffix(".jsonl")?.to_string();
        let m = f.metadata().ok()?;
        Some((id, m.modified().ok()?.duration_since(UNIX_EPOCH).ok()?.as_secs() as i64, m.len()))
    }).collect();
    v.sort_by_key(|x| std::cmp::Reverse(x.1));
    v
}

pub fn list() -> Value {
    all().into_iter().filter_map(|(id, at, _)| {
        let lines = read(&id).ok()?;
        let first = lines.first()?;
        let title: String = first["text"].as_str().unwrap_or("").chars().take(40).collect();
        Some(json!({"id": id, "at": at, "title": title, "who": first["who"], "from": first["from"], "count": lines.len(), "live": live(&id)}))
    }).collect()
}

pub fn remove(id: &str) -> Result<(), String> {
    let mut live = LIVE.lock().unwrap();
    if live.0 == id {
        live.0.clear();
    }
    std::fs::remove_file(file(id)?).map_err(|_| "This conversation is gone.".into())
}

pub fn clear() {
    let _guard = LIVE.lock().unwrap();
    for (id, ..) in all() {
        let _ = file(&id).map(std::fs::remove_file);
    }
}

/// What is too old goes, and the oldest when there is too much.
pub fn purge(now: i64) {
    if now < CLOCK_SET {
        return;
    }
    let _guard = LIVE.lock().unwrap();
    let (oldest, mut bytes) = (now - days() as i64 * 86400, 0);
    for (id, at, size) in all() {
        let Ok(p) = file(&id) else { continue };
        if at < CLOCK_SET && days() > 0 {
            // from before the clock was set: today, as far as anyone knows
            let _ = std::fs::File::options().append(true).open(&p).and_then(|f| f.set_modified(UNIX_EPOCH + Duration::from_secs(now as u64)));
            continue;
        }
        bytes += size;
        if at <= oldest || bytes > MAX_BYTES {
            let _ = std::fs::remove_file(p);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn kept_for_a_while() {
        let _home = crate::util::test_home();
        assert_eq!(days(), 7);
        let (a, b) = (new_id(), new_id());
        add(&a, "voice", json!({"text": "开灯", "reply": "好"}));
        std::fs::OpenOptions::new().append(true).open(file(&a).unwrap()).unwrap().write_all(b"\n{\"te").unwrap();
        add(&a, "voice", json!({"text": "关灯", "reply": "好"}));
        add(&b, "web", json!({"text": "你好", "reply": "好"}));
        assert_eq!(read(&a).unwrap().iter().map(|x| x["text"].as_str().unwrap()).collect::<Vec<_>>(), ["开灯", "关灯"]);
        assert!(live(&a) && !live(&b));
        assert_eq!(list().as_array().unwrap().len(), 2);
        let now = now_secs();
        purge(now + 6 * 86400);
        assert!(read(&a).is_ok());
        purge(now + 8 * 86400);
        assert!(read(&a).is_err() && read(&b).is_err());
        add(&a, "voice", json!({"text": "x"}));
        set_days(0).unwrap();
        assert!(read(&a).is_err(), "switched off: nothing stays");
        add(&a, "voice", json!({"text": "x"}));
        assert!(read(&a).is_err());
        for id in ["", "../memory", "a/b"] {
            assert!(read(id).is_err() && remove(id).is_err());
        }
    }
}
