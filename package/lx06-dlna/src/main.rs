//! lx06-dlna: the speaker as a DLNA renderer (UPnP MediaRenderer:1), for music servers and phone apps.
//!
//! It plays nothing itself: a stream goes to lx06-assistant ("media" on assistant.sock) under an id of ours, so that
//! ducking, take-over and the play key work as for any other music. Volume is the speaker's, through lx06-miot.
//!
//!   lx06-dlna [-L]       -L: log to syslog
//!
//!   ssdp.rs     discovery            soap.rs      requests of the control point
//!   renderer.rs what plays           events.rs    telling subscribers (GENA)
//!   local.rs    the speaker's services
//!
//! The service descriptions in xml/ are from the crate tiny-dlna (MIT), plus SetNextAVTransportURI.
mod events;
mod local;
mod renderer;
mod soap;
mod ssdp;

use std::net::{IpAddr, Ipv4Addr, UdpSocket};
use std::os::unix::net::UnixDatagram;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Arc;
use std::time::{Duration, Instant};

static SYSLOG: AtomicBool = AtomicBool::new(false);

pub fn log_line(m: &str) {
    if !SYSLOG.load(Ordering::Relaxed) {
        eprintln!("dlna: {m}");
    } else if let Ok(s) = UnixDatagram::unbound() {
        let _ = s.send_to(format!("<14>lx06-dlna: {m}").as_bytes(), "/dev/log");
    }
}

#[macro_export]
macro_rules! log {
    ($($a:tt)*) => { $crate::log_line(&format!($($a)*)) };
}

/// The address `peer` reaches us at. Connecting a UDP socket only picks a route.
pub fn ip_towards(peer: IpAddr) -> Option<Ipv4Addr> {
    let s = UdpSocket::bind((Ipv4Addr::UNSPECIFIED, 0)).ok()?;
    s.connect((peer, 9)).ok()?;
    match s.local_addr().ok()?.ip() {
        IpAddr::V4(ip) if !ip.is_unspecified() => Some(ip),
        _ => None,
    }
}

/// The same across restarts and flashing: from the Wi-Fi address.
fn uuid() -> String {
    let read = || std::env::var("LX06_DLNA_MAC").ok().or_else(|| std::fs::read_to_string("/sys/class/net/wlan0/address").ok());
    let mac = loop {
        match read() {
            Some(m) => break m,
            None => std::thread::sleep(Duration::from_secs(1)), // the driver is still loading
        }
    };
    let fnv = |seed: u64| mac.trim().bytes().fold(seed, |h, b| (h ^ b as u64).wrapping_mul(0x100000001b3));
    let (a, b) = (fnv(0xcbf29ce484222325), fnv(0x6c62272e07bb0142));
    format!("{:08x}-{:04x}-5{:03x}-8{:03x}-{:012x}", a >> 32, a >> 16 & 0xffff, a & 0xfff, b >> 48 & 0xfff, b & 0xffffffffffff)
}

fn main() {
    SYSLOG.store(std::env::args().nth(1).as_deref() == Some("-L"), Ordering::Relaxed);
    let port: u16 = std::env::var("LX06_DLNA_PORT").ok().and_then(|p| p.parse().ok()).unwrap_or(49494);
    let uuid = uuid();
    let http = loop {
        match tiny_http::Server::http((Ipv4Addr::UNSPECIFIED, port)) {
            Ok(s) => break Arc::new(s),
            Err(e) => log!("port {port}: {e}"),
        }
        std::thread::sleep(Duration::from_secs(5));
    };
    let events = events::Events::start();
    let renderer = renderer::Renderer::start(events.clone());
    // what the owner calls the speaker; control points keep the name they saw first, so wait a little for it
    let until = Instant::now() + Duration::from_secs(40);
    let name = loop {
        match local::name() {
            Some(n) => break n,
            None if Instant::now() > until => break "小爱音箱".into(),
            None => std::thread::sleep(Duration::from_secs(3)),
        }
    };
    log!("\"{name}\" on port {port}");
    let desk = Arc::new(soap::Desk { name, uuid: uuid.clone(), renderer, events });
    for _ in 0..3 {
        let (http, desk) = (http.clone(), desk.clone());
        std::thread::spawn(move || {
            while let Ok(r) = http.recv() {
                desk.serve(r);
            }
        });
    }
    ssdp::serve(&uuid, port);
}
