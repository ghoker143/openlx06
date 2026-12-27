//! Small helpers: logging, local time (Asia/Shanghai, fixed UTC+8, no DST), randomness, private files.
use std::collections::VecDeque;
use std::fs;
use std::io::Write;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::os::unix::net::UnixDatagram;
use std::path::Path;
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::Mutex;
use std::time::{SystemTime, UNIX_EPOCH};

pub const TZ_OFFSET: i64 = 8 * 3600;
/// the clock begins in 1970 at every boot, until the network has set it
pub const CLOCK_SET: i64 = 1_700_000_000;

pub fn now_secs() -> i64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs() as i64).unwrap_or(0)
}

pub fn now_f64() -> f64 {
    SystemTime::now().duration_since(UNIX_EPOCH).map(|d| d.as_secs_f64()).unwrap_or(0.0)
}

/// (year, month, day, hour, minute, second, weekday 0=Mon) in local time
pub fn local_parts(t: i64) -> (i64, u32, u32, u32, u32, u32, u32) {
    let t = t + TZ_OFFSET;
    let days = t.div_euclid(86400);
    let secs = t.rem_euclid(86400);
    // civil_from_days (Howard Hinnant)
    let z = days + 719468;
    let era = z.div_euclid(146097);
    let doe = z.rem_euclid(146097);
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let d = (doy - (153 * mp + 2) / 5 + 1) as u32;
    let m = if mp < 10 { mp + 3 } else { mp - 9 } as u32;
    let y = yoe + era * 400 + if m <= 2 { 1 } else { 0 };
    let wd = ((days + 3).rem_euclid(7)) as u32; // 1970-01-01 was Thursday
    (y, m, d, (secs / 3600) as u32, ((secs % 3600) / 60) as u32, (secs % 60) as u32, wd)
}

/// 2026-01-31, here
pub fn date(t: i64) -> String {
    let (y, m, d, ..) = local_parts(t);
    format!("{y}-{m:02}-{d:02}")
}

pub fn local_stamp() -> String {
    stamp(now_secs())
}

pub fn stamp(t: i64) -> String {
    let (y, mo, d, h, mi, _, wd) = local_parts(t);
    const W: [&str; 7] = ["星期一", "星期二", "星期三", "星期四", "星期五", "星期六", "星期日"];
    format!("{y}-{mo:02}-{d:02} {h:02}:{mi:02} {}", W[wd as usize])
}

/// -L: log to syslog, the daemon has no terminal
pub static SYSLOG: AtomicBool = AtomicBool::new(false);

/// the last lines, for the web page
static RECENT: Mutex<VecDeque<String>> = Mutex::new(VecDeque::new());
const RECENT_LINES: usize = 300;

pub fn recent() -> Vec<String> {
    RECENT.lock().unwrap().iter().cloned().collect()
}

pub fn log_line(msg: &str) {
    let (_, mo, d, h, mi, s, _) = local_parts(now_secs());
    {
        let mut r = RECENT.lock().unwrap();
        if r.len() == RECENT_LINES {
            r.pop_front();
        }
        r.push_back(format!("{mo:02}-{d:02} {h:02}:{mi:02}:{s:02} {}", msg.chars().take(600).collect::<String>()));
    }
    if SYSLOG.load(Ordering::Relaxed) {
        if let Ok(s) = UnixDatagram::unbound() {
            let _ = s.send_to(format!("<14>lx06-agent: {}", msg.replace('\n', " ")).as_bytes(), "/dev/log");
        }
    } else {
        eprintln!("{h:02}:{mi:02}:{s:02} {msg}");
    }
}

#[macro_export]
macro_rules! log {
    ($($t:tt)*) => { $crate::util::log_line(&format!($($t)*)) };
}

pub fn random_bytes(n: usize) -> Vec<u8> {
    let mut b = vec![0u8; n];
    getrandom::getrandom(&mut b).expect("getrandom");
    b
}

/// A file of ours; nothing if there is none. One that cannot be read is put aside: what is saved next must not
/// take the place of everything the user has told us.
pub fn load_json<T: serde::de::DeserializeOwned + Default>(path: &Path) -> T {
    let Ok(b) = fs::read(path) else { return T::default() };
    serde_json::from_slice(&b).unwrap_or_else(|e| {
        let bad = path.with_extension("bad");
        log_line(&format!("{} is damaged ({e}), kept as {}", path.display(), bad.display()));
        let _ = fs::rename(path, bad);
        T::default()
    })
}

pub fn write_private(path: &Path, data: &[u8]) -> std::io::Result<()> {
    if let Some(p) = path.parent() {
        fs::create_dir_all(p)?;
    }
    let tmp = path.with_extension("tmp");
    let mut f = fs::OpenOptions::new().write(true).create(true).truncate(true).mode(0o600).open(&tmp)?;
    f.write_all(data)?;
    f.sync_all()?;
    // root on the command line must not lock the agent out of its own files
    if let Some(d) = path.parent().and_then(|p| fs::metadata(p).ok()) {
        let _ = std::os::unix::fs::fchown(&f, Some(d.uid()), Some(d.gid()));
    }
    fs::rename(tmp, path)
}

/// Tests that touch files get a home of their own, one after the other.
#[cfg(test)]
pub fn test_home() -> std::sync::MutexGuard<'static, ()> {
    static ONE: Mutex<()> = Mutex::new(());
    let guard = ONE.lock().unwrap_or_else(|e| e.into_inner());
    let dir = std::env::temp_dir().join(format!("lx06-home-{}", std::process::id()));
    let _ = fs::remove_dir_all(&dir);
    fs::create_dir_all(&dir).unwrap();
    std::env::set_var("LX06_AGENT_HOME", dir);
    guard
}
