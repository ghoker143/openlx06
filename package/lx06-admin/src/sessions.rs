//! Who is signed in. Only in memory: after a restart the provider vouches for them again, mostly without a question.
use std::collections::HashMap;
use std::sync::Mutex;
use std::time::{Duration, Instant};

/// unused this long, it is over; and after LONGEST in any case
const IDLE: Duration = Duration::from_secs(24 * 3600);
pub const LONGEST: Duration = Duration::from_secs(7 * 24 * 3600);
const MOST: usize = 50;

#[derive(Clone)]
pub struct Who {
    pub name: String,
}

#[derive(Clone)]
pub struct Session {
    /// for the list; the cookie is something else
    pub name: String,
    pub who: Who,
    began: Instant,
    pub seen: Instant,
    pub at: u64,
    pub client: String,
    pub browser: String,
    news: Option<News>,
}

/// Shown once, on the next page: how the last thing went.
#[derive(Clone, Default)]
pub struct News {
    pub text: String,
    pub bad: bool,
    /// a new MCP client and its token
    pub token: Option<(String, String)>,
    /// a message that could not be sent
    pub draft: String,
}

/// By cookie.
#[derive(Default)]
pub struct Sessions(Mutex<HashMap<String, Session>>);

impl Sessions {
    pub fn begin(&self, who: Who, client: &str, browser: &str) -> String {
        let (id, now) = (crate::random(), Instant::now());
        let mut all = self.0.lock().unwrap();
        if all.len() >= MOST {
            if let Some(oldest) = all.iter().min_by_key(|(_, s)| s.seen).map(|(k, _)| k.clone()) {
                all.remove(&oldest);
            }
        }
        all.insert(id.clone(), Session { name: crate::random(), who, began: now, seen: now, at: crate::now(), client: client.chars().take(45).collect(), browser: browser.chars().take(200).collect(), news: None });
        id
    }

    pub fn find(&self, cookie: &str) -> Option<Session> {
        let mut all = self.0.lock().unwrap();
        all.retain(|_, s| s.seen.elapsed() < IDLE && s.began.elapsed() < LONGEST);
        let s = all.get_mut(cookie)?;
        s.seen = Instant::now();
        Some(s.clone())
    }

    pub fn tell(&self, me: &Session, news: News) {
        if let Some(s) = self.0.lock().unwrap().values_mut().find(|s| s.name == me.name) {
            s.news = Some(news);
        }
    }

    pub fn news(&self, me: &Session) -> News {
        self.0.lock().unwrap().values_mut().find(|s| s.name == me.name).and_then(|s| s.news.take()).unwrap_or_default()
    }

    pub fn list(&self) -> Vec<Session> {
        let mut all: Vec<Session> = self.0.lock().unwrap().values().cloned().collect();
        all.sort_by_key(|s| s.seen.elapsed());
        all
    }

    pub fn end(&self, name: &str) -> bool {
        let mut all = self.0.lock().unwrap();
        let n = all.len();
        all.retain(|_, s| s.name != name);
        all.len() < n
    }

    /// Everybody but me.
    pub fn clear(&self, me: &Session) {
        self.0.lock().unwrap().retain(|_, s| s.name == me.name);
    }
}
