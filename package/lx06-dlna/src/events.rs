//! GENA: control points subscribe to a service and get its state variables whenever they change.
use crate::log;
use std::io::{Read, Write};
use std::net::{IpAddr, SocketAddr, TcpStream};
use std::sync::mpsc::{self, Sender};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

/// Short: a control point only finds out that we were restarted, and forgot it, when it renews.
pub const LEASE: u64 = 180;
const MOST: usize = 16;

struct Subscriber {
    sid: String,
    service: String,
    to: SocketAddr,
    path: String,
    seq: u32,
    until: Instant,
}

pub struct Events {
    list: Mutex<Vec<Subscriber>>,
    count: Mutex<u64>,
    queue: Mutex<Sender<(String, Option<String>, String)>>,
}

impl Events {
    pub fn start() -> Arc<Events> {
        let (tx, rx) = mpsc::channel::<(String, Option<String>, String)>();
        let e = Arc::new(Events { list: Default::default(), count: Default::default(), queue: Mutex::new(tx) });
        let me = e.clone();
        // one thread: every subscriber sees the changes in order
        std::thread::spawn(move || {
            for (service, only, body) in rx {
                let now = Instant::now();
                let due: Vec<_> = {
                    let mut l = me.list.lock().unwrap();
                    l.retain(|s| s.until > now);
                    l.iter_mut().filter(|s| s.service == service && only.as_ref().map_or(true, |o| *o == s.sid)).map(|s| {
                        let n = s.seq;
                        s.seq = s.seq.checked_add(1).unwrap_or(1);
                        (s.sid.clone(), s.to, s.path.clone(), n)
                    }).collect()
                };
                for (sid, to, path, n) in due {
                    if let Err(e) = notify(&sid, to, &path, n, &body) {
                        log!("subscriber {to} is gone: {e}");
                        me.list.lock().unwrap().retain(|s| s.sid != sid);
                    }
                }
            }
        });
        e
    }

    /// `body`: a propertyset. `only`: the one new subscriber.
    pub fn send(&self, service: &str, only: Option<String>, body: String) {
        let _ = self.queue.lock().unwrap().send((service.into(), only, body));
    }

    /// Returns the subscription's id. Only the caller itself can be called back (CVE-2020-12695).
    pub fn subscribe(&self, service: &str, callback: &str, from: IpAddr) -> Option<String> {
        let url = callback.split(['<', '>']).find(|u| u.starts_with("http://"))?;
        let (host, path) = url[7..].split_once('/').unwrap_or((&url[7..], ""));
        let to: SocketAddr = host.parse().or_else(|_| format!("{host}:80").parse()).ok()?;
        if to.ip() != from || path.contains(|c: char| c.is_control() || c == ' ') {
            return None;
        }
        let n = { let mut c = self.count.lock().unwrap(); *c += 1; *c };
        let t = std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_nanos() as u64);
        let sid = format!("uuid:{:08x}-{:04x}-4{:03x}-8000-{n:012x}", t >> 32, t >> 16 & 0xffff, t & 0xfff);
        let mut l = self.list.lock().unwrap();
        l.retain(|s| s.until > Instant::now());
        if l.len() >= MOST {
            return None;
        }
        l.push(Subscriber { sid: sid.clone(), service: service.into(), to, path: format!("/{path}"), seq: 0, until: lease() });
        Some(sid)
    }

    pub fn renew(&self, sid: &str) -> bool {
        self.list.lock().unwrap().iter_mut().find(|s| s.sid == sid).map(|s| s.until = lease()).is_some()
    }

    pub fn unsubscribe(&self, sid: &str) -> bool {
        let mut l = self.list.lock().unwrap();
        let n = l.len();
        l.retain(|s| s.sid != sid);
        l.len() < n
    }
}

fn lease() -> Instant {
    Instant::now() + Duration::from_secs(LEASE)
}

fn notify(sid: &str, to: SocketAddr, path: &str, seq: u32, body: &str) -> std::io::Result<()> {
    let t = Duration::from_secs(2);
    let mut c = TcpStream::connect_timeout(&to, t)?;
    c.set_write_timeout(Some(t))?;
    c.set_read_timeout(Some(t))?;
    let m = format!(
        "NOTIFY {path} HTTP/1.1\r\nHOST: {to}\r\nCONTENT-TYPE: text/xml; charset=\"utf-8\"\r\nCONTENT-LENGTH: {}\r\n\
         NT: upnp:event\r\nNTS: upnp:propchange\r\nSID: {sid}\r\nSEQ: {seq}\r\nCONNECTION: close\r\n\r\n{body}", body.len());
    c.write_all(m.as_bytes())?;
    let mut answer = [0u8; 64];
    let n = c.read(&mut answer).unwrap_or(0);
    // "412": it does not know this subscription any more
    if answer[..n].windows(5).any(|w| w == b" 412 ") { Err(std::io::ErrorKind::NotConnected.into()) } else { Ok(()) }
}
