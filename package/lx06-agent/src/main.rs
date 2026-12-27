//! lx06-agent: understands what the user says, instead of Xiaomi (assistant.conf: brain = agent).
//!
//! A client and nothing else: the speaker through the sockets of lx06-assistant (hear, speak), lx06-miot
//! (devices) and lx06-alarm; the model and the web over HTTPS; its files in /data/lx06/agent. While it is not
//! running, Xiaomi answers. Other agents can use its tools over MCP (mcp.rs), the web page of lx06-admin over a
//! socket of its own (admin.rs).
//!
//!   lx06-agent [-L]          run; -L: log to syslog
//!   lx06-agent ask TEXT..    one sentence, answer on stdout (acts on the real devices, does not speak)
//!   lx06-agent login         sign in to the Mi Home account with a QR code; the running agent notices
//!   lx06-agent refresh       rebuild the device catalog and print it
//!   lx06-agent codes         fetch the infrared codes that are missing now; the running agent does so by itself
//!   lx06-agent memory        what it remembers; "memory clear-skills" drops the learned commands
mod account;
mod admin;
mod brain;
mod bus;
mod buttons;
mod catalog;
mod climate;
mod cloud;
mod config;
mod home;
mod infrared;
mod journal;
mod llm;
mod mcp;
mod memory;
mod music;
mod quick;
mod rules;
mod script;
mod search;
mod talks;
mod util;
mod voice;
mod web;
mod writer;

use admin::{Admin, Task};
use brain::{Brain, Reply, Web};
use buttons::Buttons;
use catalog::Catalog;
use config::Config;
use std::sync::{mpsc, Arc, Mutex};
use std::time::{Duration, Instant};
use infrared::Infrared;
use rules::{Due, Rule, Rules};
use voice::{Heard, Utterance, Voice};

/// how often names and rooms are asked for, besides when a device appears
const ACCOUNT_EVERY: Duration = Duration::from_secs(1800);
/// the recognition has not changed for this long: perhaps that was all, so the model may start on it
const SETTLED: Duration = Duration::from_millis(150);

/// One brain, one thing at a time.
enum Job {
    Heard(Heard),
    Catalog(Catalog),
    /// it is due, and the model has to do it; and how often it had to wait
    Rule(Rule, u32),
    /// from another agent
    Mcp(mcp::Request),
    /// a conversation was deleted on the web page
    Forget(String),
}

impl From<mcp::Request> for Job {
    fn from(r: mcp::Request) -> Job {
        Job::Mcp(r)
    }
}

impl From<Heard> for Job {
    fn from(h: Heard) -> Job {
        Job::Heard(h)
    }
}

fn fail(e: impl std::fmt::Display) -> ! {
    log!("fatal: {e}");
    std::process::exit(1)
}

fn main() {
    let args: Vec<String> = std::env::args().skip(1).collect();
    match args.first().map(String::as_str) {
        None => run(),
        Some("-L") => {
            util::SYSLOG.store(true, std::sync::atomic::Ordering::Relaxed);
            run()
        }
        Some("ask") if args.len() > 1 => {
            let conf = Config::load().unwrap_or_else(|e| fail(e));
            search::now(&conf);
            let ir = Infrared::load();
            let mut b = Brain::new(&Catalog::load().unwrap_or_else(|| refresh()), conf, None, Arc::new(Mutex::new(Rules::load())), ir, Buttons::load()).unwrap_or_else(|e| fail(e));
            match b.respond(0, &args[1..].join(" "), None, true) {
                Ok(Reply::Say(t)) => println!("{t}"),
                Ok(Reply::Nothing) => {}
                Err(e) => fail(e),
            }
        }
        Some("login") => account::login().unwrap_or_else(|e| fail(e)),
        Some("codes") => println!("{}", infrared::now().unwrap_or_else(|e| fail(e))),
        Some("refresh") => println!("{}", refresh().text),
        Some("memory") => {
            let mut m = memory::Memory::load();
            if args.get(1).is_some_and(|a| a == "clear-skills") {
                m.clear_skills();
            }
            println!("{}", m.dump());
        }
        _ => fail("usage: lx06-agent [ask TEXT | login | refresh | codes | memory [clear-skills]]"),
    }
}

fn refresh() -> Catalog {
    let g = catalog::gateway();
    if let Err(e) = catalog::sync_account(&g) {
        log!("[catalog] names and rooms: {e}");
    }
    let c = catalog::build(&g, &Catalog::load().unwrap_or_default());
    c.save();
    c
}

/// Follow the home: devices come and go, are renamed and moved to other rooms.
fn watch_catalog(mut cat: Catalog, tx: mpsc::Sender<Job>) {
    let mut wait = 5; // the gateway needs a moment after boot
    let mut asked: Option<Instant> = None;
    let mut error = String::new();
    let login = || std::fs::metadata(config::home("micloud.json")).and_then(|m| m.modified()).ok();
    let mut signed_in = login();
    // before the clock is set the network is not there either: what was saved has to do
    while util::now_secs() < util::CLOCK_SET {
        std::thread::sleep(Duration::from_millis(500));
    }
    loop {
        let g = catalog::gateway();
        // an empty answer is a gateway still starting: no reason to forget its devices
        let new = !g.is_empty() && !cat.matches(&g);
        if login() != signed_in {
            (signed_in, asked) = (login(), None);
        }
        let mut changed = false;
        if new || asked.is_none_or(|t| t.elapsed() >= ACCOUNT_EVERY) {
            match catalog::sync_account(&g) {
                Ok(c) => (changed, error, asked) = (c, String::new(), Some(Instant::now())),
                Err(e) if e != error => {
                    log!("[catalog] names and rooms, keeping what is known: {e}");
                    error = e;
                }
                Err(_) => {}
            }
        }
        if changed || new || cat.devices.is_empty() {
            cat = catalog::build(&g, &cat);
            cat.save();
            log!("[catalog] {} devices", cat.devices.len());
            if tx.send(Job::Catalog(cat.clone())).is_err() {
                return;
            }
        }
        std::thread::sleep(Duration::from_secs(wait));
        wait = (wait * 2).min(60);
    }
}

/// The web page has a brain of its own; what only the first one can do goes there.
fn web_page(brain: &Brain, cat: &Catalog, conf: Config, clients: Arc<mcp::Clients>, rules: rules::Shared, voice: Voice, tx: mpsc::Sender<Job>) -> Result<mpsc::Sender<Task>, String> {
    let (jobs, forget) = (Mutex::new(tx.clone()), Mutex::new(tx));
    let web = Web::new(move |r| drop(jobs.lock().unwrap().send(Job::Mcp(r))));
    let mut mine = brain.for_web(cat, web.clone())?;
    let (to_web, tasks) = mpsc::channel();
    let busy = Arc::new(std::sync::atomic::AtomicBool::new(false));
    let done = busy.clone();
    std::thread::spawn(move || {
        for t in tasks {
            match t {
                Task::Chat { talk, who, text, out } => {
                    mine.chat(talk.as_deref(), &who, &text, out);
                    done.store(false, std::sync::atomic::Ordering::SeqCst);
                }
                Task::Forget(id) => mine.forget_talk(&id),
                Task::Catalog(c) => mine.set_catalog(&c),
            }
        }
    });
    let forget = Box::new(move |id| drop(forget.lock().unwrap().send(Job::Forget(id))));
    admin::start(Admin { conf, clients, rules, voice, web, chat: Mutex::new(to_web.clone()), forget, busy });
    Ok(to_web)
}

fn run() {
    let conf = Config::load().unwrap_or_else(|e| fail(e));
    let cat = Catalog::load().unwrap_or_default();
    log!("[agent] {} {}, {} devices", conf.provider, conf.model, cat.devices.len());
    search::start(conf.clone());
    let (tx, rx) = mpsc::channel::<Job>();
    let (cat2, tx2, tx3) = (cat.clone(), tx.clone(), tx.clone());
    std::thread::spawn(move || watch_catalog(cat2, tx2));
    let clients = mcp::Clients::load(&conf.mcp);
    mcp::start(conf.mcp.listen.clone(), clients.clone(), tx.clone());
    let voice = Voice::start(tx);
    let rules: rules::Shared = Arc::new(Mutex::new(Rules::load()));
    let ir = Infrared::load();
    let (script_conf, admin_conf) = (conf.clone(), conf.clone());
    let mut brain = Brain::new(&cat, conf, Some(voice.clone()), rules.clone(), ir.clone(), Buttons::load()).unwrap_or_else(|e| fail(e));
    let to_web = web_page(&brain, &cat, admin_conf, clients, rules.clone(), voice.clone(), tx3.clone()).unwrap_or_else(|e| fail(e));
    std::thread::spawn(|| loop {
        talks::purge(util::now_secs());
        std::thread::sleep(Duration::from_secs(1800));
    });
    std::thread::spawn(move || infrared::watch(ir));
    let (jobs, listed, mouth) = (Mutex::new(tx3.clone()), rules.clone(), voice.clone());
    let task = Arc::new(move |r| drop(jobs.lock().unwrap().send(Job::Rule(r, 0))));
    let stage = script::Stage { hands: brain.hands(), conf: script_conf, task };
    let (again, on, waiting) = (rules.clone(), stage.clone(), voice.clone());
    std::thread::spawn(move || script::resume(&again, &on, || waiting.active()));
    std::thread::spawn(move || rules::watch(rules.clone(), move |Due { rule: r, event }| {
        if !mouth.active() {
            return log!("[rule] {:?} is due, but Xiaomi is in charge", r.name);
        }
        log!("[rule] {:?} is due", r.name);
        // what is fixed waits for nobody: the brain may be busy, the user may be speaking
        if !r.speak.is_empty() {
            Voice::announce(r.speak.clone());
        }
        if !r.steps.is_empty() {
            let (hands, rules, r) = (stage.hands.lock().unwrap().clone(), rules.clone(), r.clone());
            std::thread::spawn(move || hands.carry_out(&rules, &r));
        }
        if !r.script.is_empty() {
            script::start(&rules, &stage, r.clone(), event);
        }
        if !r.task.is_empty() {
            (stage.task)(r);
        }
    }));

    let mut asker = None; // an answer has no wake word and so no voiceprint: it is the one we asked
    let mut questions = 0; // in a row; a confused model must not keep the microphone open forever
    let mut partial: Option<(Utterance, Instant)> = None; // and when to act on it
    loop {
        let job = match &partial {
            None => rx.recv().map_err(|_| mpsc::RecvTimeoutError::Disconnected),
            Some((_, at)) => rx.recv_timeout(at.saturating_duration_since(Instant::now())),
        };
        let u = match job {
            Ok(Job::Heard(Heard::Turn)) => {
                partial = None;
                brain.look();
                continue;
            }
            Ok(Job::Heard(Heard::Partial(u))) => {
                if partial.as_ref().is_none_or(|(p, _)| p.text != u.text) {
                    partial = Some((u, Instant::now() + SETTLED));
                }
                continue;
            }
            Ok(Job::Heard(Heard::Text(u))) => u,
            Ok(Job::Rule(r, _)) if !listed.lock().unwrap().stands(&r) => {
                log!("[rule] {:?} was taken back meanwhile", r.name);
                continue;
            }
            Ok(Job::Rule(r, waited)) => {
                // the user goes first; what was not begun is tried again
                if !brain.carry_out(&r) && waited < 12 {
                    let tx = tx3.clone();
                    std::thread::spawn(move || {
                        std::thread::sleep(Duration::from_secs(5));
                        let _ = tx.send(Job::Rule(r, waited + 1));
                    });
                }
                continue;
            }
            Ok(Job::Mcp(r)) => {
                let _ = r.answer.send(brain.serve(&r.tool, r.args));
                continue;
            }
            Ok(Job::Forget(id)) => {
                brain.forget_talk(&id);
                continue;
            }
            Ok(Job::Catalog(c)) => {
                brain.set_catalog(&c);
                let _ = to_web.send(Task::Catalog(c));
                continue;
            }
            Err(mpsc::RecvTimeoutError::Timeout) => {
                let (u, _) = partial.take().unwrap();
                if voice.alive(u.turn) {
                    brain.guess(u.turn, &u.text, u.speaker.or(asker.clone().filter(|_| u.follow_up)).as_deref());
                }
                continue;
            }
            Err(_) => return,
        };
        partial = None;
        if !voice.alive(u.turn) {
            continue;
        }
        let t = Instant::now();
        let speaker = u.speaker.or(if u.follow_up { asker.take() } else { None });
        let reply = brain.respond(u.turn, &u.text, speaker.as_deref(), u.silent);
        if !voice.alive(u.turn) && !matches!(reply, Ok(Reply::Nothing)) {
            log!("[agent] {:?}: the user moved on", u.text);
            continue;
        }
        log!("[agent] {:?} -> {reply:?} in {:.2}s", u.text, t.elapsed().as_secs_f64());
        let text = match reply {
            Ok(Reply::Say(t)) if !u.silent && !t.is_empty() => t,
            Ok(_) => {
                voice.done(u.turn);
                continue;
            }
            Err(_) => "抱歉，我这边出错了。".into(),
        };
        questions = if text.trim_end().ends_with(['？', '?']) { questions + 1 } else { 0 };
        let listen = (1..=3).contains(&questions);
        if let Err(e) = voice.say(u.turn, &text, listen) {
            log!("[agent] not spoken: {e}");
            voice.done(u.turn);
        }
        voice.over(u.turn);
        asker = speaker;
    }
}
