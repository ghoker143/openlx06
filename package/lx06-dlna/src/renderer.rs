//! What plays, as the control point sees it, on top of lx06-assistant's player.
use crate::events::Events;
use crate::local::{self, Conn};
use crate::log;
use crate::soap::{clock, escape};
use serde_json::{json, Value};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::{Duration, Instant};

#[derive(Clone, Default, PartialEq)]
pub struct Track {
    pub uri: String,
    /// DIDL-Lite, as it came
    pub meta: String,
    pub title: String,
    pub duration_ms: u64,
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub enum Transport {
    Empty,
    Stopped,
    Loading,
    Playing,
    Paused,
}

impl Transport {
    pub fn name(self) -> &'static str {
        match self {
            Transport::Empty => "NO_MEDIA_PRESENT",
            Transport::Stopped => "STOPPED",
            Transport::Loading => "TRANSITIONING",
            Transport::Playing => "PLAYING",
            Transport::Paused => "PAUSED_PLAYBACK",
        }
    }
}

pub struct State {
    pub track: Track,
    pub next: Option<Track>,
    pub transport: Transport,
    /// it could not be played
    pub failed: bool,
    /// the id of our stream at the assistant; every start has its own
    id: String,
    count: u64,
    /// the assistant has reported this id
    seen: bool,
    position_ms: u64,
    at: Instant,
    /// the last time a broken stream was picked up again
    mended: Option<Instant>,
    pub volume: u64,
    pub mute: bool,
}

impl State {
    pub fn position_ms(&self) -> u64 {
        let p = self.position_ms + if self.transport == Transport::Playing { self.at.elapsed().as_millis() as u64 } else { 0 };
        if self.track.duration_ms > 0 { p.min(self.track.duration_ms) } else { p }
    }

    pub fn actions(&self) -> &'static str {
        match self.transport {
            Transport::Empty => "",
            Transport::Stopped => "Play,Seek",
            Transport::Loading => "Stop",
            Transport::Playing => "Pause,Stop,Seek,Next",
            Transport::Paused => "Play,Stop,Seek,Next",
        }
    }
}

pub struct Renderer {
    state: Mutex<State>,
    events: Arc<Events>,
}

type Done = Result<(), (u32, &'static str)>;
const NOT_NOW: (u32, &str) = (701, "Transition not available");
const NOTHING: (u32, &str) = (702, "No contents");
const FAILED: (u32, &str) = (501, "Action Failed");

impl Renderer {
    pub fn start(events: Arc<Events>) -> Arc<Renderer> {
        let r = Arc::new(Renderer {
            state: Mutex::new(State {
                track: Track::default(), next: None, transport: Transport::Empty, failed: false, id: String::new(), count: 0, seen: false,
                position_ms: 0, at: Instant::now(), mended: None, volume: 0, mute: false,
            }),
            events,
        });
        let me = r.clone();
        std::thread::spawn(move || loop {
            let _ = me.watch_media();
            // the player went away and our stream with it
            {
                let mut s = me.lock();
                if !matches!(s.transport, Transport::Empty | Transport::Stopped) {
                    s.transport = Transport::Stopped;
                    me.tell(&s);
                }
            }
            std::thread::sleep(Duration::from_secs(1));
        });
        let me = r.clone();
        std::thread::spawn(move || loop {
            let _ = me.watch_volume();
            std::thread::sleep(Duration::from_secs(2));
        });
        r
    }

    pub fn lock(&self) -> MutexGuard<'_, State> {
        self.state.lock().unwrap()
    }

    /// Requests of the control point

    pub fn set(&self, track: Track) -> Done {
        let mut s = self.lock();
        self.halt(&mut s);
        s.transport = if track.uri.is_empty() { Transport::Empty } else { Transport::Stopped };
        s.track = track;
        s.next = None;
        s.failed = false;
        s.position_ms = 0;
        self.tell(&s);
        Ok(())
    }

    pub fn set_next(&self, track: Track) {
        let mut s = self.lock();
        s.next = Some(track).filter(|t| !t.uri.is_empty());
        self.tell(&s);
    }

    pub fn play(&self) -> Done {
        let mut s = self.lock();
        match s.transport {
            Transport::Empty => Err(NOTHING),
            Transport::Playing | Transport::Loading => Ok(()),
            Transport::Paused => local::assistant(json!({"op": "media", "action": "resume", "id": s.id})).map(|_| ()).map_err(|_| NOT_NOW),
            Transport::Stopped => {
                let at = s.position_ms;
                self.begin(&mut s, at)
            }
        }
    }

    pub fn pause(&self) -> Done {
        let s = self.lock();
        match s.transport {
            Transport::Paused => Ok(()),
            Transport::Playing => local::assistant(json!({"op": "media", "action": "pause", "id": s.id})).map(|_| ()).map_err(|_| NOT_NOW),
            _ => Err(NOT_NOW),
        }
    }

    pub fn stop(&self) -> Done {
        let mut s = self.lock();
        self.halt(&mut s);
        s.position_ms = 0;
        if s.transport != Transport::Empty {
            s.transport = Transport::Stopped;
        }
        self.tell(&s);
        Ok(())
    }

    pub fn seek(&self, ms: u64) -> Done {
        let mut s = self.lock();
        match s.transport {
            Transport::Empty => Err(NOTHING),
            Transport::Stopped => {
                s.position_ms = ms;
                Ok(())
            }
            // a new stream: the player has only one direction. Paused, it goes on when asked to play
            Transport::Paused => {
                self.halt(&mut s);
                s.transport = Transport::Stopped;
                s.position_ms = ms;
                self.tell(&s);
                Ok(())
            }
            _ => self.begin(&mut s, ms),
        }
    }

    pub fn next(&self) -> Done {
        let mut s = self.lock();
        let t = s.next.take().ok_or((711, "Illegal seek target"))?;
        s.track = t;
        self.begin(&mut s, 0)
    }

    /// The way back is the control point's: we only have the start of this one.
    pub fn previous(&self) -> Done {
        self.seek(0)
    }

    pub fn set_volume(&self, v: u64) -> Done {
        if !local::set_speaker(1, json!(v)) {
            return Err(FAILED);
        }
        let mut s = self.lock();
        s.volume = v;
        s.mute = s.mute && v == 0;
        self.tell_volume(&s);
        Ok(())
    }

    pub fn set_mute(&self, on: bool) -> Done {
        if !local::set_speaker(2, json!(on)) {
            return Err(FAILED);
        }
        let mut s = self.lock();
        s.mute = on;
        self.tell_volume(&s);
        Ok(())
    }

    /// The player

    fn begin(&self, s: &mut State, at: u64) -> Done {
        s.count += 1;
        s.id = format!("dlna-{}-{}", std::process::id(), s.count);
        s.seen = false;
        s.failed = false;
        s.position_ms = at;
        s.at = Instant::now();
        let title: String = s.track.title.chars().take(20).collect();
        let r = local::assistant(json!({"op": "media", "action": "play", "id": s.id, "url": s.track.uri, "title": title, "position_ms": at}));
        s.transport = if r.is_ok() { Transport::Loading } else { Transport::Stopped };
        s.failed = r.is_err();
        self.tell(s);
        r.map(|_| ()).map_err(|e| {
            log!("play: {e}");
            FAILED
        })
    }

    fn halt(&self, s: &mut State) {
        if !matches!(s.transport, Transport::Empty | Transport::Stopped) {
            // "gone" is fine: something else plays already
            let _ = local::assistant(json!({"op": "media", "action": "stop", "id": s.id}));
        }
        s.id.clear();
    }

    fn watch_media(&self) -> std::io::Result<()> {
        let c = Conn::open("assistant")?;
        c.send(&json!({"op": "watch"}))?;
        loop {
            let m = c.recv(None)?;
            match m["event"].as_str() {
                Some("media") => self.reported(&m),
                Some("skip") => {
                    let ours = m["id"].as_str() == Some(&self.lock().id);
                    if ours {
                        let _ = if m["action"] == "next" { self.next() } else { self.previous() };
                    }
                }
                _ => {}
            }
        }
    }

    fn reported(&self, m: &Value) {
        let mut s = self.lock();
        if s.id.is_empty() {
            return;
        }
        if m["id"].as_str() != Some(&s.id) {
            // before the first report about ours these are old news; later something else took the player
            if s.seen {
                s.position_ms = s.position_ms();
                s.id.clear();
                s.transport = Transport::Stopped;
                self.tell(&s);
            }
            return;
        }
        s.seen = true;
        let before = s.transport;
        let was_at = s.position_ms();
        s.position_ms = m["position_ms"].as_u64().unwrap_or(0);
        s.at = Instant::now();
        if s.track.duration_ms == 0 {
            s.track.duration_ms = m["duration_ms"].as_u64().unwrap_or(0);
        }
        s.transport = match m["state"].as_str() {
            Some("loading") => Transport::Loading,
            Some("playing") => Transport::Playing,
            Some("paused") => Transport::Paused,
            Some("error") => {
                // the server closed the connection during a long pause, or the network hiccuped
                let at = s.position_ms.max(was_at);
                if at > 0 && s.mended.map_or(true, |t| t.elapsed() > Duration::from_secs(10)) {
                    log!("the stream broke at {} s, picking it up again", at / 1000);
                    s.mended = Some(Instant::now());
                    let _ = self.begin(&mut s, at);
                    return;
                }
                s.failed = true;
                Transport::Stopped
            }
            // played to the end
            _ => match s.next.take() {
                Some(t) => {
                    s.track = t;
                    let _ = self.begin(&mut s, 0);
                    return;
                }
                None => {
                    s.position_ms = 0;
                    Transport::Stopped
                }
            },
        };
        if s.transport == Transport::Stopped {
            s.id.clear();
        }
        if s.transport != before {
            self.tell(&s);
        }
    }

    fn watch_volume(&self) -> std::io::Result<()> {
        let c = Conn::open("miot")?;
        let read = || {
            let (v, m) = (local::get_speaker(1), local::get_speaker(2));
            let mut s = self.lock();
            s.volume = v.and_then(|v| v.as_u64()).unwrap_or(s.volume);
            s.mute = m.and_then(|v| v.as_bool()).unwrap_or(s.mute);
            self.tell_volume(&s);
        };
        read();
        loop {
            if c.recv(None)?["method"] == "local.volume" {
                read();
            }
        }
    }

    /// Events

    fn tell(&self, s: &State) {
        self.events.send("AVTransport", None, transport_event(s));
    }

    fn tell_volume(&self, s: &State) {
        self.events.send("RenderingControl", None, volume_event(s));
    }

    /// The whole state, for a new subscriber.
    pub fn introduce(&self, service: &str, sid: String) {
        let s = self.lock();
        let body = match service {
            "AVTransport" => transport_event(&s),
            "RenderingControl" => volume_event(&s),
            _ => property(&[("SourceProtocolInfo", ""), ("SinkProtocolInfo", crate::soap::SINK), ("CurrentConnectionIDs", "0")]),
        };
        self.events.send(service, Some(sid), body);
    }
}

fn property(list: &[(&str, &str)]) -> String {
    let p: String = list.iter().map(|(k, v)| format!("<e:property><{k}>{}</{k}></e:property>", escape(v))).collect();
    format!("<?xml version=\"1.0\" encoding=\"utf-8\"?><e:propertyset xmlns:e=\"urn:schemas-upnp-org:event-1-0\">{p}</e:propertyset>")
}

fn transport_event(s: &State) -> String {
    let (next, next_meta) = s.next.as_ref().map_or(("", ""), |t| (&t.uri, &t.meta));
    let duration = clock(s.track.duration_ms);
    let v: String = [
        ("TransportState", s.transport.name()), ("TransportStatus", status(s)), ("TransportPlaySpeed", "1"),
        ("NumberOfTracks", tracks(s)), ("CurrentTrack", tracks(s)),
        ("CurrentTrackDuration", &duration), ("CurrentMediaDuration", &duration),
        ("CurrentTrackURI", &s.track.uri), ("AVTransportURI", &s.track.uri),
        ("CurrentTrackMetaData", &s.track.meta), ("AVTransportURIMetaData", &s.track.meta),
        ("NextAVTransportURI", next), ("NextAVTransportURIMetaData", next_meta),
        ("CurrentTransportActions", s.actions()),
    ].iter().map(|(k, v)| format!("<{k} val=\"{}\"/>", escape(v))).collect();
    property(&[("LastChange", &format!("<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/AVT/\"><InstanceID val=\"0\">{v}</InstanceID></Event>"))])
}

fn volume_event(s: &State) -> String {
    property(&[("LastChange", &format!(
        "<Event xmlns=\"urn:schemas-upnp-org:metadata-1-0/RCS/\"><InstanceID val=\"0\"><Volume channel=\"Master\" val=\"{}\"/>\
         <Mute channel=\"Master\" val=\"{}\"/></InstanceID></Event>", s.volume, s.mute as u8))])
}

pub fn status(s: &State) -> &'static str {
    if s.failed { "ERROR_OCCURRED" } else { "OK" }
}

pub fn tracks(s: &State) -> &'static str {
    if s.track.uri.is_empty() { "0" } else { "1" }
}
