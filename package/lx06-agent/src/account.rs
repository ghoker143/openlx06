//! The Xiaomi account: signing in with a QR code scanned by the Mi Home app (`lx06-agent login`), and trading the
//! long-lived passToken for a new session when the cloud calls the old one expired. Everything is in
//! HOME/micloud.json (0600) and nowhere else. Errors never quote a URL: some of them carry the session.
use crate::config::home;
use base64::{engine::general_purpose::STANDARD as B64, Engine};
use serde::{Deserialize, Serialize};
use serde_json::{json, Value};
use sha1::{Digest, Sha1};
use std::time::{Duration, Instant};

const ACCOUNT: &str = "https://account.xiaomi.com";
const UA: &str = "Android-7.1.1-1.0.0-ONEPLUS A3010-136-{} APP/xiaomi.smarthome APPV/62830";

#[derive(Serialize, Deserialize, Clone, Default)]
#[allow(non_snake_case)]
pub struct Creds {
    pub userId: String,
    pub ssecurity: String,
    pub serviceToken: String,
    /// made up at login, the same ever after
    pub agent_id: String,
    /// missing in files from tools/mi_cloud.py: those cannot be renewed
    #[serde(default)]
    pub passToken: String,
}

impl Creds {
    pub fn load() -> Result<Creds, String> {
        let p = home("micloud.json");
        let s = std::fs::read_to_string(&p).map_err(|e| format!("{}: {e}", p.display()))?;
        serde_json::from_str(&s).map_err(|_| format!("{} cannot be understood.", p.display()))
    }

    pub fn save(&self) -> Result<(), String> {
        let p = home("micloud.json");
        crate::util::write_private(&p, serde_json::to_string(self).unwrap().as_bytes()).map_err(|e| format!("{}: {e}", p.display()))
    }

    pub fn user_agent(&self) -> String {
        UA.replace("{}", &self.agent_id)
    }
}

fn http(seconds: u64) -> ureq::Agent {
    ureq::AgentBuilder::new().redirects(0).timeout(Duration::from_secs(seconds)).build()
}

fn error(what: &str, e: ureq::Error) -> String {
    match e {
        ureq::Error::Status(n, _) => format!("The Xiaomi account ({what}): HTTP {n}"),
        ureq::Error::Transport(t) => format!("The Xiaomi account ({what}): {}", t.kind()),
    }
}

/// Its JSON answers start with "&&&START&&&".
fn json(what: &str, text: &str) -> Result<Value, String> {
    serde_json::from_str(text.trim_start_matches("&&&START&&&")).map_err(|_| format!("The Xiaomi account ({what}): an answer nobody understands"))
}

fn text(v: &Value) -> String {
    v.as_str().map_or_else(|| if v.is_null() { String::new() } else { v.to_string() }, str::to_string)
}

fn cookie(r: &ureq::Response, name: &str) -> Option<String> {
    r.all("set-cookie").into_iter().filter_map(|c| c.strip_prefix(name)?.strip_prefix('=')?.split(';').next())
        .map(str::trim).find(|v| !v.is_empty() && *v != "EXPIRED").map(str::to_string)
}

/// Follow the address the account gave us to the service's session token.
fn service_token(ua: &str, location: &str) -> Result<String, String> {
    let mut url = location.to_string();
    for _ in 0..5 {
        let r = http(15).get(&url).set("User-Agent", ua).call().map_err(|e| error("sts", e))?;
        if let Some(t) = cookie(&r, "serviceToken") {
            return Ok(t);
        }
        match r.header("location") {
            Some(l) if l.starts_with("http") => url = l.to_string(),
            _ => break,
        }
    }
    Err("The Xiaomi account (sts): no session given".into())
}

/// A new session for the passToken.
fn renew_at(base: &str, c: &Creds) -> Result<Creds, String> {
    let r = http(15).get(&format!("{base}/pass/serviceLogin?sid=xiaomiio&_json=true"))
        .set("User-Agent", &c.user_agent())
        .set("Cookie", &format!("userId={}; passToken={}; deviceId={}", c.userId, c.passToken, c.agent_id))
        .call().map_err(|e| error("renewal", e))?;
    let pass = cookie(&r, "passToken");
    let v = json("renewal", &r.into_string().map_err(|_| "The Xiaomi account (renewal): interrupted")?)?;
    let (ssecurity, location) = (text(&v["ssecurity"]), text(&v["location"]));
    if v["code"] != 0 || ssecurity.is_empty() || location.is_empty() {
        return Err(format!("{DENIED} ({})", v["code"]));
    }
    let sign = B64.encode(Sha1::digest(format!("nonce={}&{ssecurity}", text(&v["nonce"]))));
    let sign = sign.replace('+', "%2B").replace('/', "%2F").replace('=', "%3D");
    let sep = if location.contains('?') { '&' } else { '?' };
    let token = service_token(&c.user_agent(), &format!("{location}{sep}clientSign={sign}"))?;
    let pass = pass.or(v["passToken"].as_str().filter(|p| !p.is_empty()).map(str::to_string)).unwrap_or(c.passToken.clone());
    Ok(Creds { ssecurity, serviceToken: token, passToken: pass, ..c.clone() })
}

const DENIED: &str = "The Mi Home sign-in has expired. Sign in again on the web page or with lx06-agent login";

/// `old` has expired: the session another thread or a new login has put in its place, or else a renewed one.
/// A refusal is remembered for an hour, not to knock on the account's door with every request.
pub fn renew(old: &Creds) -> Result<Creds, String> {
    static REFUSED: std::sync::Mutex<Option<(String, Instant)>> = std::sync::Mutex::new(None);
    let mut refused = REFUSED.lock().unwrap();
    let c = Creds::load()?;
    if c.serviceToken != old.serviceToken {
        return Ok(c);
    }
    let again = refused.as_ref().is_some_and(|(p, t)| *p == c.passToken && t.elapsed() < Duration::from_secs(3600));
    if c.passToken.is_empty() || again {
        return Err(DENIED.into());
    }
    match renew_at(ACCOUNT, &c) {
        Ok(new) => {
            new.save()?;
            crate::log!("[cloud] session renewed");
            Ok(new)
        }
        Err(e) => {
            if e.starts_with(DENIED) {
                *refused = Some((c.passToken, Instant::now()));
            }
            Err(e)
        }
    }
}

/// A sign-in that waits for the phone.
pub struct Pending {
    c: Creds,
    /// for the QR code
    pub url: String,
    poll: String,
    pub until: i64,
}

pub fn begin() -> Result<Pending, String> {
    // the same device again, if there was one
    let agent_id = Creds::load().map(|c| c.agent_id)
        .unwrap_or_else(|_| crate::util::random_bytes(8).iter().map(|b| format!("{b:02X}")).collect());
    let c = Creds { agent_id, ..Default::default() };
    let ua = c.user_agent();
    let r = http(15).get(&format!("{}/longPolling/loginUrl", std::env::var("LX06_MI_ACCOUNT").unwrap_or_else(|_| ACCOUNT.into())))
        .query("_qrsize", "480").query("qs", "%3Fsid%3Dxiaomiio%26_json%3Dtrue").query("callback", "https://sts.api.io.mi.com/sts")
        .query("_hasLogo", "false").query("sid", "xiaomiio").query("serviceParam", "").query("_locale", "zh_CN")
        .query("_dc", &(crate::util::now_secs() * 1000).to_string())
        .set("User-Agent", &ua).call().map_err(|e| error("sign-in", e))?;
    let v = json("sign-in", &r.into_string().map_err(|_| "The Xiaomi account (sign-in): interrupted")?)?;
    let (url, poll) = (text(&v["loginUrl"]), text(&v["lp"]));
    if url.is_empty() || poll.is_empty() {
        return Err("The Xiaomi account (sign-in): no QR code given".into());
    }
    Ok(Pending { c, url, poll, until: crate::util::now_secs() + v["timeout"].as_i64().unwrap_or(300) })
}

/// Until it has been scanned and confirmed, or nobody wants it any more.
pub fn finish(p: Pending, wanted: impl Fn() -> bool) -> Result<Creds, String> {
    let Pending { mut c, poll, until, .. } = p;
    let ua = c.user_agent();
    let v = loop {
        if crate::util::now_secs() >= until || !wanted() {
            return Err("The QR code has expired. Sign in again.".into());
        }
        match http(60).get(&poll).set("User-Agent", &ua).call() {
            Ok(r) => {
                let v = r.into_string().ok().and_then(|t| json("sign-in", &t).ok()).unwrap_or_default();
                if v["ssecurity"].is_string() {
                    break v;
                }
                std::thread::sleep(Duration::from_secs(1));
            }
            // it answers when something happens, and hangs until then
            Err(_) => std::thread::sleep(Duration::from_secs(1)),
        }
    };
    (c.userId, c.ssecurity, c.passToken) = (text(&v["userId"]), text(&v["ssecurity"]), text(&v["passToken"]));
    c.serviceToken = service_token(&ua, &text(&v["location"]))?;
    if wanted() { c.save().map(|_| c) } else { Err("There is a new QR code.".into()) }
}

/// Show a QR code and wait.
pub fn login() -> Result<(), String> {
    let p = begin()?;
    println!("用米家或小米账号 App 扫码，并在手机上确认：\n{}{}", qr(&p.url)?, p.url);
    let c = finish(p, || true)?;
    println!("登录成功{}", if c.passToken.is_empty() { "，但没有拿到 passToken，不能自动续期" } else { "" });
    Ok(())
}

/// The sign-in of the web page: which one it is, and how it stands.
static LOGIN: std::sync::Mutex<(u64, Value)> = std::sync::Mutex::new((0, Value::Null));

/// Begin anew; the QR code as rows of 0 and 1.
pub fn web_login() -> Result<Value, String> {
    let p = begin()?;
    let q = qrcodegen::QrCode::encode_text(&p.url, qrcodegen::QrCodeEcc::Medium).map_err(|_| "Too much for a QR code.")?;
    let rows: Vec<String> = (0..q.size()).map(|y| (0..q.size()).map(|x| if q.get_module(x, y) { '1' } else { '0' }).collect()).collect();
    let state = json!({"state": "waiting", "qr": rows, "until": p.until});
    let mine = {
        let mut l = LOGIN.lock().unwrap();
        *l = (l.0 + 1, state.clone());
        l.0
    };
    std::thread::spawn(move || {
        let r = finish(p, || LOGIN.lock().unwrap().0 == mine);
        crate::log!("[account] sign-in on the web page: {}", r.as_ref().map_or_else(|e| e.as_str(), |_| "ok"));
        let mut l = LOGIN.lock().unwrap();
        if l.0 == mine {
            l.1 = match r {
                Ok(_) => json!({"state": "done"}),
                Err(e) => json!({"state": "failed", "error": e}),
            };
        }
    });
    Ok(state)
}

pub fn web_login_state() -> Value {
    LOGIN.lock().unwrap().1.clone()
}

/// Who is signed in, without giving anything away.
pub fn shown() -> Value {
    match Creds::load() {
        Ok(c) => {
            let tail: String = c.userId.chars().skip(c.userId.chars().count().saturating_sub(3)).collect();
            let since = std::fs::metadata(home("micloud.json")).and_then(|m| m.modified()).ok().and_then(|t| t.duration_since(std::time::UNIX_EPOCH).ok()).map(|d| d.as_secs());
            json!({"signed_in": true, "user": format!("…{tail}"), "renews": !c.passToken.is_empty(), "since": since})
        }
        Err(_) => json!({"signed_in": false}),
    }
}

/// Two modules per character, dark on light whatever the terminal's colours.
fn qr(data: &str) -> Result<String, String> {
    let q = qrcodegen::QrCode::encode_text(data, qrcodegen::QrCodeEcc::Low).map_err(|_| "Too much for a QR code.")?;
    let n = q.size() + 2;
    let mut out = String::new();
    for y in (-2..n).step_by(2) {
        out += "\x1b[30;47m";
        for x in -2..n {
            out += match (q.get_module(x, y), q.get_module(x, y + 1)) {
                (true, true) => "█",
                (true, false) => "▀",
                (false, true) => "▄",
                _ => " ",
            };
        }
        out += "\x1b[0m\n";
    }
    Ok(out)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::io::{Read, Write};

    /// Answers one request per reply; returns what was asked.
    fn server(replies: Vec<(&'static str, &'static str)>) -> (String, std::thread::JoinHandle<Vec<String>>) {
        let l = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let base = format!("http://{}", l.local_addr().unwrap());
        let me = base.clone();
        let t = std::thread::spawn(move || replies.into_iter().map(|(head, body)| {
            let (mut s, _) = l.accept().unwrap();
            let mut b = vec![];
            while !b.ends_with(b"\r\n\r\n") {
                let mut c = [0];
                s.read_exact(&mut c).unwrap();
                b.push(c[0]);
            }
            let (head, body) = (head.replace("BASE", &me), body.replace("BASE", &me));
            write!(s, "HTTP/1.1 {head}\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{body}", body.len()).unwrap();
            String::from_utf8(b).unwrap()
        }).collect());
        (base, t)
    }

    fn old() -> Creds {
        Creds { userId: "5".into(), ssecurity: "a".into(), serviceToken: "old".into(), agent_id: "ID".into(), passToken: "P1".into() }
    }

    #[test]
    fn trades_the_pass_token_for_a_session() {
        let (base, t) = server(vec![
            ("200 OK\r\nSet-Cookie: passToken=P2; Path=/", r#"&&&START&&&{"code":0,"ssecurity":"c2Vj","nonce":7159211683125234688,"location":"BASE/sts?d=1"}"#),
            ("302 Found\r\nLocation: BASE/next", ""),
            ("200 OK\r\nSet-Cookie: serviceToken=EXPIRED\r\nSet-Cookie: serviceToken=new/+=; Path=/", "ok")]);
        // an expired cookie does not count, whichever comes first
        let c = renew_at(&base, &old()).unwrap_or_else(|e| panic!("{e}"));
        assert_eq!((c.ssecurity.as_str(), c.serviceToken.as_str(), c.passToken.as_str(), c.userId.as_str()), ("c2Vj", "new/+=", "P2", "5"));
        let asked = t.join().unwrap();
        assert!(asked[0].starts_with("GET /pass/serviceLogin?sid=xiaomiio&_json=true ") && asked[0].contains("userId=5; passToken=P1; deviceId=ID"));
        let sign = B64.encode(Sha1::digest("nonce=7159211683125234688&c2Vj")).replace('+', "%2B").replace('/', "%2F").replace('=', "%3D");
        assert!(asked[1].starts_with(&format!("GET /sts?d=1&clientSign={sign} ")), "{}", asked[1]);
    }

    #[test]
    fn a_refused_pass_token_needs_a_new_login() {
        let (base, _t) = server(vec![("200 OK", r#"&&&START&&&{"code":70016,"location":"BASE/login?secret=1"}"#)]);
        let e = renew_at(&base, &old()).err().unwrap();
        assert!(e.starts_with(DENIED) && !e.contains("secret"), "{e}");
    }

    #[test]
    fn draws_a_code() {
        let q = qr("https://account.xiaomi.com/longPolling/login?ticket=1").unwrap();
        assert!(q.lines().count() > 14 && q.contains('█'));
    }
}
