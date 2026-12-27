//! The conversation: a client of lx06-assistant's socket (protocol: package/lx06-assistant/src/turn.c).
use crate::bus::Conn;
use crate::log;
use serde_json::{json, Value};
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::mpsc::{self, Sender};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

pub struct Utterance {
    pub turn: u64,
    pub text: String,
    /// who, from the voiceprint
    pub speaker: Option<String>,
    /// the answer to our question, spoken without the wake word
    pub follow_up: bool,
    /// the app wants no spoken answer
    pub silent: bool,
}

pub enum Heard {
    /// the user begins to speak
    Turn,
    /// what it sounds like so far
    Partial(Utterance),
    Text(Utterance),
}

#[derive(Default)]
struct Shared {
    conn: Mutex<Option<Arc<Conn>>>,
    /// the turn in progress, 0: none
    turn: AtomicU64,
    active: AtomicBool,
    /// whoever waits for a reply
    waiting: Mutex<Option<Sender<Value>>>,
}

#[derive(Clone, Default)]
pub struct Voice(Arc<Shared>);

impl Voice {
    /// Stay connected as the agent, and send what the user says to `tx`.
    pub fn start<T: From<Heard> + Send + 'static>(tx: Sender<T>) -> Voice {
        let v = Voice::default();
        let me = v.clone();
        std::thread::spawn(move || {
            let mut quiet = false;
            loop {
                match me.session(&tx, &mut quiet) {
                    Err(e) if !quiet => {
                        log!("[voice] assistant: {e}");
                        quiet = true; // once per outage
                    }
                    _ => {}
                }
                *me.0.conn.lock().unwrap() = None;
                *me.0.waiting.lock().unwrap() = None;
                me.0.turn.store(0, Ordering::SeqCst);
                std::thread::sleep(Duration::from_secs(1));
            }
        });
        v
    }

    fn session<T: From<Heard>>(&self, tx: &Sender<T>, quiet: &mut bool) -> std::io::Result<()> {
        let conn = Arc::new(Conn::open("assistant")?);
        conn.send(&json!({"op": "brain"}))?;
        let mut follow_up = false;
        loop {
            let m = conn.recv(None)?;
            let turn = m["turn"].as_u64().unwrap_or(0);
            match m["event"].as_str() {
                Some("turn") => {
                    follow_up = m["follow_up"] == true;
                    self.0.turn.store(turn, Ordering::SeqCst);
                    let _ = tx.send(Heard::Turn.into());
                }
                Some(event @ ("partial" | "text")) => {
                    let speaker = m["name"].as_str().or(m["speaker"].as_str()).map(str::to_string);
                    let u = Utterance { turn, text: m["text"].as_str().unwrap_or("").into(), speaker, follow_up, silent: m["silent"] == true };
                    let _ = tx.send(if event == "text" { Heard::Text(u) } else { Heard::Partial(u) }.into());
                }
                Some("cancel") => {
                    let _ = self.0.turn.compare_exchange(turn, 0, Ordering::SeqCst, Ordering::SeqCst);
                }
                None if m["op"] == "brain" => {
                    *self.0.conn.lock().unwrap() = Some(conn.clone());
                    self.0.active.store(m["active"] == true, Ordering::SeqCst);
                    *quiet = false;
                    log!("[voice] connected{}", if m["active"] == true { "" } else { ", but assistant.conf says brain = xiaomi" });
                }
                _ => {
                    if let Some(w) = &*self.0.waiting.lock().unwrap() {
                        let _ = w.send(m);
                    }
                }
            }
        }
    }

    /// Is the user still waiting for the answer in this turn?
    pub fn alive(&self, turn: u64) -> bool {
        self.0.turn.load(Ordering::SeqCst) == turn
    }

    /// We are done with it.
    pub fn over(&self, turn: u64) {
        let _ = self.0.turn.compare_exchange(turn, 0, Ordering::SeqCst, Ordering::SeqCst);
    }

    fn post(&self, m: &Value) -> Result<(), String> {
        let conn = self.0.conn.lock().unwrap().clone().ok_or("语音服务未连接")?;
        conn.send(m).map_err(|e| format!("语音服务: {e}"))
    }

    /// Send a request and wait until it is over. Returns the "xiaomi" events that came with it.
    fn request(&self, m: Value, seconds: u64) -> Result<Vec<Value>, String> {
        let (tx, rx) = mpsc::channel();
        *self.0.waiting.lock().unwrap() = Some(tx);
        let r = self.post(&m).and_then(|_| {
            let end = Instant::now() + Duration::from_secs(seconds);
            let turn = m["turn"].as_u64().unwrap_or(0);
            let mut events = vec![];
            loop {
                let r = rx.recv_timeout(end.saturating_duration_since(Instant::now())).map_err(|_| "语音服务没有回应")?;
                if r["event"] == "xiaomi" {
                    events.push(json!({"name": r["name"], "payload": r["payload"]}));
                } else if r["op"] == m["op"] && r["turn"].as_u64().unwrap_or(0) == turn {
                    return if r["ok"] == true { Ok(events) } else { Err(r["error"].as_str().unwrap_or("failed").to_string()) };
                }
            }
        });
        *self.0.waiting.lock().unwrap() = None;
        r
    }

    /// Speak, and end the turn; returns when it has been played. `listen`: open the microphone for the answer.
    pub fn say(&self, turn: u64, text: &str, listen: bool) -> Result<(), String> {
        self.request(json!({"op": "say", "turn": turn, "text": clip(text), "listen": listen}), 300).map(|_| ())
    }

    /// Speak; more of the answer follows.
    pub fn say_more(&self, turn: u64, text: &str) -> Result<(), String> {
        self.request(json!({"op": "say", "turn": turn, "text": clip(text), "more": true}), 300).map(|_| ())
    }

    /// Is this agent the one who answers?
    pub fn active(&self) -> bool {
        self.0.active.load(Ordering::SeqCst)
    }

    /// Speak without having been asked, as soon as nobody else is speaking.
    pub fn announce(text: String) {
        std::thread::spawn(move || {
            for _ in 0..60 {
                let r = Conn::open("assistant").and_then(|c| {
                    c.send(&json!({"op": "say", "text": clip(&text)}))?;
                    c.recv(Some(Instant::now() + Duration::from_secs(300)))
                });
                match r {
                    Ok(m) if m["ok"] == true => return,
                    Ok(m) if m["error"] != "busy" => return log!("[rule] not spoken: {}", m["error"]),
                    _ => std::thread::sleep(Duration::from_secs(1)),
                }
            }
            log!("[rule] not spoken in time: {text:?}");
        });
    }

    /// End the turn without a word.
    pub fn done(&self, turn: u64) {
        let _ = self.post(&json!({"op": "done", "turn": turn}));
        self.over(turn);
    }

    /// The light ring; also tells the assistant that we are still at it.
    pub fn state(&self, turn: u64, state: &str) {
        let _ = self.post(&json!({"op": "state", "turn": turn, "state": state}));
    }

    /// Let Xiaomi answer this sentence instead; ends the turn.
    pub fn hand_over(&self, turn: u64, text: &str) -> Result<(), String> {
        self.request(json!({"op": "ask_xiaomi", "turn": turn, "text": text}), 10).map(|_| ())
    }

    /// Let Xiaomi act on a sentence without speaking.
    pub fn ask_xiaomi(&self, turn: u64, text: &str) -> Result<Vec<Value>, String> {
        let ask = || self.request(json!({"op": "ask_xiaomi", "turn": turn, "text": text, "silent": true}), 20);
        for _ in 0..10 {
            match ask() {
                // unasked, it waits for its turn
                Err(e) if turn == 0 && e == "busy" => std::thread::sleep(Duration::from_secs(1)),
                r => return r,
            }
        }
        ask()
    }

    pub fn media(&self, action: &str) -> Result<(), String> {
        self.request(json!({"op": "media", "action": action}), 5).map(|_| ())
    }
}

/// The assistant takes 2000 bytes; nobody listens to more.
fn clip(text: &str) -> &str {
    let mut n = text.len().min(1900);
    while !text.is_char_boundary(n) {
        n -= 1;
    }
    &text[..n]
}

/// Safety net for text the model meant to be read aloud: strip Markdown and links, which TTS would
/// otherwise read out literally ("星号星号").
pub fn speakable(text: &str) -> String {
    let mut out = String::new();
    for line in text.lines() {
        let l = line.trim();
        let l = l.trim_start_matches('#').trim_start();
        let l = l.strip_prefix("- ").or_else(|| l.strip_prefix("* ")).or_else(|| l.strip_prefix("• ")).unwrap_or(l);
        if l.is_empty() {
            continue;
        }
        // [text](url) -> text
        let mut s = String::new();
        let mut rest = l;
        while let Some(a) = rest.find('[') {
            match rest[a..].find("](").and_then(|b| rest[a + b..].find(')').map(|c| (b, a + b + c))) {
                Some((b, end)) => {
                    s.push_str(&rest[..a]);
                    s.push_str(&rest[a + 1..a + b]);
                    rest = &rest[end + 1..];
                }
                None => break,
            }
        }
        s.push_str(rest);
        let s: String = s.replace("**", "").replace("__", "").replace('`', "");
        // bare URLs are unreadable
        let s = s.split(' ').filter(|w| !w.starts_with("http://") && !w.starts_with("https://")).collect::<Vec<_>>().join(" ");
        if !out.is_empty() && !out.ends_with(['。', '！', '？', '，', '.', '!', '?']) {
            out.push('，');
        }
        out.push_str(s.trim());
    }
    out
}

#[cfg(test)]
mod tests {
    #[test]
    fn speakable() {
        assert_eq!(super::speakable("**结论**：三个人\n\n- 英国\n- [法国](https://x.y)"), "结论：三个人，英国，法国");
        assert_eq!(super::speakable("详见 https://a.b/c 页面。"), "详见 页面。");
    }
}
