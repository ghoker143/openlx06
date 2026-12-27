//! Music from the household's own server, Music Assistant (agent.toml: [music]). It searches and keeps the queue; the
//! sound reaches the speaker through lx06-dlna.
use crate::bus::Conn;
use crate::config::Music;
use crate::log;
use crate::voice::Voice;
use serde_json::{json, Value};
use std::net::UdpSocket;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{Duration, Instant};

pub const KINDS: [&str; 4] = ["track", "artist", "album", "playlist"];

/// Only the last wish counts: an earlier one that fails is not worth a word.
static WISH: AtomicU64 = AtomicU64::new(0);

fn call(c: &Music, command: &str, args: Value) -> Result<Value, String> {
    let http = ureq::AgentBuilder::new().timeout_connect(Duration::from_secs(3)).timeout(Duration::from_secs(20)).build();
    let r = http.post(&format!("{}/api", c.url.trim_end_matches('/')))
        .set("Authorization", &format!("Bearer {}", c.token))
        .send_json(json!({"message_id": "1", "command": command, "args": args}));
    match r {
        Ok(r) => r.into_json().map_err(|e| format!("The music server: {e}")),
        Err(ureq::Error::Status(401 | 403, _)) => Err("The music server does not accept the token.".into()),
        Err(ureq::Error::Status(n, r)) => Err(format!("The music server: {n} {}", r.into_string().unwrap_or_default().chars().take(200).collect::<String>())),
        Err(e) => Err(format!("The music server cannot be reached: {}", e.kind())),
    }
}

/// Do the address and the token work?
pub fn check(c: &Music) -> Result<(), String> {
    call(c, "players/all", json!({})).map(|_| ())
}

/// This speaker, as the server knows it: by the address we have there.
fn player(c: &Music) -> Result<String, String> {
    let host = c.url.split("://").last().unwrap_or("").split('/').next().unwrap_or("");
    // connecting a datagram socket sends nothing
    let me = UdpSocket::bind("0.0.0.0:0").and_then(|s| s.connect(host).and_then(|_| s.local_addr())).map_err(|e| format!("The music server cannot be reached: {e}"))?.ip().to_string();
    let all = call(c, "players/all", json!({}))?;
    all.as_array().into_iter().flatten()
        .find(|p| p["available"] == true && p["provider"] == "dlna" && p["device_info"]["identifiers"]["ip_address"] == me.as_str())
        .and_then(|p| p["player_id"].as_str()).map(str::to_string)
        .ok_or_else(|| "音乐服务器还没有发现这台音箱，它每五分钟找一次，过一会儿再试".into())
}

fn title(x: &Value) -> String {
    let by: Vec<&str> = x["artists"].as_array().into_iter().flatten().filter_map(|a| a["name"].as_str()).collect();
    let version = x["version"].as_str().filter(|v| !v.is_empty()).map(|v| format!("（{v}）")).unwrap_or_default();
    format!("{}{version}{}{}", x["name"].as_str().unwrap_or(""), if by.is_empty() { "" } else { " - " }, by.join("、"))
}

/// Begin with the best match. The server takes seconds to start the music; meanwhile the model sees what was found and
/// can still choose another.
pub fn play(c: &Music, a: &Value, wait: bool) -> Result<Value, String> {
    let s = |k: &str| a[k].as_str().unwrap_or("").trim();
    let (mut found, mut uri) = (vec![], s("uri").to_string());
    if uri.is_empty() {
        if s("query").is_empty() {
            return Err("缺少 query".into());
        }
        let kind = if s("kind").is_empty() { "track" } else { s("kind") };
        if !KINDS.contains(&kind) {
            return Err(format!("kind 只能是 {}", KINDS.join("、")));
        }
        let r = call(c, "music/search", json!({"search_query": s("query"), "media_types": [kind], "limit": 5}))?;
        found = r[format!("{kind}s")].as_array().into_iter().flatten().filter(|x| x["uri"].is_string()).take(5)
            .map(|x| json!({"title": title(x), "uri": x["uri"]})).collect();
        uri = found.first().and_then(|x| x["uri"].as_str()).ok_or("没有找到")?.into();
    }
    let later = a["later"] == true;
    let args = json!({"queue_id": player(c)?, "media": uri, "option": if later { "add" } else { "replace" }});
    if wait {
        call(c, "player_queues/play_media", args)?;
    } else {
        let (c, wish) = (c.clone(), WISH.fetch_add(1, Ordering::SeqCst) + 1);
        std::thread::spawn(move || {
            let t = Instant::now();
            let r = call(&c, "player_queues/play_media", args);
            log!("[music] {} ({:.1}s)", r.as_ref().map_or_else(|e| e.as_str(), |_| "ok"), t.elapsed().as_secs_f64());
            if r.is_err() && WISH.load(Ordering::SeqCst) == wish {
                Voice::announce("音乐没能放出来，音乐服务器出了点问题。".into());
            }
        });
    }
    let mut out = json!({"ok": true, if later { "queued" } else { "starting" }: found.first().map_or(json!(uri), |x| x["title"].clone())});
    if found.len() > 1 {
        out["others"] = json!(found[1..]);
    }
    Ok(out)
}

/// What the speaker plays, from lx06-assistant.
fn state() -> Value {
    let ask = || -> std::io::Result<Value> {
        let c = Conn::open("assistant")?;
        c.send(&json!({"op": "status"}))?;
        c.recv(Some(Instant::now() + Duration::from_secs(1)))
    };
    ask().map(|m| m["media"].clone()).unwrap_or_default()
}

/// For the model, when the user begins to speak.
pub fn playing() -> Option<String> {
    let m = state();
    let t = m["title"].as_str().filter(|t| !t.is_empty())?;
    matches!(m["state"].as_str()?, "playing" | "paused").then(|| format!("{t}{}", if m["state"] == "paused" { "（暂停中）" } else { "" }))
}

/// next and previous, if what plays comes from the server: it has the queue, the speaker knows one track ahead at most.
/// None: it does not, or the server fails.
pub fn skip(c: &Music, action: &str) -> Option<()> {
    if !matches!(action, "next" | "previous") || !state()["id"].as_str()?.starts_with("dlna-") {
        return None;
    }
    player(c).and_then(|p| call(c, &format!("player_queues/{action}"), json!({"queue_id": p})))
        .inspect_err(|e| log!("[music] {action}: {e}")).ok().map(|_| ())
}
