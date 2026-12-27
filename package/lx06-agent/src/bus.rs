//! The speaker's local services: one JSON object per SOCK_SEQPACKET packet, one socket per service.
use serde_json::{json, Value};
use socket2::{Domain, SockAddr, Socket, Type};
use std::io::{self, Read};
use std::time::{Duration, Instant};

const MAX_PACKET: usize = 256 * 1024;

pub struct Conn(Socket);

impl Conn {
    /// `service` is the socket's name: "assistant", "miot" or "alarm".
    pub fn open(service: &str) -> io::Result<Conn> {
        let s = Socket::new(Domain::UNIX, Type::SEQPACKET, None)?;
        s.connect(&SockAddr::unix(crate::config::socket(service))?)?;
        s.set_write_timeout(Some(Duration::from_secs(5)))?;
        Ok(Conn(s))
    }

    pub fn send(&self, m: &Value) -> io::Result<()> {
        self.0.send(m.to_string().as_bytes()).map(|_| ())
    }

    /// The next packet, waiting at most until `deadline` (None: forever).
    pub fn recv(&self, deadline: Option<Instant>) -> io::Result<Value> {
        let left = match deadline {
            Some(d) => Some(d.checked_duration_since(Instant::now()).filter(|t| !t.is_zero()).ok_or(io::ErrorKind::TimedOut)?),
            None => None,
        };
        self.0.set_read_timeout(left)?;
        let mut buf = vec![0u8; MAX_PACKET];
        match (&self.0).read(&mut buf)? {
            0 => Err(io::ErrorKind::UnexpectedEof.into()),
            n => serde_json::from_slice(&buf[..n]).map_err(io::Error::from),
        }
    }
}

/// One request to lx06-miot. A connection per request: nothing to keep alive, and the broadcasts the
/// service sends to connected clients never pile up.
pub fn miot(method: &str, params: Value) -> Result<Value, String> {
    let run = || -> io::Result<Value> {
        let c = Conn::open("miot")?;
        c.send(&json!({"id": 1, "method": method, "params": params}))?;
        let end = Instant::now() + Duration::from_secs(12);
        loop {
            let m = c.recv(Some(end))?;
            if m["id"] == 1 && m["method"].is_null() {
                return Ok(m);
            }
        }
    };
    let m = run().map_err(|e| format!("设备服务: {e}"))?;
    match m.get("error") {
        Some(e) => Err(format!("设备服务: {e}")),
        None => Ok(m["result"].clone()),
    }
}

/// One request to lx06-assistant that concerns no turn. Its errors are for the web page.
pub fn assistant(request: Value, seconds: u64) -> Result<Value, String> {
    let run = || -> io::Result<Value> {
        let c = Conn::open("assistant")?;
        c.send(&request)?;
        c.recv(Some(Instant::now() + Duration::from_secs(seconds)))
    };
    let m = run().map_err(|e| format!("The voice service: {e}"))?;
    if m["ok"] == true { Ok(m) } else { Err(m["error"].as_str().unwrap_or("failed").into()) }
}

/// One request to lx06-alarm.
pub fn alarm(request: Value) -> Result<Value, String> {
    let run = || -> io::Result<Value> {
        let c = Conn::open("alarm")?;
        c.send(&request)?;
        c.recv(Some(Instant::now() + Duration::from_secs(5)))
    };
    let m = run().map_err(|e| format!("闹钟服务: {e}"))?;
    if m["ok"] == true { Ok(m) } else { Err(format!("闹钟服务: {}", m["error"].as_str().unwrap_or("失败"))) }
}

/// The Bluetooth speaker (lx06-bt, by the methods the Mi Home app uses).
pub fn bluetooth(action: &str, device: &str) -> Result<Value, String> {
    let call = |method: &str, params: Value| -> Result<Value, String> {
        let r = miot(&format!("ubus.mibt.{method}"), params)?;
        if r["code"] != 0 {
            return Err("蓝牙服务没有照做".into());
        }
        Ok(r["info"].as_str().and_then(|s| serde_json::from_str(s).ok()).unwrap_or_default())
    };
    let devices = || -> Result<(Value, Vec<Value>), String> {
        let s = call("status", json!({"btmode": "classic"}))?;
        let d = s["devices_list"].as_array().cloned().unwrap_or_default();
        Ok((s, d))
    };
    // a paired phone by (part of) its name; without a name the only one
    let mac = || -> Result<Value, String> {
        let (_, all) = devices()?;
        let want = device.trim().to_lowercase();
        let hits: Vec<&Value> = all.iter().filter(|d| d["name"].as_str().unwrap_or("").to_lowercase().contains(&want)).collect();
        match hits[..] {
            [d] => Ok(d["bdaddr"].clone()),
            _ => Err(format!("要指明是哪一台，已配对：{}", all.iter().filter_map(|d| d["name"].as_str()).collect::<Vec<_>>().join("、"))),
        }
    };
    match action {
        "status" => {
            let (s, all) = devices()?;
            let all: Vec<Value> = all.iter().map(|d| json!({"name": d["name"], "connected": d["connect"] == "true"})).collect();
            return Ok(json!({"on": s["connect"] == 1, "discoverable": s["discover"] == 1, "playing": s["playing"] == 1, "paired": all}));
        }
        "on" => call("enable", json!({"btmode": "classic", "connect": 1}))?,
        "off" => call("enable", json!({"btmode": "classic", "connect": 0}))?,
        "pair" => call("enable", json!({"btmode": "classic", "action": "open"}))?,
        "disconnect" => call("disconnect", json!({}))?,
        "forget" if device.trim().is_empty() => return Err("要指明忘记哪一台".into()),
        "forget" => call("unpair", json!({"mac": mac()?}))?,
        "connect" => {
            let mac = mac()?;
            call("connect", json!({"mac": mac}))?;
            // answered at once; the phone may be away
            let end = Instant::now() + Duration::from_secs(10);
            while !devices()?.1.iter().any(|d| d["bdaddr"] == mac && d["connect"] == "true") {
                if Instant::now() >= end {
                    return Err("没有连上，手机可能不在附近或关了蓝牙".into());
                }
                std::thread::sleep(Duration::from_millis(300));
            }
            Value::Null
        }
        _ => return Err(format!("未知操作 {action}")),
    };
    Ok(json!({"ok": true}))
}
