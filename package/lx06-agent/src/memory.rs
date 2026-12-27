//! Long-term memory, one small JSON file on flash (HOME/memory.json):
//!   skills - procedural memory: an *action* (the model's verified tool calls + spoken reply) with every
//!            phrasing that has meant it ("开灯", "开个灯", "把灯打开" -> one skill). A phrasing is replayed
//!            without the model. Learned only from the model's own one-round verified writes.
//!   facts  - semantic memory written by the model (remember/forget tools): preferences, family members,
//!            device nicknames. Rendered into the system prompt, optionally tied to a speaker.
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use std::time::SystemTime;

/// The web page changes the file too: whoever does so reads it first, and nobody comes in between.
static FILE: std::sync::Mutex<()> = std::sync::Mutex::new(());

const MAX_SKILLS: usize = 200;
const MAX_FACTS: usize = 100;
const MAX_FACT_CHARS: usize = 120;

#[derive(Serialize, Deserialize, Clone)]
pub struct Skill {
    /// (tool name, arguments) as the model called them
    pub calls: Vec<(String, Value)>,
    pub reply: String,
    /// canonical phrasings (see `canon`)
    pub phrases: Vec<String>,
    /// Some(speaker) when the phrasing is first-person ("开我房间的灯"): only that speaker triggers it
    #[serde(default)]
    pub scope: Option<String>,
    pub learned: i64,
}

#[derive(Serialize, Deserialize, Clone)]
pub struct Fact {
    pub id: u32,
    /// "家庭" or a speaker's name
    pub about: String,
    pub text: String,
    pub at: i64,
}

#[derive(Serialize, Deserialize, Default)]
struct Store {
    #[serde(default)]
    skills: Vec<Skill>,
    #[serde(default)]
    facts: Vec<Fact>,
}

#[derive(Default)]
pub struct Memory {
    s: Store,
    mtime: Option<SystemTime>,
}

/// Canonical form of a spoken command. Only removes words that carry no meaning for a device command
/// and unifies verb forms, so different phrasings of one command meet; it must never merge two different
/// commands (a miss just costs one model call, a false merge would do the wrong thing).
pub fn canon(text: &str) -> String {
    let mut s: String = text.chars().filter(|c| c.is_alphanumeric()).flat_map(char::to_lowercase).collect();
    for f in ["小爱同学", "请你", "请", "麻烦你", "麻烦", "帮忙", "帮我", "给我", "一下"] {
        s = s.replace(f, "");
    }
    for (a, b) in [("打开", "开"), ("开启", "开"), ("关闭", "关"), ("关掉", "关"), ("关上", "关"),
                   ("开个", "开"), ("关个", "关"), ("开下", "开"), ("关下", "关")] {
        s = s.replace(a, b);
    }
    while let Some(c) = s.chars().last() {
        if !"吧呢啊呀哈嘛了".contains(c) || s.chars().count() <= 2 {
            break;
        }
        s.pop();
    }
    // "把灯开" / "灯开" -> "开灯"
    let body = s.strip_prefix('把').unwrap_or(&s).to_string();
    if let Some(v) = body.chars().last().filter(|c| *c == '开' || *c == '关') {
        let obj: String = body.chars().take(body.chars().count() - 1).collect();
        if !obj.is_empty() && !obj.starts_with('开') && !obj.starts_with('关') {
            return format!("{v}{obj}");
        }
    }
    s
}

/// Does the meaning depend on who is speaking? ("我的房间", but not "帮我开灯")
pub fn first_person(text: &str) -> bool {
    text.replace("帮我", "").replace("给我", "").contains('我')
}

/// What a skill does, independent of wording and reply text.
fn signature(calls: &[(String, Value)]) -> String {
    let v: Vec<Value> = calls.iter().map(|(n, a)| {
        let mut a = a.clone();
        if let Some(o) = a.as_object_mut() {
            o.remove("say");
            o.remove("confirmed");
        }
        json!([n, a])
    }).collect();
    Value::Array(v).to_string()
}

fn path() -> std::path::PathBuf {
    crate::config::home("memory.json")
}

fn mtime() -> Option<SystemTime> {
    std::fs::metadata(path()).and_then(|m| m.modified()).ok()
}

impl Memory {
    pub fn load() -> Memory {
        let s = crate::util::load_json(&path());
        Memory { s, mtime: mtime() }
    }

    /// Pick up external edits (CLI) without a restart. Returns true if the file changed.
    pub fn sync(&mut self) -> bool {
        if mtime() != self.mtime {
            *self = Memory::load();
            return true;
        }
        false
    }

    fn save(&mut self) {
        if let Err(e) = crate::util::write_private(&path(), serde_json::to_string_pretty(&self.s).unwrap().as_bytes()) {
            crate::log!("[memory] not saved: {e}");
        }
        self.mtime = mtime();
    }

    // ---------------- skills ----------------

    fn applies(k: &Skill, speaker: Option<&str>) -> bool {
        k.scope.is_none() || k.scope.as_deref() == speaker
    }

    pub fn skill(&mut self, text: &str, speaker: Option<&str>) -> Option<Skill> {
        self.sync();
        let c = canon(text);
        self.s.skills.iter().find(|k| k.phrases.contains(&c) && Self::applies(k, speaker)).cloned()
    }

    pub fn learn(&mut self, text: &str, speaker: Option<&str>, calls: Vec<(String, Value)>, reply: &str) {
        let _one = FILE.lock().unwrap();
        self.sync();
        let c = canon(text);
        if c.is_empty() {
            return;
        }
        let scope = if first_person(text) {
            match speaker {
                Some(s) => Some(s.to_string()),
                None => return, // "我的…" from an unknown speaker: nothing safe to learn
            }
        } else {
            None
        };
        // a phrasing means one thing per scope: take it away from whatever it meant before
        for k in self.s.skills.iter_mut().filter(|k| k.scope == scope) {
            k.phrases.retain(|p| *p != c);
        }
        self.s.skills.retain(|k| !k.phrases.is_empty());
        let sig = signature(&calls);
        if let Some(k) = self.s.skills.iter_mut().find(|k| k.scope == scope && signature(&k.calls) == sig) {
            crate::log!("[memory] skill {:?} += {c:?}", k.phrases[0]);
            k.phrases.push(c);
        } else {
            if self.s.skills.len() >= MAX_SKILLS {
                self.s.skills.remove(0); // oldest
            }
            crate::log!("[memory] new skill {c:?} -> {reply} (scope {scope:?})");
            self.s.skills.push(Skill { calls, reply: reply.into(), phrases: vec![c], scope, learned: crate::util::now_secs() });
        }
        self.save();
    }

    /// Drop a phrasing (e.g. the user said a replay did the wrong thing). Returns whether it existed.
    fn unlearn(&mut self, text: &str) -> bool {
        self.sync();
        let c = canon(text);
        let before: usize = self.s.skills.iter().map(|k| k.phrases.len()).sum();
        for k in self.s.skills.iter_mut() {
            k.phrases.retain(|p| *p != c);
        }
        self.s.skills.retain(|k| !k.phrases.is_empty());
        let changed = self.s.skills.iter().map(|k| k.phrases.len()).sum::<usize>() != before;
        if changed {
            crate::log!("[memory] unlearned {c:?}");
            self.save();
        }
        changed
    }

    // ---------------- facts ----------------

    pub fn remember(&mut self, about: &str, text: &str) -> Result<Value, String> {
        let _one = FILE.lock().unwrap();
        self.sync();
        let text = text.trim();
        if text.is_empty() || text.chars().count() > MAX_FACT_CHARS {
            return Err(format!("A memory must have 1–{MAX_FACT_CHARS} characters."));
        }
        if self.s.facts.len() >= MAX_FACTS {
            return Err("The memory is full. Forget something first.".into());
        }
        let about = if about.trim().is_empty() { "家庭" } else { about.trim() };
        let id = self.s.facts.iter().map(|f| f.id).max().unwrap_or(0) + 1;
        self.s.facts.push(Fact { id, about: about.into(), text: text.into(), at: crate::util::now_secs() });
        crate::log!("[memory] fact m{id} ({about}) {text}");
        self.save();
        Ok(json!({"ok": true, "id": format!("m{id}")}))
    }

    /// `id` is a fact id ("m3") or a phrasing whose learned skill should be dropped.
    pub fn forget(&mut self, id: &str) -> Result<Value, String> {
        let _one = FILE.lock().unwrap();
        self.sync();
        if let Some(n) = id.trim().strip_prefix('m').and_then(|n| n.parse::<u32>().ok()) {
            let before = self.s.facts.len();
            self.s.facts.retain(|f| f.id != n);
            if self.s.facts.len() != before {
                crate::log!("[memory] forgot fact m{n}");
                self.save();
                return Ok(json!({"ok": true}));
            }
        }
        if self.unlearn(id) {
            return Ok(json!({"ok": true, "forgot": "learned command"}));
        }
        Err(format!("There is no memory {id}."))
    }

    /// Correct a fact.
    pub fn correct(&mut self, id: u32, about: &str, text: &str) -> Result<Value, String> {
        let _one = FILE.lock().unwrap();
        self.sync();
        let (about, text) = (about.trim(), text.trim());
        if text.is_empty() || text.chars().count() > MAX_FACT_CHARS {
            return Err(format!("A memory must have 1–{MAX_FACT_CHARS} characters."));
        }
        let f = self.s.facts.iter_mut().find(|f| f.id == id).ok_or("This memory is gone.")?;
        (f.about, f.text) = (if about.is_empty() { "家庭" } else { about }.into(), text.into());
        self.save();
        Ok(json!({"ok": true}))
    }

    pub fn all(&self) -> Value {
        json!(self.s)
    }

    /// Facts block for the system prompt.
    pub fn facts_text(&self) -> String {
        if self.s.facts.is_empty() {
            return "（暂无）".into();
        }
        self.s.facts.iter().map(|f| format!("- [m{}] ({}) {}", f.id, f.about, f.text)).collect::<Vec<_>>().join("\n")
    }

    pub fn dump(&self) -> String {
        serde_json::to_string_pretty(&self.s).unwrap()
    }

    pub fn clear_skills(&mut self) {
        self.s.skills.clear();
        self.save();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn phrasings_meet() {
        for t in ["开灯", "开个灯", "帮我开一下灯", "把灯打开", "灯打开", "打开灯", "请开灯吧", "开灯。"] {
            assert_eq!(canon(t), "开灯", "{t}");
        }
        for t in ["关灯", "把灯关了", "关掉灯", "关一下灯", "灯关上", "帮我把灯关掉"] {
            assert_eq!(canon(t), "关灯", "{t}");
        }
        assert_eq!(canon("把空调打开"), "开空调");
        assert_eq!(canon("空调调到26度"), "空调调到26度");
    }

    #[test]
    fn different_commands_stay_apart() {
        assert_ne!(canon("开灯"), canon("关灯"));
        assert_ne!(canon("开客厅灯"), canon("开灯"));
        assert_ne!(canon("灯开了吗"), canon("开灯"));
        assert_ne!(canon("开灯十分钟"), canon("开灯"));
    }

    #[test]
    fn first_person_scope() {
        assert!(!first_person("帮我开灯"));
        assert!(first_person("开我房间的灯"));
    }
}
