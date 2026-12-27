//! The conversation being held on the page. It goes on whether anybody looks or not: a thread takes down what the agent
//! says, and any number of pages follow. Nothing is lost by reloading, and nothing is done twice.
use crate::pages::Answer;
use crate::text::Lang;
use http_body_util::channel::{Channel, Sender};
use hyper::body::Bytes;
use serde_json::{json, Value};
use std::io::BufRead;
use std::sync::{Arc, Mutex};
use std::time::Duration;
use tokio::sync::watch;
use tokio::time::timeout;

/// exchanges of one conversation; the older ones are among the saved ones
const MOST: usize = 30;

pub struct Run {
    id: u64,
    pub who: String,
    pub text: String,
    pub at: u64,
    pub lines: Vec<Value>,
    pub over: bool,
}

#[derive(Default)]
pub struct State {
    /// the agent's name for it, once it has one
    pub talk: Option<String>,
    /// what was said before it came here
    pub before: Vec<Value>,
    pub runs: Vec<Run>,
    count: u64,
}

impl State {
    pub fn running(&self) -> bool {
        self.runs.last().is_some_and(|r| !r.over)
    }
}

pub struct Live {
    pub state: Mutex<State>,
    changed: watch::Sender<()>,
}

impl Default for Live {
    fn default() -> Live {
        Live { state: Mutex::default(), changed: watch::channel(()).0 }
    }
}

impl Live {
    /// False: the last one is not over. `before` is asked for when the conversation is not the one that is here.
    pub fn say(self: &Arc<Live>, who: &str, talk: Option<String>, text: &str, before: impl FnOnce(&str) -> Result<Vec<Value>, String>) -> Result<bool, String> {
        let here = |s: &State| talk.is_some() && talk == s.talk;
        // not under the lock: the agent may take its time
        let new = !here(&self.state.lock().unwrap());
        let past = if new { talk.as_deref().map_or(Ok(vec![]), before)? } else { vec![] };
        let mut s = self.state.lock().unwrap();
        if s.running() {
            return Ok(false);
        }
        if new || !here(&s) {
            (s.before, s.talk) = (past, talk.clone());
            s.runs.clear();
        }
        if s.runs.len() >= MOST {
            s.runs.remove(0);
        }
        s.count += 1;
        let id = s.count;
        s.runs.push(Run { id, who: who.into(), text: text.into(), at: crate::now(), lines: vec![], over: false });
        drop(s);
        let (me, request) = (self.clone(), json!({"op": "chat", "who": who, "talk": talk, "text": text}));
        std::thread::spawn(move || me.listen(&request));
        Ok(true)
    }

    fn listen(&self, request: &Value) {
        let mut ended = false;
        match crate::agent(request) {
            Ok(r) => {
                for v in r.lines().map_while(Result::ok).filter_map(|l| serde_json::from_str::<Value>(&l).ok()) {
                    ended = v["done"] == true || !v["error"].is_null();
                    if v["wait"].is_null() {
                        self.add(v, ended);
                    }
                }
                if !ended {
                    self.add(json!({"error": "The connection to the agent broke. What was begun is still finished; look again in a while."}), true);
                }
            }
            Err(e) => self.add(json!({"error": e}), true),
        }
    }

    fn add(&self, v: Value, over: bool) {
        let mut s = self.state.lock().unwrap();
        if let Some(t) = v["talk"].as_str() {
            s.talk = Some(t.into());
        }
        if let Some(r) = s.runs.last_mut() {
            r.lines.push(v);
            r.over = over;
        }
        drop(s);
        self.changed.send_replace(());
    }

    /// It was deleted; none: all were.
    pub fn forget(&self, talk: Option<&str>) {
        let mut s = self.state.lock().unwrap();
        if !s.running() && (talk.is_none() || talk == s.talk.as_deref()) {
            (s.talk, s.before, s.runs) = (None, vec![], vec![]);
        }
    }

    /// `head`, what the last exchange has brought so far and will bring, and `tail` for
    /// the conversation it has become.
    pub fn follow(self: Arc<Live>, lang: &'static Lang, head: String, tail: impl FnOnce(Option<&str>) -> String + Send + 'static) -> Channel<Bytes> {
        let (mut tx, body) = Channel::new(8);
        tokio::runtime::Handle::current().spawn(async move {
            let mut changed = self.changed.subscribe();
            let id = self.state.lock().unwrap().runs.last().map(|r| r.id);
            let (mut answer, mut seen, mut over) = (Answer::new(lang), 0, false);
            if !send(&mut tx, head).await {
                return;
            }
            while !over {
                let news: String = {
                    let s = self.state.lock().unwrap();
                    match s.runs.iter().find(|r| Some(r.id) == id) {
                        Some(r) => {
                            let new = r.lines[seen..].iter().map(|v| answer.take(v)).collect();
                            (seen, over) = (r.lines.len(), r.over);
                            new
                        }
                        None => {
                            over = true;
                            String::new()
                        }
                    }
                };
                if !news.is_empty() && !send(&mut tx, news).await {
                    return;
                }
                // so that nothing on the way believes the connection dead
                if !over && timeout(Duration::from_secs(10), changed.changed()).await.is_err() && !send(&mut tx, "<!-- -->".into()).await {
                    return;
                }
            }
            let end = tail(self.state.lock().unwrap().talk.as_deref());
            send(&mut tx, end).await;
        });
        body
    }
}

/// False: nobody there any more.
async fn send(tx: &mut Sender<Bytes>, s: String) -> bool {
    matches!(timeout(Duration::from_secs(30), tx.send_data(s.into())).await, Ok(Ok(())))
}
