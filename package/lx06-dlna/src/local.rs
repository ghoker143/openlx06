//! The speaker's own services: one JSON object per SOCK_SEQPACKET packet (protocols: lx06-assistant/src/turn.c,
//! lx06-miot/src/miot.c).
use serde_json::{json, Value};
use socket2::{Domain, SockAddr, Socket, Type};
use std::io::{self, Read};
use std::time::Duration;

pub struct Conn(Socket);

impl Conn {
    pub fn open(service: &str) -> io::Result<Conn> {
        let run = std::env::var("LX06_RUN").unwrap_or_else(|_| "/run/lx06".into());
        let s = Socket::new(Domain::UNIX, Type::SEQPACKET, None)?;
        s.connect(&SockAddr::unix(format!("{run}/{service}.sock"))?)?;
        s.set_write_timeout(Some(Duration::from_secs(5)))?;
        Ok(Conn(s))
    }

    pub fn send(&self, m: &Value) -> io::Result<()> {
        self.0.send(m.to_string().as_bytes()).map(|_| ())
    }

    pub fn recv(&self, wait: Option<Duration>) -> io::Result<Value> {
        self.0.set_read_timeout(wait)?;
        let mut buf = vec![0u8; 65536];
        match (&self.0).read(&mut buf)? {
            0 => Err(io::ErrorKind::UnexpectedEof.into()),
            n => serde_json::from_slice(&buf[..n]).map_err(io::Error::from),
        }
    }
}

/// One request to lx06-assistant, on a connection of its own.
pub fn assistant(m: Value) -> Result<Value, String> {
    let run = || -> io::Result<Value> {
        let c = Conn::open("assistant")?;
        c.send(&m)?;
        c.recv(Some(Duration::from_secs(5)))
    };
    let r = run().map_err(|e| format!("assistant: {e}"))?;
    if r["ok"] == true { Ok(r) } else { Err(r["error"].as_str().unwrap_or("failed").into()) }
}

fn miot(method: &str, params: Value, seconds: u64) -> Option<Value> {
    let c = Conn::open("miot").ok()?;
    c.send(&json!({"id": 1, "method": method, "params": params})).ok()?;
    for _ in 0..20 {
        let m = c.recv(Some(Duration::from_secs(seconds))).ok()?;
        if m["id"] == 1 && m["method"].is_null() {
            return m.get("result").cloned();
        }
    }
    None
}

pub fn set_speaker(piid: u32, value: Value) -> bool {
    miot("local.device_set", json!({"siid": 2, "piid": piid, "value": value}), 5).is_some()
}

pub fn get_speaker(piid: u32) -> Option<Value> {
    miot("local.device_get", json!({"siid": 2, "piid": piid}), 5).map(|r| r["value"].clone())
}

pub fn name() -> Option<String> {
    let did = miot("local.status", json!({}), 5)?["did"].as_str()?.to_string();
    let r = miot("local.places", json!({"dids": [did]}), 15)?;
    r[0]["name"].as_str().filter(|n| !n.is_empty()).map(str::to_string)
}
