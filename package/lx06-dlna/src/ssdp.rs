//! Discovery: answer searches and announce ourselves. After the crate tiny-dlna (MIT).
use crate::{ip_towards, log};
use socket2::{Domain, Protocol, Socket, Type};
use std::io;
use std::net::{IpAddr, Ipv4Addr, SocketAddr, SocketAddrV4, UdpSocket};
use std::time::{Duration, Instant};

const GROUP: Ipv4Addr = Ipv4Addr::new(239, 255, 255, 250);
const PORT: u16 = 1900;
const MAX_AGE: u64 = 1800;
/// Also how often to look for a new address, and to join again: Wi-Fi loses memberships silently.
const TICK: Duration = Duration::from_secs(5);
const REJOIN: Duration = Duration::from_secs(60);

fn targets(uuid: &str) -> Vec<(String, String)> {
    let mut t = vec![(format!("uuid:{uuid}"), format!("uuid:{uuid}"))];
    for n in ["upnp:rootdevice", "urn:schemas-upnp-org:device:MediaRenderer:1", "urn:schemas-upnp-org:service:AVTransport:1",
              "urn:schemas-upnp-org:service:RenderingControl:1", "urn:schemas-upnp-org:service:ConnectionManager:1"] {
        t.push((n.into(), format!("uuid:{uuid}::{n}")));
    }
    t
}

/// The search target of an M-SEARCH.
fn searched(packet: &str) -> Option<&str> {
    let mut lines = packet.lines();
    if !lines.next()?.starts_with("M-SEARCH") {
        return None;
    }
    lines.filter_map(|l| l.split_once(':')).find(|(k, _)| k.trim().eq_ignore_ascii_case("ST")).map(|(_, v)| v.trim())
}

fn announce(sock: &UdpSocket, uuid: &str, ip: Ipv4Addr, port: u16) {
    for (nt, usn) in targets(uuid) {
        let m = format!(
            "NOTIFY * HTTP/1.1\r\nHOST: {GROUP}:{PORT}\r\nCACHE-CONTROL: max-age={MAX_AGE}\r\nLOCATION: http://{ip}:{port}/device.xml\r\n\
             NT: {nt}\r\nNTS: ssdp:alive\r\nSERVER: Linux UPnP/1.0 lx06-dlna\r\nUSN: {usn}\r\n\r\n");
        let _ = sock.send_to(m.as_bytes(), (GROUP, PORT));
    }
}

fn session(uuid: &str, port: u16) -> io::Result<()> {
    let s = Socket::new(Domain::IPV4, Type::DGRAM, Some(Protocol::UDP))?;
    s.set_reuse_address(true)?;
    s.bind(&SocketAddrV4::new(Ipv4Addr::UNSPECIFIED, PORT).into())?;
    s.set_multicast_ttl_v4(4)?;
    s.set_read_timeout(Some(TICK))?;
    let sock: UdpSocket = s.into();
    let (mut ip, mut checked, mut joined, mut announced) = (None, None::<Instant>, Instant::now(), Instant::now());
    let mut buf = [0u8; 2048];
    loop {
        if checked.map_or(true, |t| t.elapsed() >= TICK) {
            checked = Some(Instant::now());
            let now = std::env::var("LX06_DLNA_IP").ok().and_then(|a| a.parse().ok()).or_else(|| ip_towards(IpAddr::V4(GROUP)));
            let moved = now != ip;
            if let Some(a) = now {
                if moved || joined.elapsed() >= REJOIN {
                    let _ = sock.leave_multicast_v4(&GROUP, &a);
                    if let Err(e) = sock.join_multicast_v4(&GROUP, &a) {
                        log!("discovery on {a}: {e}");
                    }
                    joined = Instant::now();
                }
                if moved || announced.elapsed() >= Duration::from_secs(MAX_AGE / 3) {
                    let _ = socket2::SockRef::from(&sock).set_multicast_if_v4(&a);
                    announce(&sock, uuid, a, port);
                    announced = Instant::now();
                }
            }
            ip = now;
        }
        let (n, from) = match sock.recv_from(&mut buf) {
            Ok(r) => r,
            Err(e) if matches!(e.kind(), io::ErrorKind::WouldBlock | io::ErrorKind::TimedOut | io::ErrorKind::Interrupted) => continue,
            Err(e) => return Err(e),
        };
        let packet = String::from_utf8_lossy(&buf[..n]);
        let (Some(st), Some(ip)) = (searched(&packet), ip) else { continue };
        for (t, usn) in targets(uuid) {
            if st == "ssdp:all" || st == t {
                answer(&sock, from, &t, &usn, ip, port);
            }
        }
    }
}

fn answer(sock: &UdpSocket, to: SocketAddr, st: &str, usn: &str, ip: Ipv4Addr, port: u16) {
    let m = format!(
        "HTTP/1.1 200 OK\r\nCACHE-CONTROL: max-age={MAX_AGE}\r\nEXT:\r\nLOCATION: http://{ip}:{port}/device.xml\r\n\
         SERVER: Linux UPnP/1.0 lx06-dlna\r\nST: {st}\r\nUSN: {usn}\r\n\r\n");
    let _ = sock.send_to(m.as_bytes(), to);
}

pub fn serve(uuid: &str, port: u16) -> ! {
    loop {
        if let Err(e) = session(uuid, port) {
            log!("discovery: {e}");
        }
        std::thread::sleep(TICK);
    }
}

#[cfg(test)]
mod tests {
    #[test]
    fn search_target() {
        assert_eq!(super::searched("M-SEARCH * HTTP/1.1\r\nHOST: x:1900\r\nst: ssdp:all\r\n\r\n"), Some("ssdp:all"));
        assert_eq!(super::searched("NOTIFY * HTTP/1.1\r\nST: ssdp:all\r\n\r\n"), None);
    }
}
