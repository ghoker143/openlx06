//! The HTTP side: descriptions, actions (SOAP) and subscriptions.
use crate::events::Events;
use crate::log;
use crate::renderer::{status, tracks, Renderer, Track};
use std::io::Read;
use std::sync::Arc;
use tiny_http::{Header, Request, Response};

/// All lx06-assistant's player can decode.
pub const SINK: &str = "http-get:*:audio/wav:*,http-get:*:audio/x-wav:*,http-get:*:audio/mpeg:*,http-get:*:audio/mp3:*";
const MAX_BODY: u64 = 256 * 1024;

pub struct Desk {
    pub name: String,
    pub uuid: String,
    pub renderer: Arc<Renderer>,
    pub events: Arc<Events>,
}

type Out = Vec<(&'static str, String)>;

impl Desk {
    pub fn serve(&self, mut r: Request) {
        let path = r.url().split('?').next().unwrap_or("").to_string();
        let service = |prefix: &str| {
            path.strip_prefix(prefix).and_then(|n| ["AVTransport", "RenderingControl", "ConnectionManager"].into_iter().find(|s| *s == n))
        };
        let method = r.method().to_string();
        let answer = match method.as_str() {
            "GET" | "HEAD" => match path.as_str() {
                "/device.xml" => xml(200, self.description()),
                "/AVTransport.xml" => xml(200, include_str!("../xml/AVTransport.xml").into()),
                "/RenderingControl.xml" => xml(200, include_str!("../xml/RenderingControl.xml").into()),
                "/ConnectionManager.xml" => xml(200, include_str!("../xml/ConnectionManager.xml").into()),
                _ => empty(404),
            },
            "POST" => match service("/control/") {
                Some(s) => self.control(&mut r, s),
                None => empty(404),
            },
            "SUBSCRIBE" | "UNSUBSCRIBE" => match service("/event/") {
                Some(s) => return self.subscription(r, s, method == "SUBSCRIBE"),
                None => empty(404),
            },
            _ => empty(405),
        };
        let _ = r.respond(answer);
    }

    fn subscription(&self, r: Request, service: &str, on: bool) {
        let sid = header(&r, "SID");
        let granted = |sid: &str| empty(200).with_header(head("SID", sid)).with_header(head("TIMEOUT", &format!("Second-{}", crate::events::LEASE)));
        let (answer, new) = match (on, sid) {
            (true, Some(sid)) => (if self.events.renew(&sid) { granted(&sid) } else { empty(412) }, None),
            (true, None) => {
                let from = r.remote_addr().map(|a| a.ip());
                match header(&r, "CALLBACK").zip(from).and_then(|(c, from)| self.events.subscribe(service, &c, from)) {
                    Some(sid) => (granted(&sid), Some(sid)),
                    None => (empty(412), None),
                }
            }
            (false, sid) => (empty(if sid.is_some_and(|s| self.events.unsubscribe(&s)) { 200 } else { 412 }), None),
        };
        let _ = r.respond(answer);
        // the subscriber must know its id before the first event
        if let Some(sid) = new {
            self.renderer.introduce(service, sid);
        }
    }

    fn control(&self, r: &mut Request, service: &str) -> Response<std::io::Cursor<Vec<u8>>> {
        // a web page cannot send this header without asking first, and nobody answers that
        let Some(action) = header(r, "SOAPACTION").and_then(|h| h.trim_matches('"').rsplit_once('#').map(|(_, a)| a.to_string())) else {
            return empty(400);
        };
        let mut body = String::new();
        if r.as_reader().take(MAX_BODY).read_to_string(&mut body).is_err() {
            return empty(400);
        }
        let Ok(doc) = roxmltree::Document::parse(body.trim()) else { return empty(400) };
        let arg = |name: &str| doc.descendants().find(|n| n.tag_name().name() == name).and_then(|n| n.text()).unwrap_or("").to_string();
        match self.act(service, &action, &arg) {
            Ok(out) => {
                let out: String = out.iter().map(|(k, v)| format!("<{k}>{}</{k}>", escape(v))).collect();
                xml(200, envelope(&format!("<u:{action}Response xmlns:u=\"urn:schemas-upnp-org:service:{service}:1\">{out}</u:{action}Response>")))
            }
            Err((code, what)) => {
                log!("{service} {action}: {code} {what}");
                xml(500, envelope(&format!(
                    "<s:Fault><faultcode>s:Client</faultcode><faultstring>UPnPError</faultstring><detail>\
                     <UPnPError xmlns=\"urn:schemas-upnp-org:control-1-0\"><errorCode>{code}</errorCode>\
                     <errorDescription>{what}</errorDescription></UPnPError></detail></s:Fault>")))
            }
        }
    }

    fn act(&self, service: &str, action: &str, arg: &dyn Fn(&str) -> String) -> Result<Out, (u32, &'static str)> {
        let r = &self.renderer;
        let none = |r: Result<(), (u32, &'static str)>| r.map(|_| vec![]);
        match (service, action) {
            ("AVTransport", "SetAVTransportURI") => none(r.set(track(arg("CurrentURI"), arg("CurrentURIMetaData"))?)),
            ("AVTransport", "SetNextAVTransportURI") => {
                r.set_next(track(arg("NextURI"), arg("NextURIMetaData"))?);
                Ok(vec![])
            }
            ("AVTransport", "Play") => none(r.play()),
            ("AVTransport", "Pause") => none(r.pause()),
            ("AVTransport", "Stop") => none(r.stop()),
            ("AVTransport", "Next") => none(r.next()),
            ("AVTransport", "Previous") => none(r.previous()),
            ("AVTransport", "Seek") => match arg("Unit").as_str() {
                "REL_TIME" | "ABS_TIME" => none(r.seek(millis(&arg("Target")).ok_or((711, "Illegal seek target"))?)),
                "TRACK_NR" => none(r.seek(0)),
                _ => Err((710, "Seek mode not supported")),
            },
            ("AVTransport", "SetPlayMode") => match arg("NewPlayMode").as_str() {
                "NORMAL" => Ok(vec![]),
                _ => Err((712, "Play mode not supported")),
            },
            ("AVTransport", "GetTransportInfo") => {
                let s = r.lock();
                Ok(vec![("CurrentTransportState", s.transport.name().into()), ("CurrentTransportStatus", status(&s).into()), ("CurrentSpeed", "1".into())])
            }
            ("AVTransport", "GetPositionInfo") => {
                let s = r.lock();
                let at = clock(s.position_ms());
                Ok(vec![
                    ("Track", tracks(&s).into()), ("TrackDuration", clock(s.track.duration_ms)), ("TrackMetaData", s.track.meta.clone()),
                    ("TrackURI", s.track.uri.clone()), ("RelTime", at.clone()), ("AbsTime", at),
                    ("RelCount", "2147483647".into()), ("AbsCount", "2147483647".into()),
                ])
            }
            ("AVTransport", "GetMediaInfo") => {
                let s = r.lock();
                let next = s.next.clone().unwrap_or_default();
                Ok(vec![
                    ("NrTracks", tracks(&s).into()), ("MediaDuration", clock(s.track.duration_ms)), ("CurrentURI", s.track.uri.clone()),
                    ("CurrentURIMetaData", s.track.meta.clone()), ("NextURI", next.uri), ("NextURIMetaData", next.meta),
                    ("PlayMedium", "NETWORK".into()), ("RecordMedium", "NOT_IMPLEMENTED".into()), ("WriteStatus", "NOT_IMPLEMENTED".into()),
                ])
            }
            ("AVTransport", "GetTransportSettings") => Ok(vec![("PlayMode", "NORMAL".into()), ("RecQualityMode", "NOT_IMPLEMENTED".into())]),
            ("AVTransport", "GetDeviceCapabilities") => {
                Ok(vec![("PlayMedia", "NETWORK".into()), ("RecMedia", "NOT_IMPLEMENTED".into()), ("RecQualityModes", "NOT_IMPLEMENTED".into())])
            }
            ("AVTransport", "GetCurrentTransportActions") => Ok(vec![("Actions", r.lock().actions().into())]),
            ("RenderingControl", "GetVolume") => Ok(vec![("CurrentVolume", r.lock().volume.to_string())]),
            ("RenderingControl", "GetMute") => Ok(vec![("CurrentMute", (r.lock().mute as u8).to_string())]),
            ("RenderingControl", "SetVolume") => match arg("DesiredVolume").trim().parse() {
                Ok(v @ 0..=100) => none(r.set_volume(v)),
                _ => Err((601, "Argument Value Out of Range")),
            },
            ("RenderingControl", "SetMute") => none(r.set_mute(matches!(arg("DesiredMute").trim(), "1" | "true" | "True" | "yes"))),
            ("RenderingControl", "ListPresets") => Ok(vec![("CurrentPresetNameList", "FactoryDefaults".into())]),
            ("ConnectionManager", "GetProtocolInfo") => Ok(vec![("Source", String::new()), ("Sink", SINK.into())]),
            ("ConnectionManager", "GetCurrentConnectionIDs") => Ok(vec![("ConnectionIDs", "0".into())]),
            ("ConnectionManager", "GetCurrentConnectionInfo") => Ok(vec![
                ("RcsID", "0".into()), ("AVTransportID", "0".into()), ("ProtocolInfo", String::new()), ("PeerConnectionManager", String::new()),
                ("PeerConnectionID", "-1".into()), ("Direction", "Input".into()), ("Status", "OK".into()),
            ]),
            _ => Err((401, "Invalid Action")),
        }
    }

    fn description(&self) -> String {
        let services: String = ["AVTransport", "RenderingControl", "ConnectionManager"].iter().map(|s| format!(
            "<service><serviceType>urn:schemas-upnp-org:service:{s}:1</serviceType><serviceId>urn:upnp-org:serviceId:{s}</serviceId>\
             <SCPDURL>/{s}.xml</SCPDURL><controlURL>/control/{s}</controlURL><eventSubURL>/event/{s}</eventSubURL></service>")).collect();
        format!(
            "<?xml version=\"1.0\" encoding=\"utf-8\"?><root xmlns=\"urn:schemas-upnp-org:device-1-0\" xmlns:dlna=\"urn:schemas-dlna-org:device-1-0\">\
             <specVersion><major>1</major><minor>0</minor></specVersion><device>\
             <deviceType>urn:schemas-upnp-org:device:MediaRenderer:1</deviceType><friendlyName>{}</friendlyName>\
             <manufacturer>lx06-os</manufacturer><modelName>LX06</modelName><UDN>uuid:{}</UDN><dlna:X_DLNADOC>DMR-1.50</dlna:X_DLNADOC>\
             <serviceList>{services}</serviceList></device></root>", escape(&self.name), self.uuid)
    }
}

fn track(uri: String, meta: String) -> Result<Track, (u32, &'static str)> {
    let uri = uri.trim().to_string();
    // the player's limits, see media_source_ok in lx06-assistant
    if !uri.is_empty() && (uri.len() > 511 || !(uri.starts_with("http://") || uri.starts_with("https://"))) {
        return Err((716, "Resource not found"));
    }
    let (mut title, mut duration_ms) = (String::new(), 0);
    // apps escape it twice, or leave the & in addresses as it is
    let once = unescape(&meta);
    let parsed = [meta.clone(), once.clone(), once.replace('&', "&amp;")].into_iter().any(|m| {
        let Ok(d) = roxmltree::Document::parse(m.trim()) else { return false };
        let of = |name: &str| d.descendants().find(|n| n.tag_name().name() == name);
        title = of("title").and_then(|n| n.text()).unwrap_or("").trim().into();
        duration_ms = of("res").and_then(|n| n.attribute("duration")).and_then(millis).unwrap_or(0);
        true
    });
    if !parsed {
        // not XML at all, e.g. an undeclared prefix
        title = once.split_once("<dc:title>").and_then(|(_, r)| r.split_once("</dc:title>")).map_or("", |(t, _)| t).trim().into();
    }
    Ok(Track { uri, meta, title, duration_ms })
}

pub fn escape(s: &str) -> String {
    // control characters have no place in XML, escaped or not
    s.replace(|c: char| c.is_control() && !"\t\n\r".contains(c), "").replace('&', "&amp;").replace('<', "&lt;").replace('>', "&gt;").replace('"', "&quot;")
}

fn unescape(s: &str) -> String {
    s.replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", "\"").replace("&apos;", "'").replace("&amp;", "&")
}

pub fn clock(ms: u64) -> String {
    let s = ms / 1000;
    format!("{}:{:02}:{:02}", s / 3600, s / 60 % 60, s % 60)
}

/// H:MM:SS[.fraction]
fn millis(t: &str) -> Option<u64> {
    let p: Vec<&str> = t.trim().split(':').collect();
    let [h, m, s] = p[..] else { return None };
    let s: f64 = s.parse().ok().filter(|s: &f64| (0.0..61.0).contains(s))?;
    Some((h.parse::<u32>().ok()? as u64 * 3600 + m.parse::<u32>().ok()? as u64 * 60) * 1000 + (s * 1000.0) as u64)
}

fn header(r: &Request, name: &str) -> Option<String> {
    r.headers().iter().find(|h| h.field.as_str().as_str().eq_ignore_ascii_case(name)).map(|h| h.value.as_str().trim().to_string())
}

fn head(name: &str, value: &str) -> Header {
    Header::from_bytes(name, value).unwrap()
}

fn empty(code: u16) -> Response<std::io::Cursor<Vec<u8>>> {
    Response::from_data(vec![]).with_status_code(code)
}

fn xml(code: u16, body: String) -> Response<std::io::Cursor<Vec<u8>>> {
    Response::from_data(body).with_status_code(code).with_header(head("Content-Type", "text/xml; charset=\"utf-8\""))
}

fn envelope(body: &str) -> String {
    format!("<?xml version=\"1.0\" encoding=\"utf-8\"?><s:Envelope xmlns:s=\"http://schemas.xmlsoap.org/soap/envelope/\" \
             s:encodingStyle=\"http://schemas.xmlsoap.org/soap/encoding/\"><s:Body>{body}</s:Body></s:Envelope>")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn times() {
        assert_eq!(millis("0:03:25.500"), Some(205_500));
        assert_eq!(millis("NOT_IMPLEMENTED"), None);
        assert_eq!(clock(3_725_900), "1:02:05");
    }

    #[test]
    fn metadata() {
        let m = "<DIDL-Lite xmlns:dc=\"http://purl.org/dc/elements/1.1/\"><item><dc:title>A &amp; B</dc:title><res duration=\"0:04:29.000\">x</res></item></DIDL-Lite>";
        for meta in [m.to_string(), escape(m)] {
            let t = track("http://h/a.mp3".into(), meta).unwrap();
            assert_eq!((t.title.as_str(), t.duration_ms), ("A & B", 269_000));
        }
        let t = track("http://h/a".into(), "<DIDL-Lite><item><dc:title>C</dc:title><res>http://h/?a=1&b=2</res></item></DIDL-Lite>".into());
        assert_eq!(t.unwrap().title, "C");
        assert!(track("file:///etc/passwd".into(), String::new()).is_err());
        assert_eq!(track("http://h/a".into(), "<broken".into()).unwrap().title, "");
    }
}
