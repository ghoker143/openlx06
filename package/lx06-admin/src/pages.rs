//! What the pages look like. maud escapes everything that is put in; the one place that writes HTML itself is `Rich`.
use crate::live::{Run, State};
use crate::sessions::{News, Session};
use crate::text::Lang;
use maud::{html, Escaper, Markup, PreEscaped, DOCTYPE};
use serde_json::{json, Value};
use std::fmt::Write;

/// where a page that is still being written goes on
pub const HERE: &str = "<!--here-->";
/// and where there is something to write in when it is done
pub const ASK: &str = "<!--ask-->";
/// as in lx06-agent
const TZ_OFFSET: u64 = 8 * 3600;

const PAGES: [(&str, &str); 5] = [("/", "Overview"), ("/talks", "Conversations"), ("/rules", "Automations"), ("/memory", "Memory"), ("/settings", "Settings")];

fn head(l: &Lang, title: &str, refresh: Option<u32>) -> Markup {
    html! {
        head {
            meta charset="utf-8";
            meta name="viewport" content="width=device-width, initial-scale=1";
            meta name="color-scheme" content="light dark";
            @if let Some(s) = refresh { meta http-equiv="refresh" content=(s); }
            title { (l.t(title)) }
            link rel="icon" href="data:,";
            link rel="stylesheet" href="/style.css";
            script src="/app.js" defer {}
        }
    }
}

/// `at`: the entry of the navigation it belongs to.
pub fn page(l: &Lang, at: &str, news: &News, refresh: Option<u32>, inside: Markup) -> Markup {
    let title = PAGES.iter().find(|(p, _)| *p == at).map_or("Speaker", |(_, t)| t);
    html! {
        (DOCTYPE)
        html lang=(l.code) {
            (head(l, title, refresh))
            body {
                header {
                    strong { (l.t("Speaker")) }
                    nav { @for (p, t) in PAGES { a href=(p) class=[(p == at).then_some("on")] { (l.t(t)) } } }
                }
                main class=[(at == "/talks").then_some("wide")] {
                    @if !news.text.is_empty() { p role="status" class=(if news.bad { "news bad" } else { "news good" }) { (l.t(&news.text)) } }
                    (inside)
                }
            }
        }
    }
}

/// A page outside the application: something went wrong, or it is over.
pub fn note(l: &Lang, title: &str, text: &str) -> Markup {
    html! {
        (DOCTYPE)
        html lang=(l.code) {
            (head(l, title, None))
            body { main class="note" { h1 { (l.t(title)) } p { (l.t(text)) } p { a class="button" href="/login" { (l.t("Sign in")) } } } }
        }
    }
}

pub fn failed(l: &Lang, e: &str, again: &str) -> Markup {
    html! { section { p class="bad" { (l.t(e)) } a class="button" href=(again) { (l.t("Try again")) } } }
}

fn hidden(fields: &[(&str, &str)]) -> Markup {
    html! { @for (k, v) in fields { input type="hidden" name=(k) value=(v); } }
}

/// A button that does something.
fn act(l: &Lang, to: &str, label: &str, class: &str, fields: &[(&str, &str)]) -> Markup {
    html! { form method="post" action=(to) { (hidden(fields)) button class=(class) { (l.t(label)) } } }
}

/// One that asks first.
fn sure(l: &Lang, to: &str, label: &str, question: &str, fields: &[(&str, &str)]) -> Markup {
    html! {
        details class="sure" {
            summary class="button bad" { (l.t(label)) }
            form method="post" action=(to) { (hidden(fields)) span { (question) } " " button class="bad" { (l.t("Yes")) ", " (l.t(label)) } }
        }
    }
}

/// Another page between the question and the deed.
pub fn confirm(l: &Lang, question: &str, to: &str, back: &str, fields: &[(&str, &str)]) -> Markup {
    html! {
        section {
            p { (question) }
            div class="row" { (act(l, to, "Yes", "bad", fields)) a class="button" href=(back) { (l.t("Cancel")) } }
        }
    }
}

/// (year, month, day, hour, minute) in the household (Howard Hinnant's civil_from_days)
fn local(t: u64) -> (u64, u64, u64, u64, u64) {
    let t = t + TZ_OFFSET;
    let z = t / 86400 + 719_468;
    let (era, doe) = (z / 146_097, z % 146_097);
    let yoe = (doe - doe / 1460 + doe / 36524 - doe / 146_096) / 365;
    let doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    let mp = (5 * doy + 2) / 153;
    let m = if mp < 10 { mp + 3 } else { mp - 9 };
    (yoe + era * 400 + u64::from(m <= 2), m, doy - (153 * mp + 2) / 5 + 1, t % 86400 / 3600, t % 3600 / 60)
}

fn when(l: &Lang, t: &Value) -> String {
    let Some(t) = t.as_u64().filter(|t| *t > 0) else { return "—".into() };
    let ((y, m, d, h, min), now) = (local(t), local(crate::now()));
    if (y, m, d) == (now.0, now.1, now.2) { l.fill("today {}", &[&format!("{h:02}:{min:02}")]) } else { format!("{y}-{m:02}-{d:02} {h:02}:{min:02}") }
}

fn span(l: &Lang, s: u64) -> String {
    match s {
        0..60 => l.t("less than a minute").into(),
        60..3600 => l.fill("{} min", &[&(s / 60)]),
        3600..86400 => l.fill("{} h", &[&(s / 3600)]),
        _ => l.fill("{} d", &[&(s / 86400)]),
    }
}

fn s<'a>(v: &'a Value, k: &str) -> &'a str {
    v[k].as_str().unwrap_or("")
}

fn list<'a>(v: &'a Value, k: &str) -> &'a [Value] {
    v[k].as_array().map_or(&[], Vec::as_slice)
}

/// JSON, also when it comes as a text.
fn pretty(v: &Value) -> String {
    let inside = v.as_str().map(|t| serde_json::from_str::<Value>(t).map_err(|_| t.to_string()));
    match inside {
        Some(Err(t)) => t,
        Some(Ok(v)) => format!("{v:#}"),
        None => format!("{v:#}"),
    }
}

// ---------------------------------------------------------------- overview

fn line(l: &Lang, name: &str, inside: Markup) -> Markup {
    html! { div class="row" { span class="dim name" { (l.t(name)) } span class="grow" { (inside) } } }
}

fn account_line(l: &Lang, account: &Value, error: &str) -> Markup {
    html! {
        @if account["signed_in"] != true { span class="bad" { (l.t("Not signed in")) } }
        @else if !error.is_empty() { span class="bad" { (l.t(error)) } }
        @else { span class="good" { (l.fill("Signed in ({})", &[&s(account, "user")])) } }
    }
}

pub fn overview(l: &Lang, sys: &Value, agent: &Result<Value, String>) -> Markup {
    let down: Vec<&str> = list(sys, "services").iter().filter(|x| x["up"] != true).map(|x| s(x, "name")).collect();
    html! {
        section {
            h2 { (l.t("System")) }
            div class="list" {
                (line(l, "Services", html! {
                    @if down.is_empty() { span class="good" { (l.fill("All {} are running", &[&list(sys, "services").len()])) } }
                    @else { span class="bad" { (l.fill("Not running: {}", &[&down.join(", ")])) } }
                }))
                (line(l, "Slot", html! { (sys["slot"].as_str().unwrap_or("—")) }))
                (line(l, "Up for", html! { (span(l, sys["uptime"].as_u64().unwrap_or(0))) }))
                (line(l, "Free memory", html! { (sys["memory"].as_u64().unwrap_or(0) / 1024) " MB" }))
                @if let Ok(a) = agent {
                    (line(l, "Time on the speaker", html! {
                        (s(a, "time").chars().take(16).collect::<String>())
                        @if a["clock"] == false { " " span class="bad" { (l.t("not set yet")) } }
                    }))
                }
            }
        }
        section {
            h2 { (l.t("Agent")) }
            @match agent {
                Err(e) => p class="bad" { (l.t(e)) },
                Ok(a) => div class="list" {
                    (line(l, "Version", html! { (s(a, "version")) }))
                    (line(l, "Voice", html! {
                        @if a["voice"] == true { span class="good" { (l.t("Answered by the agent")) } }
                        @else { span class="bad" { (l.t("Answered by Xiaomi, or the voice service is not connected")) } }
                    }))
                    (line(l, "Model", html! { (s(a, "model")) " (" (s(a, "provider")) ")" }))
                    (line(l, "Script model", html! { (s(a, "script_model")) }))
                    (line(l, "Web search", html! {
                        (l.t(match s(a, "search") { "off" => "Switched off", "looking" => "Finding out whether the model’s service has one", "none" => "The model’s service has none", _ => "By the model’s service" }))
                        @if let w @ ("responses" | "messages" | "chat") = s(a, "search") { " (" (w) ")" }
                    }))
                    (line(l, "Mi Home account", html! { a href="/account" { (account_line(l, &a["account"], s(&a["account"], "error"))) } }))
                    (line(l, "Automations", html! { a href="/rules" { (a["rules"].as_u64().unwrap_or(0)) } }))
                    (line(l, "Log", html! { a href="/log" { (l.t("Show")) } }))
                },
            }
        }
    }
}

pub fn log(l: &Lang, log: &Value) -> Markup {
    let text = list(log, "lines").iter().filter_map(Value::as_str).collect::<Vec<_>>().join("\n");
    html! {
        section {
            h2 { (l.t("Agent log")) }
            p class="dim" { (l.t("The last 300 lines, including what was said to the speaker. Empty after the agent restarts.")) " " a href="/log" { (l.t("Reload")) } }
            div class="end tall" { pre { (text) } }
        }
    }
}

// ---------------------------------------------------------------- conversations

/// The little Markdown models use (code, bold, headings), turned into HTML as it comes.
#[derive(Default)]
struct Rich {
    /// not known yet what it means
    held: String,
    pre: bool,
    /// behind ```: the language, which is left out
    info: bool,
    code: bool,
    bold: bool,
    inside_line: bool,
}

impl Rich {
    fn feed(&mut self, text: &str, end: bool) -> String {
        self.held += text;
        let held = std::mem::take(&mut self.held);
        let (mut rest, mut out) = (held.as_str(), String::new());
        while let Some(c) = rest.chars().next() {
            // the longest mark is "#### "
            if !end && "`*#".contains(c) && rest.len() < 5 && rest.chars().all(|x| x == c) {
                break;
            }
            let mut take = c.len_utf8();
            if self.info {
                self.info = c != '\n';
            } else if rest.starts_with("```") {
                out += self.line_end();
                self.pre = !self.pre;
                self.info = self.pre;
                out += if self.pre { "<pre>" } else { "</pre>" };
                (take, self.inside_line) = (3, false);
            } else if self.pre {
                esc(&mut out, c);
            } else if c == '\n' {
                out += self.line_end();
                out.push('\n');
                self.inside_line = false;
            } else if c == '`' {
                self.code = !self.code;
                out += if self.code { "<code>" } else { "</code>" };
                self.inside_line = true;
            } else if !self.code && rest.starts_with("**") && (self.bold || rest[2..].chars().next().is_some_and(|x| !x.is_whitespace())) {
                self.bold = !self.bold;
                out += if self.bold { "<strong>" } else { "</strong>" };
                (take, self.inside_line) = (2, true);
            } else if !self.inside_line && ["# ", "## ", "### ", "#### "].iter().any(|h| rest.starts_with(h)) {
                (take, self.inside_line) = (rest.find(' ').unwrap_or(0) + 1, true);
            } else {
                esc(&mut out, c);
                self.inside_line = true;
            }
            rest = &rest[take..];
        }
        self.held = rest.into();
        if end {
            out += self.line_end();
            out += if std::mem::take(&mut self.pre) { "</pre>" } else { "" };
        }
        out
    }

    /// Neither code nor bold goes on in the next line.
    fn line_end(&mut self) -> &'static str {
        match (std::mem::take(&mut self.code), std::mem::take(&mut self.bold)) {
            (true, true) => "</code></strong>",
            (true, false) => "</code>",
            (false, true) => "</strong>",
            _ => "",
        }
    }
}

fn esc(out: &mut String, c: char) {
    let _ = Escaper::new(out).write_char(c);
}

fn rich(text: &str) -> Markup {
    PreEscaped(Rich::default().feed(text, true))
}

fn tool(l: &Lang, t: &Value) -> Markup {
    let a = &t["args"];
    let about: Vec<&str> = [s(a, "d"), [s(a, "name"), s(a, "request"), s(a, "text")].into_iter().find(|x| !x.is_empty()).unwrap_or("")].into_iter().filter(|x| !x.is_empty()).collect();
    let bad = t["error"] == true;
    html! {
        details class="tools" {
            summary class=[bad.then_some("bad")] {
                (if bad { "✗" } else { "✓" }) " " (s(t, "name")) " " (about.join(" ").chars().take(60).collect::<String>())
                " (" (l.fill("{} s", &[&t["secs"]])) ")"
            }
            pre { (pretty(a)) }
            pre { (pretty(&t["result"])) }
        }
    }
}

/// An answer, from the lines the agent sends about it.
pub struct Answer {
    lang: &'static Lang,
    said: Option<Rich>,
    round: Value,
}

impl Answer {
    pub fn new(lang: &'static Lang) -> Answer {
        Answer { lang, said: None, round: Value::Null }
    }

    /// The end of a stretch of text.
    fn close(&mut self) -> String {
        self.said.take().map_or(String::new(), |mut r| r.feed("", true) + "</div>")
    }

    pub fn take(&mut self, v: &Value) -> String {
        let l = self.lang;
        // only the last one shows (style.css)
        let status = |t: &str| html! { div class="status dim" { (t) "…" } }.into_string();
        let mut out = String::new();
        if let Some(t) = v["text"].as_str() {
            if self.said.is_none() || self.round != v["round"] {
                out += &self.close();
                out += "<div>";
                self.round = v["round"].clone();
            }
            return out + &self.said.get_or_insert_with(Rich::default).feed(t, false);
        }
        out += &self.close();
        if let Some(t) = v["doing"].as_str() {
            out += &status(&l.fill("Running {}", &[&t]));
        } else if let Some(t) = v["note"].as_str() {
            out += &status(l.t(t));
        } else if v["tool"].is_object() {
            out += &tool(l, &v["tool"]).into_string();
            out += &status(l.t("Thinking"));
        } else if let Some(e) = v["error"].as_str() {
            out += &html! { p class="bad" { (l.t(e)) } }.into_string();
        } else if v["done"] == true {
            out += "<span></span>";
        }
        out
    }
}

fn said(l: &Lang, who: &str, at: &Value, text: &str) -> Markup {
    html! { div class="dim" { (if who.is_empty() { l.t("Unknown voice") } else { who }) " · " (when(l, at)) } div class="msg me" { (text) } }
}

fn exchange(l: &Lang, x: &Value) -> Markup {
    html! { (said(l, s(x, "who"), &x["at"], s(x, "text"))) div class="msg it" { @for t in list(x, "tools") { (tool(l, t)) } (rich(s(x, "reply"))) } }
}

fn run(l: &'static Lang, r: &Run) -> Markup {
    let mut a = Answer::new(l);
    html! {
        (said(l, &r.who, &json!(r.at), &r.text))
        div class="msg it" {
            div class="status dim" { (l.t("Thinking")) "…" }
            // the rest comes from `Live::follow`
            @if r.over { @for v in &r.lines { (PreEscaped(a.take(v))) } } @else { (PreEscaped(HERE)) }
        }
    }
}

pub enum Talk<'a> {
    New,
    Saved { id: &'a str, exchanges: &'a [Value], live: bool },
    Here(&'a State),
}

/// `all`: the saved ones, as the agent lists them.
pub fn talks(l: &'static Lang, all: &Value, talk: Talk, draft: &str) -> Markup {
    let here = match &talk {
        Talk::New => None,
        Talk::Saved { id, .. } => Some(*id),
        Talk::Here(s) => s.talk.as_deref(),
    };
    let running = matches!(&talk, Talk::Here(s) if s.running());
    let days = all["days"].as_u64().unwrap_or(0);
    let head = |text: &str| html! {
        div class="row" {
            span class="dim grow" { (l.t(text)) }
            @if let (Some(id), false) = (here, running) { (sure(l, "/talks/remove", "Delete", l.t("Delete this conversation?"), &[("id", id)])) }
        }
    };
    html! {
        div class="talks" {
            section class="side" {
                div class="row" {
                    a class="button main" href="/talks" { (l.t("New")) }
                    @if !list(all, "talks").is_empty() { (sure(l, "/talks/clear", "Delete all", l.t("Delete every saved conversation?"), &[])) }
                }
                p class="dim" { a href="/settings" { @if days > 0 { (l.fill("Kept for {} days", &[&days])) } @else { (l.t("Conversations are not kept")) } } }
                @for t in list(all, "talks") {
                    a class=(if here == t["id"].as_str() { "item on" } else { "item" }) href={ "/talks/" (s(t, "id")) } {
                        span { (s(t, "title")) }
                        span class="dim" {
                            (l.t(if t["from"] == "web" { "Web" } else { "Voice" })) " · " (when(l, &t["at"])) " · " (t["count"])
                            @if t["live"] == true { " · " (l.t("going on")) }
                        }
                    }
                }
            }
            section class="chat" {
                // sent before the answer comes, shown below it, and hidden by the form that follows (style.css)
                @if running { div class="stop" { (act(l, "/talks/stop", "Stop", "", &[])) } }
                div class="flow end" {
                    div {
                        @match &talk {
                            Talk::New => p class="dim" { (l.t("Conversations here and at the speaker do not touch each other. Have a complicated scene designed, a script explained, or find out why an automation did nothing. What you ask for is really done; locks and cameras can only be looked at.")) },
                            Talk::Saved { exchanges, live, .. } => {
                                (head(if *live { "Going on at the speaker. It can be continued here five minutes after it ends." } else { "You can go on with this conversation." }))
                                @for x in *exchanges { (exchange(l, x)) }
                            },
                            Talk::Here(state) => {
                                (head(if running { "The answer goes on if you leave this page." } else { "You can go on with this conversation." }))
                                @for x in &state.before { (exchange(l, x)) }
                                @for r in &state.runs { (run(l, r)) }
                            },
                        }
                    }
                }
                @if running { (PreEscaped(ASK)) } @else { (ask(l, here, draft)) }
            }
        }
    }
}

pub fn ask(l: &Lang, talk: Option<&str>, draft: &str) -> Markup {
    html! {
        form class="ask" method="post" action="/talks/send" {
            @if let Some(id) = talk { (hidden(&[("talk", id)])) }
            textarea name="text" required maxlength="8000" autofocus placeholder=(l.t("Write to the agent of the speaker, in any language")) aria-label=(l.t("Message")) { (draft) }
            button class="main" { (l.t("Send")) }
        }
    }
}

// ---------------------------------------------------------------- automations

fn trigger(l: &Lang, w: &Value, name: &dyn Fn(&str) -> String) -> String {
    let compact = |v: &Value| if v.as_object().is_some_and(|o| o.is_empty()) || v.is_null() { String::new() } else { format!(" {v}") };
    if let Some(t) = w["time"].as_object() {
        const DAYS: [&str; 7] = ["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"];
        let (m, days) = (t["minute"].as_u64().unwrap_or(0), t.get("days").and_then(Value::as_array).map_or(&[][..], Vec::as_slice));
        let days: Vec<&str> = days.iter().filter_map(|d| DAYS.get((d.as_u64()? as usize).checked_sub(1)?)).map(|d| l.t(d)).collect();
        return format!("{} {:02}:{:02}", if days.is_empty() { l.t("every day").into() } else { days.join(", ") }, m / 60, m % 60);
    }
    if w["event"].is_object() {
        let e = &w["event"];
        return l.fill("{} reports event {}", &[&name(s(e, "did")), &format!("{}.{}{}", e["siid"], e["eiid"], compact(&e["args"]))]);
    }
    let p = &w["property"];
    let what = format!("{} {}.{}", name(s(p, "did")), p["siid"], p["piid"]);
    if p["op"] == "changed" { l.fill("{} changes", &[&what]) } else { format!("{what} {}{}", s(p, "op"), compact(&p["value"])) }
}

pub fn rules(l: &Lang, all: &Value) -> Markup {
    let name = |d: &str| all["devices"][d].as_str().map(str::to_string).unwrap_or_else(|| l.t(if d.is_empty() { "the speaker" } else { "some device" }).into());
    let field = |label: &str, text: &str| html! { @if !text.is_empty() { div { span class="dim" { (l.t(label)) ": " } (text) } } };
    html! {
        section {
            h2 { (l.t("Automations")) }
            p class="dim" { (l.t("To make or change one, say what you want in a conversation, here or at the speaker. It is tried in simulated scenes before it is switched on.")) }
            @if list(all, "rules").is_empty() { p { (l.t("There are none yet.")) } }
            div class="list" {
                @for r in list(all, "rules") {
                    @let id = r["id"].to_string();
                    @let title = if s(r, "name").is_empty() { l.fill("No. {}", &[&id]) } else { s(r, "name").into() };
                    @let off = r["off"] == true;
                    div {
                        div class="row" {
                            strong class="grow" { (title) }
                            @for (k, t) in [("running", "running"), ("off", "off"), ("once", "only once")] { @if r[k] == true { span class="tag" { (l.t(t)) } } }
                            (act(l, "/rules/off", if off { "Switch on" } else { "Switch off" }, "", &[("id", &id), ("off", if off { "" } else { "1" })]))
                            (sure(l, "/rules/remove", "Delete", &l.fill("Delete “{}”?", &[&title]), &[("id", &id)]))
                        }
                        (field("When", &trigger(l, &r["when"], &name)))
                        (field("Asked for", s(r, "request")))
                        (field("Says", s(r, "speak")))
                        (field("Task for the model", s(r, "task")))
                        @for d in list(r, "do") {
                            @let args = d["args"].as_object().map(|a| a.iter().filter(|(k, _)| *k != "d").map(|(k, v)| format!("{k}={v}")).collect::<Vec<_>>().join(" ")).unwrap_or_default();
                            (field("Does", &format!("{} {} {args}", s(d, "tool"), name(s(&d["args"], "d")))))
                        }
                        @if !s(r, "script").is_empty() {
                            details {
                                summary { (l.t("Script")) }
                                p class="dim" { @for (k, d) in r["devices"].as_object().into_iter().flatten() { code { (k) } " = " (name(d.as_str().unwrap_or(""))) " " } }
                                pre { (s(r, "script")) }
                            }
                            a href={ "/rules/" (id) } { (l.t("Trial before it was switched on")) }
                        }
                        @let past = list(r, "history");
                        details {
                            summary { (l.fill("Last runs ({})", &[&past.len()])) }
                            @if past.is_empty() { p class="dim" { (l.t("It has not run yet.")) } }
                            @else { pre { @for h in past.iter().rev() { (pretty(h)) "\n" } } }
                        }
                    }
                }
            }
        }
    }
}

pub fn trial(l: &Lang, t: &Value) -> Markup {
    html! {
        section {
            h2 { (l.t("Trial before it was switched on")) }
            div class="list" {
                @for x in list(t, "scenes") {
                    div {
                        (s(x, "about"))
                        pre { @for t in list(x, "trace") { (t.as_str().map_or_else(|| t.to_string(), str::to_string)) "\n" } }
                        @if !x["error"].is_null() { p class="bad" { (x["error"].as_str().map_or_else(|| x["error"].to_string(), str::to_string)) } }
                    }
                }
            }
            p { a class="button" href="/rules" { (l.t("Back")) } }
        }
    }
}

// ---------------------------------------------------------------- memory

pub fn memory(l: &Lang, all: &Value) -> Markup {
    let fields = |f: &Value| html! {
        input class="short" name="about" value=(s(f, "about")) maxlength="20" placeholder=(l.t("the family")) aria-label=(l.t("About whom"));
        input class="grow" name="text" value=(s(f, "text")) maxlength="120" required placeholder=(l.t("One sentence that can stand alone")) aria-label=(l.t("Content"));
    };
    html! {
        section {
            h2 { (l.t("Long-term memory")) }
            p class="dim" { (l.t("Part of every conversation. At most 120 characters each.")) }
            div class="list" {
                @for f in list(all, "facts") {
                    @let id = f["id"].to_string();
                    div class="row" {
                        form class="row grow" method="post" action="/memory/set" { (hidden(&[("id", &id)])) (fields(f)) button { (l.t("Save")) } }
                        (sure(l, "/memory/remove", "Delete", l.t("Delete this memory?"), &[("what", &format!("m{id}"))]))
                    }
                }
                form class="row" method="post" action="/memory/add" { (fields(&Value::Null)) button class="main" { (l.t("Add")) } }
            }
        }
        section {
            h2 { (l.t("Learned commands")) }
            p class="dim" { (l.t("Commands that were said once and checked. The next time they are carried out at once, without the model. If one does the wrong thing, forget it.")) }
            @if list(all, "skills").is_empty() { p { (l.t("There are none yet.")) } }
            div class="list" {
                @for k in list(all, "skills") {
                    div {
                        div class="dim" { (l.fill("Answer: “{}”", &[&s(k, "reply")])) @if !s(k, "scope").is_empty() { " · " (l.fill("only for {}", &[&s(k, "scope")])) } }
                        div class="row" { @for p in list(k, "phrases").iter().filter_map(Value::as_str) { code { (p) } (sure(l, "/memory/remove", "Forget", &l.fill("Forget “{}”?", &[&p]), &[("what", p)])) } }
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------- settings

pub enum Kind {
    Text,
    Number,
    Secret,
    Check,
    One(&'static [&'static str]),
}

pub struct Field {
    pub key: &'static str,
    label: &'static str,
    pub kind: Kind,
    hint: &'static str,
}

const fn f(key: &'static str, label: &'static str, kind: Kind, hint: &'static str) -> Field {
    Field { key, label, kind, hint }
}

pub struct Form {
    /// /settings/…
    pub name: &'static str,
    title: &'static str,
    hint: &'static str,
    pub fields: &'static [Field],
}

pub static FORMS: [Form; 4] = [
    Form { name: "model", title: "Model", hint: "It is asked something before anything is saved, which can take a minute; without a proper answer nothing changes. Then the agent restarts within seconds, and automations that are waiting go on.", fields: &[
        f("provider", "Interface", Kind::One(&["openai-chat", "openai-responses", "anthropic"]), ""), f("model", "Model", Kind::Text, ""), f("base_url", "Address", Kind::Text, "empty: the provider's own"),
        f("api_key", "Key", Kind::Secret, ""), f("effort", "Effort", Kind::Text, "such as none, low, high"), f("max_tokens", "Longest answer (tokens)", Kind::Number, ""), f("context", "Context (tokens)", Kind::Number, "empty: asked of the provider"),
        f("timeout", "Timeout (seconds)", Kind::Number, ""), f("web_search", "Web search, if the model’s service has one", Kind::Check, ""), f("max_volume", "Volume limit", Kind::Number, "")] },
    Form { name: "script", title: "Script model", hint: "Writes the scripts of automations; it may be slower and stronger. What is empty is as above.", fields: &[
        f("script.provider", "Interface", Kind::One(&["", "openai-chat", "openai-responses", "anthropic"]), ""), f("script.model", "Model", Kind::Text, ""), f("script.base_url", "Address", Kind::Text, ""),
        f("script.api_key", "Key", Kind::Secret, ""), f("script.effort", "Effort", Kind::Text, "high"), f("script.max_tokens", "Longest answer (tokens)", Kind::Number, "32000")] },
    Form { name: "speech", title: "Speech", hint: "The speaker says a sentence with a new voice before it is saved; when nothing is heard, nothing changes. If the voice fails later, Xiaomi’s takes over. What Xiaomi answers itself always has Xiaomi’s voice, and Xiaomi does the listening. Then the voice service restarts within seconds.", fields: &[
        f("speech.tts.provider", "Voice", Kind::One(&["xiaomi", "wyoming", "openai"]), ""), f("speech.wyoming.tts", "Wyoming: address", Kind::Text, "tcp://192.168.1.2:10200"), f("speech.wyoming.voice", "Wyoming: voice", Kind::Text, "empty: the server’s own"),
        f("speech.openai.url", "OpenAI interface: address", Kind::Text, "https://api.example.com/v1"), f("speech.openai.key", "OpenAI interface: key", Kind::Secret, ""), f("speech.openai.model", "OpenAI interface: model", Kind::Text, "tts-1"),
        f("speech.openai.voice", "OpenAI interface: voice", Kind::Text, "alloy"), f("speech.brain", "Who answers", Kind::One(&["agent", "xiaomi"]), ""), f("speech.wake.sound", "Sound after the wake word", Kind::One(&["stock", "chime", "none"]), "")] },
    Form { name: "music", title: "Music Assistant", hint: "Without it, Xiaomi plays the music.", fields: &[f("music.url", "Address", Kind::Text, "http://192.168.1.2:8095"), f("music.token", "Token", Kind::Secret, "")] },
];

fn setting(l: &Lang, x: &Field, now: &Value, offered: &[Value]) -> Markup {
    let value = now.as_str().map_or_else(|| if now.is_null() { String::new() } else { now.to_string() }, str::to_string);
    html! {
        label for=(x.key) { (l.t(x.label)) }
        @match &x.kind {
            Kind::One(all) => select id=(x.key) name=(x.key) {
                @if !value.is_empty() && !all.contains(&value.as_str()) { option value=(value) selected { (value) } }
                @for o in *all { option value=(o) selected[*o == value] { (if o.is_empty() { l.t("(as above)") } else { o }) } } },
            Kind::Check => input id=(x.key) name=(x.key) type="checkbox" value="1" checked[*now == true];,
            Kind::Secret => input id=(x.key) name=(x.key) type="password" autocomplete="new-password" placeholder=(l.t(if *now == true { "Set; fill in only to replace it" } else { "Not set" }));,
            Kind::Number => input id=(x.key) name=(x.key) type="number" min="0" value=(value) placeholder=(l.t(x.hint));,
            Kind::Text if !offered.is_empty() => {
                input id=(x.key) name=(x.key) value=(value) placeholder=(l.t(x.hint)) list="offered";
                datalist id="offered" { @for o in offered { option value=(o.as_str().unwrap_or("")); } }
            },
            Kind::Text => input id=(x.key) name=(x.key) value=(value) placeholder=(l.t(x.hint));,
        }
    }
}

pub fn settings(l: &Lang, config: &Value, voices: &[Value], mcp: &Value, sessions: &[Session], me: &Session, news: &News) -> Markup {
    let port = s(mcp, "listen").rsplit(':').next().unwrap_or("");
    html! {
        section {
            h2 { (l.t("Kept conversations")) }
            p class="dim" { (l.t("For how many days conversations are kept, those of the voice too. 0: not at all, and what there is goes. Over 2 MB the oldest go first.")) }
            form class="row" method="post" action="/settings/days" {
                input class="short" name="days" type="number" min="0" max="365" required value=(config["talk_days"]) aria-label=(l.t("Days"));
                (l.t("days")) button class="main" { (l.t("Save")) }
            }
        }
        section {
            h2 { (l.t("Mi Home account")) }
            a class="button" href="/account" { (l.t("Account and sign-in")) }
        }
        // the voice service may be away
        @for x in FORMS.iter().filter(|x| !config["set"][x.fields[0].key].is_null()) {
            section {
                h2 { (l.t(x.title)) }
                p class="dim" { (l.t(x.hint)) }
                form method="post" action={ "/settings/" (x.name) } autocomplete="off" {
                    div class="form" { @for y in x.fields { (setting(l, y, &config["set"][y.key], if y.key == "speech.wyoming.voice" { voices } else { &[] })) } }
                    p { button class="main" { (l.t("Check and save")) } }
                }
                @if x.name == "music" && !s(&config["set"], "music.url").is_empty() { (sure(l, "/settings/music-off", "Remove", l.t("Remove the music server? Xiaomi plays the music then."), &[])) }
            }
        }
        section id="tokens" {
            h2 { (l.t("MCP tokens")) }
            p class="dim" { (l.fill("For other agents to use the speaker: http://<address of the speaker>:{}/mcp. Not encrypted, only for the network at home. Changes count at once.", &[&port])) }
            @if let Some((name, token)) = &news.token { p class="good" { (l.fill("The token of “{}”. It is shown only this once:", &[name])) } pre { (token) } }
            div class="list" {
                @for c in list(mcp, "clients") {
                    div class="row" {
                        span class="grow" { (s(c, "name")) @if c["fixed"] == true { " " span class="tag" { (l.t("in agent.toml")) } } }
                        span class="dim" {
                            @if c["created"].as_u64().unwrap_or(0) > 0 { (l.fill("made {}", &[&when(l, &c["created"])])) " · " }
                            @if c["used"].as_u64().unwrap_or(0) > 0 { (l.fill("last used {}", &[&when(l, &c["used"])])) } @else { (l.t("not used since the start")) }
                        }
                        (sure(l, "/tokens/revoke", "Revoke", &l.fill("Revoke “{}”? Its agent loses the connection at once.", &[&s(c, "name")]), &[("name", s(c, "name"))]))
                    }
                }
                form class="row" method="post" action="/tokens/add" {
                    input class="grow" name="name" required maxlength="40" placeholder=(l.t("Who uses it, such as “Home automation on the laptop”")) aria-label=(l.t("Name"));
                    button class="main" { (l.t("Make a token")) }
                }
            }
        }
        section {
            h2 { (l.t("Signed-in browsers")) }
            p class="dim" { (l.t("Signed out after 24 hours without use, and after 7 days in any case.")) }
            div class="list" {
                @for x in sessions {
                    @let mine = x.name == me.name;
                    div class="row" {
                        span class="grow" { (x.who.name) " · " (browser(l, &x.browser)) @if mine { " " span class="tag" { (l.t("this browser")) } } }
                        span class="dim" { (x.client) " · " (l.fill("signed in {}", &[&when(l, &json!(x.at))])) " · " (l.fill("used {} ago", &[&span(l, x.seen.elapsed().as_secs())])) }
                        @if !mine { (act(l, "/sessions/end", "Sign out", "bad", &[("id", &x.name)])) }
                    }
                }
            }
            div class="row" {
                (act(l, "/logout", "Sign out", "", &[]))
                @if sessions.len() > 1 { (act(l, "/sessions/clear", "Sign out all others", "bad", &[])) }
            }
        }
    }
}

fn browser(l: &Lang, agent: &str) -> String {
    let find = |all: &[&'static str]| all.iter().find(|n| agent.contains(**n)).copied();
    // most of them claim to be all that follow in this list
    let parts = [find(&["Edg", "Firefox", "Chrome", "Safari"]), find(&["Windows", "Android", "iPhone", "iPad", "Mac OS", "Linux"])];
    let known: Vec<&str> = parts.into_iter().flatten().collect();
    if known.is_empty() { l.t("unknown browser").into() } else { known.join(" · ") }
}

/// Is somebody expected to scan the code?
pub fn waiting(account: &Value) -> bool {
    account["login"]["state"] == "waiting" && account["login"]["until"].as_u64().unwrap_or(0) > crate::now()
}

pub fn account(l: &Lang, a: &Value) -> Markup {
    let login = &a["login"];
    html! {
        section {
            h2 { (l.t("Mi Home account")) }
            p { (account_line(l, &a["account"], s(a, "error"))) @if !a["account"]["since"].is_null() { " " span class="dim" { (l.fill("credentials of {}", &[&when(l, &a["account"]["since"])])) } } }
            @if waiting(a) {
                p { (l.t("Scan this with the Mi Home app and confirm on the phone:")) }
                (qr(list(login, "qr")))
            } @else {
                @if login["state"] == "done" { p class="good" { (l.t("Signed in. The list of devices is being updated.")) } }
                @if login["state"] == "failed" { p class="bad" { (l.t(s(login, "error"))) } }
                (act(l, "/account/login", if a["account"]["signed_in"] == true { "Sign in again" } else { "Sign in" }, "main", &[]))
            }
        }
    }
}

/// `rows` of 0 and 1.
fn qr(rows: &[Value]) -> Markup {
    let n = rows.len() + 8;
    let mut path = String::new();
    for (y, r) in rows.iter().enumerate() {
        for (x, _) in r.as_str().unwrap_or("").bytes().enumerate().filter(|(_, c)| *c == b'1') {
            let _ = write!(path, "M{} {}h1v1h-1z", x + 4, y + 4);
        }
    }
    html! { svg class="qr" viewBox={ "0 0 " (n) " " (n) } shape-rendering="crispEdges" { path d=(path) fill="#000" {} } }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn markdown_as_it_comes() {
        let text = "## Head <b>\n**bold `a**b`** 2 ** 3 `x\nnext**\n```rhai\nset(a, \"**\"); // `1`\n```\n- *it* # no\n**open";
        let html = "Head &lt;b&gt;\n<strong>bold <code>a**b</code></strong> 2 ** 3 <code>x</code>\nnext**\n<pre>set(a, &quot;**&quot;); // `1`\n</pre>\n- *it* # no\n<strong>open</strong>";
        assert_eq!(rich(text).into_string(), html);
        for n in 1..8 {
            let (mut r, mut out) = (Rich::default(), String::new());
            let all: Vec<char> = text.chars().collect();
            for c in all.chunks(n) {
                out += &r.feed(&c.iter().collect::<String>(), false);
            }
            assert_eq!(out + &r.feed("", true), html, "in pieces of {n}");
        }
        assert_eq!(rich("**").into_string() + &rich("`").into_string(), "**<code></code>");
    }

    #[test]
    fn nothing_gets_in() {
        let evil = "<script>\"'&";
        let l = crate::text::choose("");
        let x = json!({"who": evil, "text": evil, "reply": evil, "tools": [{"name": evil, "args": {"d": evil}, "result": evil, "secs": 1}]});
        let mut a = Answer::new(l);
        let live: String = [json!({"text": evil}), json!({"doing": evil}), json!({"note": evil}), json!({"tool": x["tools"][0]}), json!({"error": evil})].iter().map(|v| a.take(v)).collect();
        assert!(!exchange(l, &x).into_string().contains("<script") && !live.contains("<script"), "{live}");
        assert_eq!(live.matches("<div").count(), live.matches("</div").count());
    }

    #[test]
    fn times() {
        assert_eq!(local(1_766_505_540), (2025, 12, 23, 23, 59));
        assert_eq!(local(951_753_600), (2000, 2, 29, 0, 0));
    }
}
