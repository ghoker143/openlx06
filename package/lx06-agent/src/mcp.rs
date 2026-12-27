//! The speaker's tools for other agents: an MCP server (streamable HTTP, POST /mcp) for the clients named in
//! agent.toml or on the web page (HOME/mcp.json, only the hashes of their tokens). Without clients nothing listens. The calls are carried out by the brain, one at a time, between
//! what the user says; every answer is a single JSON object, there are no sessions and no streams.
use crate::brain;
use crate::config::{home, Mcp};
use crate::log;
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use sha2::{Digest, Sha256};
use std::io::{Read, Write};
use std::net::TcpListener;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::mpsc::{self, Sender};
use std::sync::{Arc, Mutex};
use std::time::Duration;

const VERSIONS: [&str; 3] = ["2025-11-25", "2025-06-18", "2025-03-26"];
const MAX_HEAD: usize = 8 * 1024;
const MAX_BODY: usize = 64 * 1024;
const MAX_CONNECTIONS: usize = 8;
const SHORTEST_TOKEN: usize = 20;

const INSTRUCTIONS: &str = "家里的小爱音箱：设备、红外遥控、闹钟、自动任务、播报和播放控制。先用 devices 取设备清单和编号，再用 get、set、do。门锁和摄像头只能读。";

/// One tool call; the answer is (result, is it an error).
pub struct Request {
    pub tool: String,
    pub args: Value,
    pub answer: Sender<(Value, bool)>,
}

#[derive(Serialize, Deserialize, Clone)]
struct Client {
    name: String,
    /// SHA-256 of the token: it is random, nothing slower is needed
    hash: String,
    #[serde(default)]
    created: i64,
    #[serde(default)]
    used: i64,
    /// from agent.toml
    #[serde(skip)]
    fixed: bool,
}

/// Who may come in. Changes count at once.
pub struct Clients(Mutex<Vec<Client>>);

fn hash(token: &str) -> String {
    Sha256::digest(token).iter().map(|b| format!("{b:02x}")).collect()
}

impl Clients {
    pub fn load(conf: &Mcp) -> Arc<Clients> {
        let mut all: Vec<Client> = crate::util::load_json(&home("mcp.json"));
        for (name, token) in &conf.clients {
            if token.len() < SHORTEST_TOKEN {
                log!("[mcp] {name:?} stays out: its token is shorter than {SHORTEST_TOKEN} characters");
                continue;
            }
            all.retain(|c| c.name != *name);
            all.push(Client { name: name.clone(), hash: hash(token), created: 0, used: 0, fixed: true });
        }
        Arc::new(Clients(Mutex::new(all)))
    }

    fn save(all: &[Client]) -> Result<(), String> {
        let ours: Vec<&Client> = all.iter().filter(|c| !c.fixed).collect();
        crate::util::write_private(&home("mcp.json"), json!(ours).to_string().as_bytes()).map_err(|e| format!("Could not be written: {e}"))
    }

    pub fn is_empty(&self) -> bool {
        self.0.lock().unwrap().is_empty()
    }

    pub fn shown(&self) -> Value {
        self.0.lock().unwrap().iter().map(|c| json!({"name": c.name, "created": c.created, "used": c.used, "fixed": c.fixed})).collect()
    }

    /// The token, which nobody can ask for again.
    pub fn add(&self, name: &str) -> Result<String, String> {
        let name = name.trim();
        if name.is_empty() || name.chars().count() > 40 || name.chars().any(char::is_control) {
            return Err("The name must have 1–40 characters.".into());
        }
        let mut all = self.0.lock().unwrap();
        if all.len() >= 20 {
            return Err("Too many tokens. Revoke one first.".into());
        }
        if all.iter().any(|c| c.name == name) {
            return Err("There is a token of that name already.".into());
        }
        let token: String = crate::util::random_bytes(24).iter().map(|b| format!("{b:02x}")).collect();
        all.push(Client { name: name.into(), hash: hash(&token), created: crate::util::now_secs(), used: 0, fixed: false });
        if let Err(e) = Self::save(&all) {
            all.pop();
            return Err(e);
        }
        Ok(token)
    }

    pub fn revoke(&self, name: &str) -> Result<(), String> {
        let mut all = self.0.lock().unwrap();
        let i = all.iter().position(|c| c.name == name).ok_or("There is no such token.")?;
        if all[i].fixed {
            let old = std::fs::read_to_string(home("agent.toml")).map_err(|e| e.to_string())?;
            if let Some(new) = crate::config::drop_client(&old, name) {
                crate::util::write_private(&home("agent.toml"), new.as_bytes()).map_err(|e| format!("Could not be written: {e}"))?;
            }
            all.remove(i);
            return Ok(());
        }
        let c = all.remove(i);
        Self::save(&all).inspect_err(|_| all.push(c)) // or it would be back after the next start
    }

    fn who(&self, token: &str) -> Option<String> {
        let (h, now) = (hash(token), crate::util::now_secs());
        let mut all = self.0.lock().unwrap();
        let c = all.iter_mut().find(|c| c.hash == h)?;
        let (name, late) = (c.name.clone(), now - c.used > 3600);
        c.used = now;
        // once an hour is exact enough for the flash
        if late && !c.fixed {
            let _ = Self::save(&all);
        }
        Some(name)
    }
}

pub fn start<T: From<Request> + Send + 'static>(listen: String, clients: Arc<Clients>, tx: Sender<T>) {
    std::thread::spawn(move || {
        while clients.is_empty() {
            std::thread::sleep(Duration::from_secs(1));
        }
        let listener = loop {
            match TcpListener::bind(&listen) {
                Ok(l) => break l,
                Err(e) => log!("[mcp] {listen}: {e}"),
            }
            std::thread::sleep(Duration::from_secs(30));
        };
        log!("[mcp] on {listen}");
        let busy = Arc::new(AtomicUsize::new(0));
        for s in listener.incoming() {
            // no descriptor left, for example: not the end of it
            let Ok(mut s) = s else { std::thread::sleep(Duration::from_millis(100)); continue };
            if busy.fetch_add(1, Ordering::SeqCst) >= MAX_CONNECTIONS {
                busy.fetch_sub(1, Ordering::SeqCst);
                continue;
            }
            let (clients, busy, tx) = (clients.clone(), busy.clone(), tx.clone());
            std::thread::spawn(move || {
                let _ = s.set_read_timeout(Some(Duration::from_secs(5)));
                let _ = s.set_write_timeout(Some(Duration::from_secs(5)));
                let (status, body) = match request(&mut s, &clients) {
                    Ok((client, body)) => reply(&body, |tool, args| call(&tx, &client, tool, args)),
                    Err(status) => (status, None),
                };
                let body = body.map(|b| b.to_string()).unwrap_or_default();
                let _ = write!(s, "HTTP/1.1 {status}\r\ncontent-type: application/json\r\ncontent-length: {}\r\nconnection: close\r\n\r\n{body}", body.len());
                // closing with something unread resets the connection, and a refused client never sees why
                let _ = s.shutdown(std::net::Shutdown::Write);
                let _ = s.set_read_timeout(Some(Duration::from_millis(500)));
                let mut rest = [0; 4096];
                for _ in 0..16 {
                    if !matches!(s.read(&mut rest), Ok(n) if n > 0) {
                        break;
                    }
                }
                busy.fetch_sub(1, Ordering::SeqCst);
            });
        }
    });
}

/// Read one HTTP request; (the client's name, the body), or the status to refuse it with.
fn request(s: &mut (impl Read + ?Sized), clients: &Clients) -> Result<(String, Vec<u8>), &'static str> {
    const BAD: &str = "400 Bad Request";
    let mut data = vec![];
    let mut buf = [0; 4096];
    let head = loop {
        if let Some(n) = data.windows(4).position(|w| w == b"\r\n\r\n") {
            break n;
        }
        if data.len() > MAX_HEAD {
            return Err("431 Request Header Fields Too Large");
        }
        match s.read(&mut buf) {
            Ok(n) if n > 0 => data.extend_from_slice(&buf[..n]),
            _ => return Err(BAD),
        }
    };
    let mut body = data.split_off(head + 4);
    let text = std::str::from_utf8(&data).map_err(|_| BAD)?;
    let mut lines = text.split("\r\n");
    let mut first = lines.next().unwrap_or("").split(' ');
    let (method, path) = (first.next().unwrap_or(""), first.next().unwrap_or(""));
    let headers: Vec<(String, &str)> = lines.filter_map(|l| l.split_once(':')).map(|(k, v)| (k.to_ascii_lowercase(), v.trim())).collect();
    let header = |k: &str| headers.iter().find(|(n, _)| n == k).map(|(_, v)| *v);
    let token = header("authorization").and_then(|a| a.split_once(' ')).filter(|(k, _)| k.eq_ignore_ascii_case("bearer")).map_or("", |(_, t)| t.trim());
    let Some(client) = clients.who(token) else {
        std::thread::sleep(Duration::from_millis(500)); // guessing is slow
        return Err("401 Unauthorized\r\nwww-authenticate: Bearer");
    };
    // only browsers send it, and a web page has no business here (DNS rebinding)
    if header("origin").is_some() {
        return Err("403 Forbidden");
    }
    if path.split('?').next() != Some("/mcp") {
        return Err("404 Not Found");
    }
    if method != "POST" {
        return Err("405 Method Not Allowed\r\nallow: POST");
    }
    let len: usize = header("content-length").ok_or("411 Length Required")?.parse().map_err(|_| BAD)?;
    if len > MAX_BODY {
        return Err("413 Content Too Large");
    }
    while body.len() < len {
        match s.read(&mut buf) {
            Ok(n) if n > 0 => body.extend_from_slice(&buf[..n]),
            _ => return Err(BAD),
        }
    }
    body.truncate(len);
    Ok((client, body))
}

fn call<T: From<Request>>(tx: &Sender<T>, client: &str, tool: &str, args: Value) -> (Value, bool) {
    let (answer, rx) = mpsc::channel();
    log!("[mcp] {client}: {tool}");
    let _ = tx.send(Request { tool: tool.into(), args, answer }.into());
    // it may have to wait for the end of an answer to the user
    rx.recv_timeout(Duration::from_secs(90)).unwrap_or_else(|_| (json!({"error": "音箱正忙，没有等到结果；操作可能稍后仍会执行"}), true))
}

/// One JSON-RPC message; (HTTP status, answer).
fn reply(body: &[u8], call: impl Fn(&str, Value) -> (Value, bool)) -> (&'static str, Option<Value>) {
    const OK: &str = "200 OK";
    let error = |id: &Value, code: i64, message: &str| (OK, Some(json!({"jsonrpc": "2.0", "id": id, "error": {"code": code, "message": message}})));
    let m: Value = match serde_json::from_slice(body) {
        Ok(m) => m,
        Err(_) => return error(&Value::Null, -32700, "not JSON"),
    };
    let Some(method) = m["method"].as_str() else {
        // an answer to us, who never ask; or a batch, which is no longer part of the protocol
        return if m.is_object() && m.get("id").is_some() { ("202 Accepted", None) } else { error(&Value::Null, -32600, "one request at a time") };
    };
    let Some(id) = m.get("id").filter(|id| id.is_string() || id.is_number()) else { return ("202 Accepted", None) };
    let result = match method {
        "initialize" => {
            let wanted = m["params"]["protocolVersion"].as_str().unwrap_or("");
            json!({"protocolVersion": VERSIONS.iter().find(|v| **v == wanted).unwrap_or(&VERSIONS[0]),
                   "capabilities": {"tools": {}}, "instructions": INSTRUCTIONS,
                   "serverInfo": {"name": "lx06", "version": env!("CARGO_PKG_VERSION")}})
        }
        "ping" => json!({}),
        "tools/list" => json!({"tools": brain::shared_tools().iter().map(|t| {
            json!({"name": t.name, "description": t.description, "inputSchema": t.parameters})
        }).collect::<Vec<_>>()}),
        "tools/call" => {
            let name = m["params"]["name"].as_str().unwrap_or("");
            if !brain::shared_tools().iter().any(|t| t.name == name) {
                return error(id, -32602, "unknown tool");
            }
            let args = match m["params"].get("arguments") {
                None | Some(Value::Null) => json!({}),
                Some(a) if a.is_object() => a.clone(),
                _ => return error(id, -32602, "arguments must be an object"),
            };
            let (out, is_error) = call(name, args);
            let text = out.as_str().map_or_else(|| out.to_string(), str::to_string);
            json!({"content": [{"type": "text", "text": text}], "isError": is_error})
        }
        _ => return error(id, -32601, "method not found"),
    };
    (OK, Some(json!({"jsonrpc": "2.0", "id": id, "result": result})))
}

#[cfg(test)]
mod tests {
    use super::*;

    const TOKEN: &str = "0123456789abcdef0123";

    fn clients() -> Arc<Clients> {
        Clients::load(&Mcp { listen: String::new(), clients: [("pc".to_string(), TOKEN.to_string())].into() })
    }

    #[test]
    fn tokens_come_and_go() {
        let _home = crate::util::test_home();
        let c = clients();
        let token = c.add("笔记本").unwrap();
        assert!(c.add("笔记本").is_err() && c.add(" ").is_err());
        assert_eq!(c.who(&token).as_deref(), Some("笔记本"));
        assert!(!std::fs::read_to_string(home("mcp.json")).unwrap().contains(&token) && !c.shown().to_string().contains(&hash(&token)));
        assert_eq!(clients().who(&token).as_deref(), Some("笔记本"), "after a restart");
        c.revoke("笔记本").unwrap();
        assert!(c.who(&token).is_none() && clients().who(&token).is_none() && c.revoke("笔记本").is_err());
        assert_eq!(c.who(TOKEN).as_deref(), Some("pc"));
    }

    fn ask(head: &str, body: &str) -> Result<(String, Vec<u8>), &'static str> {
        request(&mut format!("{head}\r\ncontent-length: {}\r\n\r\n{body}", body.len()).as_bytes(), &clients())
    }

    #[test]
    fn only_known_clients_get_in() {
        let _home = crate::util::test_home();
        let auth = format!("Authorization: Bearer {TOKEN}");
        assert_eq!(ask(&format!("POST /mcp HTTP/1.1\r\n{auth}"), "{}"), Ok(("pc".into(), b"{}".to_vec())));
        for (head, status) in [("POST /mcp HTTP/1.1".to_string(), "401"), ("POST /mcp HTTP/1.1\r\nAuthorization: Bearer ".into(), "401"),
                               (format!("POST /mcp HTTP/1.1\r\n{auth}4"), "401"), (format!("GET /mcp HTTP/1.1\r\n{auth}"), "405"),
                               (format!("POST / HTTP/1.1\r\n{auth}"), "404"), (format!("POST /mcp HTTP/1.1\r\n{auth}\r\nOrigin: http://x"), "403")] {
            assert!(ask(&head, "{}").unwrap_err().starts_with(status), "{head}");
        }
        assert!(ask(&format!("POST /mcp HTTP/1.1\r\n{auth}"), &" ".repeat(MAX_BODY + 1)).unwrap_err().starts_with("413"));
        assert!(request(&mut "x".repeat(MAX_HEAD * 2).as_bytes(), &clients()).unwrap_err().starts_with("431"));
    }

    #[test]
    fn speaks_the_protocol() {
        let r = |m: Value| reply(m.to_string().as_bytes(), |tool, args| (json!([tool, args]), false));
        let version = |v: &str| r(json!({"id": 1, "method": "initialize", "params": {"protocolVersion": v}})).1.unwrap()["result"]["protocolVersion"].clone();
        assert_eq!((version("2025-06-18"), version("1999")), (json!("2025-06-18"), json!(VERSIONS[0])));
        assert_eq!(r(json!({"method": "notifications/initialized"})), ("202 Accepted", None));
        assert_eq!(r(json!({"id": "a", "method": "nonsense"})).1.unwrap()["error"]["code"], -32601);
        assert_eq!(r(json!([{"id": 1, "method": "ping"}])).1.unwrap()["error"]["code"], -32600);
        assert_eq!(reply(b"{", |_, _| unreachable!()).1.unwrap()["error"]["code"], -32700);
        let run = |name: &str| r(json!({"id": 2, "method": "tools/call", "params": {"name": name}})).1.unwrap();
        assert_eq!(run("list_alarms")["result"], json!({"content": [{"type": "text", "text": "[\"list_alarms\",{}]"}], "isError": false}));
        assert_eq!(run("remember")["error"]["code"], -32602);
    }
}
