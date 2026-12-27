//! lx06-admin: the web page to look after the speaker, for people the household's OpenID provider vouches for.
//!
//! It knows who is there and nothing else. What they want is asked of lx06-agent (its admin.rs) over a Unix socket;
//! this process, which faces the network, can read neither the agent's files nor any other secret than its own. It
//! speaks plain HTTP to the reverse proxy, and only to that: HTTPS is the proxy's business.
//!
//!   lx06-admin [-L]      -L: log to syslog. Settings: $LX06_ADMIN_HOME/admin.toml
//!
//!   http.rs   requests and replies (hyper)      oidc.rs   signing in      sessions.rs   who is signed in
//!   pages.rs  the pages, plain HTML forms       live.rs   the conversation being held       text.rs   languages
mod http;
mod live;
mod oidc;
mod pages;
mod sessions;
mod text;

use http::{Reply, Request};
use hyper::header::SET_COOKIE;
use hyper::{Method, StatusCode};
use live::Live;
use oidc::Provider;
use pages::{Kind, Talk};
use serde::Deserialize;
use serde_json::{json, Map, Value};
use sessions::{News, Session, Sessions};
use std::io::{BufRead, BufReader, Write};
use std::net::IpAddr;
use std::os::unix::net::{UnixDatagram, UnixStream};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, SystemTime, UNIX_EPOCH};
use text::Lang;

const MAX_CONNECTIONS: usize = 24;
/// one request, with the longest answer of a thinking model
const LONGEST: Duration = Duration::from_secs(45 * 60);

#[derive(Deserialize)]
#[serde(deny_unknown_fields)]
pub struct Config {
    /// where the browser finds us: https://lx06.example.com
    pub url: String,
    #[serde(default = "listen")]
    pub listen: String,
    /// addresses of the reverse proxy; nobody else is answered
    pub proxy: Vec<IpAddr>,
    pub issuer: String,
    pub client_id: String,
    pub client_secret: String,
    /// who may come in: members of this group, or these names
    pub group: Option<String>,
    #[serde(default)]
    pub users: Vec<String>,
    /// asked of the provider; by default what the above needs
    pub scope: Option<String>,
}

fn listen() -> String {
    "0.0.0.0:8080".into()
}

/// https, or this very machine (tests).
fn safe(url: &str) -> bool {
    url.starts_with("https://") || url.starts_with("http://127.0.0.1:")
}

impl Config {
    fn load() -> Result<Config, String> {
        let p = std::path::Path::new(&std::env::var("LX06_ADMIN_HOME").unwrap_or_else(|_| "/data/lx06/admin".into())).join("admin.toml");
        let s = std::fs::read_to_string(&p).map_err(|e| format!("{}: {e}", p.display()))?;
        // the parser's message would quote the line, which may hold the secret
        Config::parse(&s).map_err(|e| format!("{}: {e}", p.display()))
    }

    fn parse(s: &str) -> Result<Config, String> {
        let mut c: Config = toml::from_str(s).map_err(|e| e.message().to_string())?;
        for u in [&mut c.url, &mut c.issuer] {
            *u = u.trim_end_matches('/').into();
            if !safe(u) {
                return Err("url and issuer must begin with https://".into());
            }
        }
        if c.url.splitn(4, '/').count() > 3 {
            return Err("url must not have a path".into());
        }
        if c.proxy.is_empty() {
            return Err("proxy must name the reverse proxy's address".into());
        }
        if c.group.as_deref().unwrap_or("").is_empty() && c.users.is_empty() {
            return Err("group or users must say who may come in".into());
        }
        Ok(c)
    }
}

static SYSLOG: AtomicBool = AtomicBool::new(false);

pub fn log_line(m: &str) {
    let m: String = m.chars().map(|c| if c.is_control() { ' ' } else { c }).collect();
    if !SYSLOG.load(Ordering::Relaxed) {
        eprintln!("admin: {m}");
    } else if let Ok(s) = UnixDatagram::unbound() {
        let _ = s.send_to(format!("<14>lx06-admin: {m}").as_bytes(), "/dev/log");
    }
}

#[macro_export]
macro_rules! log {
    ($($a:tt)*) => { $crate::log_line(&format!($($a)*)) };
}

/// Unguessable, for a cookie or a URL.
pub fn random() -> String {
    use base64::{engine::general_purpose::URL_SAFE_NO_PAD, Engine};
    URL_SAFE_NO_PAD.encode(random_bytes())
}

pub fn random_bytes() -> [u8; 32] {
    let mut b = [0; 32];
    getrandom::getrandom(&mut b).expect("getrandom");
    b
}

pub fn now() -> u64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map_or(0, |d| d.as_secs())
}

struct Site {
    conf: Config,
    provider: Provider,
    sessions: Sessions,
    live: Arc<Live>,
}

fn main() {
    SYSLOG.store(std::env::args().any(|a| a == "-L"), Ordering::Relaxed);
    let conf = Config::load().unwrap_or_else(|e| {
        log!("{e}");
        // lx06-supervise would try again at once
        std::thread::sleep(Duration::from_secs(60));
        std::process::exit(1)
    });
    let rt = tokio::runtime::Builder::new_current_thread().enable_all().max_blocking_threads(MAX_CONNECTIONS).thread_stack_size(512 * 1024).build().expect("tokio");
    rt.block_on(serve(Arc::new(Site { provider: Provider::new(&conf), conf, sessions: Sessions::default(), live: Arc::default() })));
}

async fn serve(site: Arc<Site>) {
    let listener = loop {
        match tokio::net::TcpListener::bind(&site.conf.listen).await {
            Ok(l) => break l,
            Err(e) => log!("{}: {e}", site.conf.listen),
        }
        tokio::time::sleep(Duration::from_secs(10)).await;
    };
    log!("on {} for {}", site.conf.listen, site.conf.url);
    let free = Arc::new(tokio::sync::Semaphore::new(MAX_CONNECTIONS));
    loop {
        let Ok((s, peer)) = listener.accept().await else {
            tokio::time::sleep(Duration::from_millis(100)).await;
            continue;
        };
        if !site.conf.proxy.contains(&peer.ip().to_canonical()) {
            continue;
        }
        let Ok(place) = free.clone().try_acquire_owned() else { continue };
        let site = site.clone();
        tokio::spawn(async move {
            let answer = hyper::service::service_fn(move |rq| {
                let site = site.clone();
                async move {
                    let reply = match Request::read(rq).await {
                        // asking the provider and the agent blocks
                        Ok(rq) => tokio::task::spawn_blocking(move || site.answer(&rq)).await.unwrap_or_else(|_| Reply::new(StatusCode::INTERNAL_SERVER_ERROR, "text/plain", String::new())),
                        Err(status) => Reply::new(status, "text/plain", String::new()),
                    };
                    Ok::<_, std::convert::Infallible>(reply.send())
                }
            });
            // one request each, so that no idle connection takes a place
            let c = hyper::server::conn::http1::Builder::new().keep_alive(false).max_buf_size(http::MAX_HEAD)
                .timer(hyper_util::rt::TokioTimer::new()).header_read_timeout(Duration::from_secs(10))
                .serve_connection(hyper_util::rt::TokioIo::new(s), answer);
            let _ = tokio::time::timeout(LONGEST, c).await;
            drop(place);
        });
    }
}

type Answer = Result<Reply, String>;

impl Site {
    /// `__Host-`: the browser keeps it to this very host, and to HTTPS.
    fn cookie_name(&self, name: &str) -> String {
        format!("{}{name}", if self.conf.url.starts_with("https://") { "__Host-" } else { "" })
    }

    fn cookie(&self, name: &str, value: &str, seconds: u64) -> String {
        format!("{}={value}; Path=/; HttpOnly; SameSite=Lax; Max-Age={seconds}{}", self.cookie_name(name), if self.conf.url.starts_with("https://") { "; Secure" } else { "" })
    }

    fn answer(&self, rq: &Request) -> Reply {
        let l = text::choose(rq.header("accept-language"));
        let note = |status, title, text: &str| Reply::html(status, pages::note(l, title, text));
        let file = |kind, text: &str| Reply::new(StatusCode::OK, kind, text.into());
        let get = rq.method == Method::GET;
        match rq.path.as_str() {
            "/app.js" if get => return file("text/javascript; charset=utf-8", include_str!("../web/app.js")),
            "/style.css" if get => return file("text/css; charset=utf-8", include_str!("../web/style.css")),
            "/bye" if get => return note(StatusCode::OK, "Signed out", "This browser is signed out."),
            "/login" if get => return match self.provider.begin() {
                Ok((url, browser)) => Reply::to(&url).with(SET_COOKIE, &self.cookie("login", &browser, 600)),
                Err(e) => {
                    log!("sign-in: {e}");
                    note(StatusCode::BAD_GATEWAY, "Nobody can sign in at the moment", &e)
                }
            },
            "/callback" if get => return match self.provider.finish(rq, rq.cookie(&self.cookie_name("login"))) {
                Ok(who) => {
                    log!("{} signed in from {}", who.name, rq.client());
                    let id = self.sessions.begin(who, rq.client(), rq.header("user-agent"));
                    Reply::to("/").with(SET_COOKIE, &self.cookie("session", &id, sessions::LONGEST.as_secs())).with(SET_COOKIE, &self.cookie("login", "", 0))
                }
                Err(e) => {
                    log!("sign-in from {}: {e}", rq.client());
                    note(StatusCode::FORBIDDEN, "Not signed in", &e)
                }
            },
            _ => {}
        }
        let session = self.sessions.find(rq.cookie(&self.cookie_name("session")));
        if get {
            return match session {
                Some(me) => self.show(rq, l, &me),
                None => Reply::to("/login"),
            };
        }
        if rq.method != Method::POST {
            return note(StatusCode::METHOD_NOT_ALLOWED, "This cannot be done", "");
        }
        // a browser says where a form comes from; other sites get nothing done here
        if rq.header("origin") != self.conf.url {
            return note(StatusCode::FORBIDDEN, "This cannot be done", "The request does not come from this site. Is the url in admin.toml the one in the address bar?");
        }
        let Some(me) = session else { return note(StatusCode::UNAUTHORIZED, "Signed out", "Nothing was done. Please sign in again.") };
        log!("{}: {}", me.who.name, rq.path);
        self.act(rq, l, &me).unwrap_or_else(|e| self.back(&me, page_of(&rq.path), &e, true))
    }

    /// To a page that says how it went.
    fn back(&self, me: &Session, to: &str, text: &str, bad: bool) -> Reply {
        self.sessions.tell(me, News { text: text.into(), bad, ..Default::default() });
        Reply::to(to)
    }

    fn show(&self, rq: &Request, l: &'static Lang, me: &Session) -> Reply {
        let at = page_of(&rq.path);
        let mut status = StatusCode::OK;
        let news = self.sessions.news(me);
        let mut refresh = None;
        let path: Vec<&str> = rq.path.split('/').skip(1).collect();
        let inside = match path[..] {
            [""] => Ok(pages::overview(l, &system(), &ask("status", json!({})))),
            ["log"] => ask("log", json!({})).map(|v| pages::log(l, &v)),
            ["talks"] => ask("talks", json!({})).map(|all| pages::talks(l, &all, Talk::New, &news.draft)),
            ["talks", "now"] => match self.now(l, &news) {
                Ok(r) => return r,
                Err(e) => Err(e),
            },
            ["talks", id] => ask("talks", json!({})).and_then(|all| {
                let t = ask("talk", json!({"id": id}))?;
                let exchanges = t["exchanges"].as_array().map_or(&[][..], Vec::as_slice);
                Ok(pages::talks(l, &all, Talk::Saved { id, exchanges, live: t["live"] == true }, &news.draft))
            }),
            ["rules"] => ask("rules", json!({})).map(|v| pages::rules(l, &v)),
            ["rules", id] => ask("rule.trial", json!({"id": id.parse::<u32>().unwrap_or(0)})).map(|v| pages::trial(l, &v)),
            ["memory"] => ask("memory", json!({})).map(|v| pages::memory(l, &v)),
            ["settings"] => ask("config", json!({})).and_then(|c| {
                let server = &c["set"]["speech.wyoming.tts"];
                let voices = if server.as_str().is_some_and(|s| !s.is_empty()) { ask("voices", json!({"address": server}))?["voices"].take() } else { Value::Null };
                Ok(pages::settings(l, &c, voices.as_array().map_or(&[], Vec::as_slice), &ask("mcp", json!({}))?, &self.sessions.list(), me, &news))
            }),
            ["account"] => account().map(|a| {
                refresh = pages::waiting(&a).then_some(3);
                pages::account(l, &a)
            }),
            _ => {
                status = StatusCode::NOT_FOUND;
                Err("There is no such page.".into())
            }
        };
        let inside = inside.unwrap_or_else(|e| pages::failed(l, &e, if status == StatusCode::OK { &rq.path } else { "/" }));
        Reply::html(status, pages::page(l, at, &news, refresh, inside))
    }

    /// The conversation being held, which may go on while the page is read.
    fn now(&self, l: &'static Lang, news: &News) -> Answer {
        let all = ask("talks", json!({}))?;
        let (page, running) = {
            let s = self.live.state.lock().unwrap();
            if s.runs.is_empty() {
                return Ok(Reply::to("/talks"));
            }
            (pages::page(l, "/talks", news, None, pages::talks(l, &all, Talk::Here(&s), &news.draft)), s.running())
        };
        if !running {
            return Ok(Reply::html(StatusCode::OK, page));
        }
        let page = page.into_string();
        let (head, rest) = page.split_once(pages::HERE).ok_or("The page is broken.")?;
        let (middle, end) = rest.split_once(pages::ASK).ok_or("The page is broken.")?;
        let (middle, end) = (middle.to_string(), end.to_string());
        Ok(Reply::stream(self.live.clone().follow(l, head.into(), move |talk| middle + &pages::ask(l, talk, "").into_string() + &end)))
    }

    fn act(&self, rq: &Request, l: &'static Lang, me: &Session) -> Answer {
        let given = |k: &str| rq.form(k).unwrap_or_default();
        let id = || given("id").parse::<u32>().map_err(|_| "The id is missing.".to_string());
        let done = |to: &str, text: &str| Ok(self.back(me, to, text, false));
        match rq.path.as_str() {
            "/talks/send" => {
                let (talk, text) = (rq.form("talk").filter(|t| !t.is_empty()), given("text"));
                let before = |id: &str| ask("talk", json!({"id": id})).map(|mut t| t["exchanges"].as_array_mut().map(std::mem::take).unwrap_or_default());
                let why = match self.live.say(&me.who.name, talk, text.trim(), before) {
                    Ok(true) => return Ok(Reply::to("/talks/now")),
                    Ok(false) => "The last message is still being worked on. Wait for it or stop it.".into(),
                    Err(e) => e,
                };
                self.sessions.tell(me, News { text: why, bad: true, draft: text, ..Default::default() });
                Ok(Reply::to("/talks"))
            }
            "/talks/stop" => {
                ask("chat.stop", json!({}))?;
                Ok(Reply::to("/talks/now"))
            }
            "/talks/remove" => {
                ask("talk.remove", json!({"id": given("id")}))?;
                self.live.forget(Some(&given("id")));
                done("/talks", "Deleted.")
            }
            "/talks/clear" => {
                ask("talks.clear", json!({}))?;
                self.live.forget(None);
                done("/talks", "Deleted.")
            }
            "/rules/off" => {
                let off = given("off") == "1";
                ask("rule.off", json!({"id": id()?, "off": off}))?;
                done("/rules", if off { "Switched off." } else { "Switched on." })
            }
            "/rules/remove" => {
                ask("rule.remove", json!({"id": id()?}))?;
                done("/rules", "Deleted.")
            }
            "/memory/add" => {
                ask("memory.add", json!({"about": given("about"), "text": given("text")}))?;
                done("/memory", "Saved.")
            }
            "/memory/set" => {
                ask("memory.set", json!({"id": id()?, "about": given("about"), "text": given("text")}))?;
                done("/memory", "Saved.")
            }
            "/memory/remove" => {
                ask("memory.remove", json!({"what": given("what")}))?;
                done("/memory", "Deleted.")
            }
            "/settings/days" => {
                let days = given("days").trim().parse::<u32>().map_err(|_| "That is not a number of days.")?;
                let was = ask("config", json!({}))?["talk_days"].as_u64().unwrap_or(0);
                if u64::from(days) < was && given("sure") != "1" {
                    let question = if days == 0 { l.t("Every saved conversation is deleted at once. Go on?").into() } else { l.fill("Conversations older than {} days are deleted at once. Go on?", &[&days]) };
                    let fields = [("days", days.to_string()), ("sure", "1".into())];
                    let fields: Vec<(&str, &str)> = fields.iter().map(|(k, v): &(&str, String)| (*k, v.as_str())).collect();
                    return Ok(Reply::html(StatusCode::OK, pages::page(l, "/settings", &News::default(), None, pages::confirm(l, &question, "/settings/days", "/settings", &fields))));
                }
                ask("talk_days", json!({"days": days}))?;
                done("/settings", "Saved.")
            }
            "/settings/music-off" => self.configure(me, json!({"music.url": null, "music.token": null})),
            "/account/login" => {
                ask("account.login", json!({}))?;
                Ok(Reply::to("/account"))
            }
            "/tokens/add" => {
                let name = given("name").trim().to_string();
                let token = ask("mcp.add", json!({"name": name}))?["token"].as_str().unwrap_or("").to_string();
                self.sessions.tell(me, News { token: Some((name, token)), ..Default::default() });
                Ok(Reply::to("/settings#tokens"))
            }
            "/tokens/revoke" => {
                ask("mcp.revoke", json!({"name": given("name")}))?;
                done("/settings", "Revoked.")
            }
            "/sessions/end" => {
                self.sessions.end(&given("id"));
                done("/settings", "Signed out.")
            }
            "/sessions/clear" => {
                self.sessions.clear(me);
                done("/settings", "Signed out.")
            }
            "/logout" => {
                self.sessions.end(&me.name);
                Ok(Reply::to("/bye").with(SET_COOKIE, &self.cookie("session", "", 0)))
            }
            p => {
                let form = pages::FORMS.iter().find(|f| p.strip_prefix("/settings/") == Some(f.name)).ok_or("There is no such page.")?;
                let set = changes(form.fields, &ask("config", json!({}))?["set"], |k| rq.form(k)).map_err(|k| l.fill("{} must be a whole number.", &[&k]))?;
                if set.is_empty() {
                    return done("/settings", "Nothing has changed.");
                }
                self.configure(me, Value::Object(set))
            }
        }
    }

    /// The agent tries new settings, saves them and starts again.
    fn configure(&self, me: &Session, set: Value) -> Answer {
        if ask("config.set", json!({"set": set}))?["restart"] == true {
            std::thread::sleep(Duration::from_secs(3));
            if !(0..40).any(|_| {
                std::thread::sleep(Duration::from_millis(1000));
                ask("config", json!({})).is_ok()
            }) {
                return Err("Saved, but the agent has not come back yet. Its log is in /var/log/messages.".into());
            }
        }
        Ok(self.back(me, "/settings", "Saved and in use.", false))
    }
}

/// What a form changes in the settings; or the number that is none.
fn changes(fields: &[pages::Field], was: &Value, form: impl Fn(&str) -> Option<String>) -> Result<Map<String, Value>, &'static str> {
    let mut set = Map::new();
    for f in fields {
        let given = form(f.key).unwrap_or_default().trim().to_string();
        let new = match f.kind {
            Kind::Secret if given.is_empty() => continue,
            Kind::Check => json!(!given.is_empty()),
            _ if given.is_empty() => Value::Null,
            Kind::Number => json!(given.parse::<u64>().map_err(|_| f.key)?),
            _ => json!(given),
        };
        let old = match &was[f.key] {
            Value::Null if matches!(f.kind, Kind::Check) => json!(false),
            Value::String(s) if s.is_empty() => Value::Null,
            v => v.clone(),
        };
        if matches!(f.kind, Kind::Secret) || new != old {
            set.insert(f.key.into(), new);
        }
    }
    Ok(set)
}

/// The entry of the navigation a path belongs to.
fn page_of(path: &str) -> &'static str {
    match path.split('/').nth(1).unwrap_or("") {
        "talks" => "/talks",
        "rules" => "/rules",
        "memory" => "/memory",
        "settings" | "tokens" | "sessions" | "account" => "/settings",
        _ => "/",
    }
}

/// Something that has one answer.
fn ask(op: &str, mut m: Value) -> Result<Value, String> {
    m["op"] = json!(op);
    let v = one(&m)?;
    match v["error"].as_str() {
        Some(e) => Err(e.into()),
        None => Ok(v),
    }
}

/// Its "error" is that of the account.
fn account() -> Result<Value, String> {
    one(&json!({"op": "account"}))
}

fn one(m: &Value) -> Result<Value, String> {
    let mut line = String::new();
    agent(m)?.read_line(&mut line).map_err(|_| "The connection to the agent broke.")?;
    serde_json::from_str(&line).map_err(|_| "The agent gave no answer.".into())
}

pub fn agent(m: &Value) -> Result<BufReader<UnixStream>, String> {
    let connect = || {
        let mut s = UnixStream::connect(std::env::var("LX06_ADMIN_SOCKET").unwrap_or_else(|_| "/run/lx06-admin/agent.sock".into()))?;
        s.set_write_timeout(Some(Duration::from_secs(5)))?;
        // checking new settings asks a thinking model first
        s.set_read_timeout(Some(Duration::from_secs(420)))?;
        writeln!(s, "{m}")?;
        Ok(BufReader::new(s))
    };
    connect().map_err(|_: std::io::Error| "lx06-agent is not running, or is just starting again.".into())
}

/// Anybody on the speaker can read this.
fn system() -> Value {
    let read = |p: &str| std::fs::read_to_string(p).unwrap_or_default();
    let slot = read("/proc/cmdline").split_whitespace().find_map(|w| w.strip_prefix("rauc.slot=").map(str::to_string));
    let mem = read("/proc/meminfo").lines().find_map(|l| l.strip_prefix("MemAvailable:")?.split_whitespace().next()?.parse::<u64>().ok());
    let names = |d: &str| std::fs::read_dir(d).into_iter().flatten().flatten().filter_map(|f| f.file_name().into_string().ok()).collect::<Vec<_>>();
    let running: Vec<String> = names("/proc").iter().filter(|n| n.bytes().all(|b| b.is_ascii_digit())).map(|n| read(&format!("/proc/{n}/comm")).trim().to_string()).collect();
    let mut services: Vec<String> = names("/run").iter().filter_map(|n| n.strip_suffix(".pid")).filter(|n| n.starts_with("lx06-")).map(str::to_string).collect();
    services.sort();
    json!({
        "slot": slot, "uptime": read("/proc/uptime").split('.').next().and_then(|s| s.parse::<u64>().ok()), "memory": mem,
        // the kernel keeps 15 characters of a name
        "services": services.iter().map(|s| json!({"name": s, "up": running.iter().any(|r| *r == s[..s.len().min(15)])})).collect::<Vec<_>>(),
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn settings_must_be_safe() {
        let ok = "url = \"https://a.b/\"\nproxy = [\"192.168.1.2\"]\nissuer = \"https://idm/x\"\nclient_id = \"c\"\nclient_secret = \"SECRET\"\ngroup = \"g\"\n";
        assert_eq!(Config::parse(ok).ok().unwrap().url, "https://a.b");
        for (a, b) in [("https://a.b/", "http://a.b"), ("https://a.b/", "https://a.b/c"), ("https://idm", "http://idm"), ("[\"192.168.1.2\"]", "[]"), ("group = \"g\"", ""), ("client_secret = ", "client_secret : ")] {
            let e = Config::parse(&ok.replace(a, b)).err().unwrap_or_else(|| panic!("{b}"));
            assert!(!e.contains("SECRET"), "{e}");
        }
    }

    #[test]
    fn only_what_has_changed() {
        let was = json!({"provider": "anthropic", "model": "a", "base_url": null, "api_key": true, "effort": "", "max_tokens": 100, "web_search": true});
        let try_with = |sent: &'static str| changes(pages::FORMS[0].fields, &was, |k| form_urlencoded::parse(sent.as_bytes()).find(|(n, _)| n == k).map(|(_, v)| v.into())).map(Value::Object);
        assert_eq!(try_with("provider=anthropic&model=+a&base_url=&api_key=&effort=&max_tokens=100&web_search=1"), Ok(json!({})));
        assert_eq!(try_with("provider=anthropic&model=b&api_key=k&max_tokens="), Ok(json!({"model": "b", "api_key": "k", "max_tokens": null, "web_search": false})));
        assert_eq!(try_with("max_tokens=many"), Err("max_tokens"));
    }
}
