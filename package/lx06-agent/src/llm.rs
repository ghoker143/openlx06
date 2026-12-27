//! Provider adapters. The brain owns the loop; each adapter keeps its *native* history so
//! provider-specific items (Anthropic thinking blocks, OpenAI reasoning items) replay verbatim.
use crate::config::Config;
use serde_json::{json, Value};
use std::io::{BufRead, BufReader};
use std::sync::{mpsc, Arc, Weak};
use std::time::Duration;

pub struct Tool {
    pub name: &'static str,
    pub description: &'static str,
    pub parameters: Value,
}

pub struct Call {
    pub id: String,
    pub name: String,
    pub args: Option<Value>, // None -> not valid JSON object
    pub raw: String,
}

#[derive(Debug, PartialEq)]
pub enum Stop {
    End,
    Tool,
    MaxTokens,
    Refusal,
    Other,
}

/// What an answer brings, as it comes. Calls can run before the answer is complete.
pub enum Event {
    Text(String),
    Call(Call),
    End(Result<Done, String>),
}

/// A complete answer.
pub struct Done {
    /// for the history, in the provider's own words
    pub items: Vec<Value>,
    pub stop: Stop,
    pub usage: String,
    /// the context this took, answer included; 0: the provider did not say
    pub tokens: u64,
}

/// Dropping it abandons the request.
pub struct Answer {
    events: mpsc::Receiver<Event>,
    _wanted: Arc<()>,
}

impl Answer {
    pub fn recv_timeout(&self, t: Duration) -> Result<Event, mpsc::RecvTimeoutError> {
        self.events.recv_timeout(t)
    }
}

pub trait Provider: Send {
    fn reset(&mut self);
    /// Replace the system prompt (long-term memory changed). Invalidates the prompt cache once.
    fn set_system(&mut self, system: String);
    /// The same for the tools.
    fn set_tools(&mut self, tools: &[Tool]);
    fn add_user(&mut self, text: &str);
    /// Ask with the history as it is. `state` goes along with the last sentence of the user, but not into the history.
    fn ask(&self, state: &str) -> Answer;
    /// Keep an answer.
    fn add(&mut self, items: Vec<Value>);
    fn add_tool_results(&mut self, results: &[(String, String, bool)]);
    /// Close a turn with our own assistant text (fast path: reply spoken without another model call).
    fn add_assistant(&mut self, text: &str);
    fn len(&self) -> usize;
    /// Forget everything after the first `len` items: a half-finished exchange would poison the next request.
    fn rewind(&mut self, len: usize);
    /// Ask for something about the first `len` items, which stay as they are. Nobody waits for the answer.
    fn ask_aside(&self, len: usize, request: &str) -> Answer;
    /// Put a summary in the place of the first `len` items.
    fn replace(&mut self, len: usize, summary: &str);
}

/// What takes the place of the summarized items: an exchange, so that the roles go on alternating. Always SUMMARY items.
pub const SUMMARY: usize = 2;
fn summary_items(summary: &str) -> [Value; SUMMARY] {
    [json!({"role": "user", "content": summary}), json!({"role": "assistant", "content": "好的，我记得。"})]
}

/// How many tokens the model can take, if its provider says so in the list of models. Every vendor has its own name for it.
pub fn context(c: &Config) -> Option<u64> {
    let http = ureq::AgentBuilder::new().timeout(Duration::from_secs(15)).build();
    let get = |url: &str| -> Option<Value> {
        let mut rq = http.get(url);
        if c.provider == "anthropic" {
            rq = rq.set("x-api-key", &c.api_key).set("anthropic-version", ANTHROPIC_VERSION);
        } else {
            rq = rq.set("authorization", &format!("Bearer {}", c.api_key));
        }
        rq.call().ok()?.into_json().ok()
    };
    let base = if c.provider == "anthropic" { format!("{}/v1", anthropic_base(c)) } else { openai_base(c) };
    // the list first: a model may have a slash in its name
    let list = get(&format!("{base}/models")).unwrap_or_default();
    let listed = list["data"].as_array().into_iter().flatten().find(|m| m["id"] == c.model.as_str()).and_then(limit);
    listed.or_else(|| limit(&get(&format!("{base}/models/{}", c.model))?))
}

fn limit(m: &Value) -> Option<u64> {
    const NAMES: [&str; 8] = ["context_length", "context_window", "max_input_tokens", "max_context_length", "max_context_tokens",
                              "max_model_len", "context_size", "context"];
    [m, &m["limit"], &m["top_provider"], &m["model_info"], &m["metadata"]].iter()
        .find_map(|o| NAMES.iter().find_map(|n| o[n].as_u64().filter(|v| *v >= 1000)))
}

pub fn make(system: String, tools: &[Tool], c: Config) -> Result<Box<dyn Provider>, String> {
    let http = ureq::AgentBuilder::new().timeout(Duration::from_secs(c.timeout)).build();
    Ok(match c.provider.as_str() {
        "anthropic" => Box::new(Anthropic::new(system, tools, c, http)),
        "openai-responses" => Box::new(Responses::new(system, tools, c, http)),
        "openai-chat" => Box::new(Chat::new(system, tools, c, http)),
        p => return Err(format!("unknown provider {p}")),
    })
}

/// The history with `state` after the user's last sentence. Older sentences go without: what was true then is not now.
fn with_state(h: &[Value], state: &str) -> Vec<Value> {
    let mut h = h.to_vec();
    if let Some(m) = h.iter_mut().rev().find(|m| m["role"] == "user" && m["content"].is_string()) {
        m["content"] = json!(format!("{}{state}", m["content"].as_str().unwrap()));
    }
    h
}

/// Providers now and then take many seconds to begin. After this long without a word the same is asked once more,
/// and whoever begins first is listened to.
const HEDGE: Duration = Duration::from_millis(1000);

struct Request {
    /// ask twice when it is slow to begin? Otherwise there is time: nobody waits
    urgent: bool,
    http: ureq::Agent,
    url: String,
    headers: Vec<(&'static str, String)>,
    body: String,
    read: fn(ureq::Response, &dyn Fn(Event) -> bool) -> Result<Done, String>,
}

impl Request {
    fn send(self) -> Answer {
        let (tx, events) = mpsc::channel();
        let wanted = Arc::new(());
        let w = Arc::downgrade(&wanted);
        std::thread::spawn(move || Arc::new(self).run(tx, w));
        Answer { events, _wanted: wanted }
    }

    fn run(self: Arc<Self>, out: mpsc::Sender<Event>, wanted: Weak<()>) {
        let (tx, rx) = mpsc::channel::<(usize, bool, Event)>();
        let start = |n: usize| {
            let (me, tx) = (self.clone(), tx.clone());
            std::thread::spawn(move || {
                let (retry, r) = match me.once(&|e| tx.send((n, false, e)).is_ok()) {
                    Ok(d) => (false, Ok(d)),
                    Err((retry, e)) => (retry, Err(e)),
                };
                let _ = tx.send((n, retry, Event::End(r)));
            });
        };
        start(0);
        let (mut started, mut failed, mut chosen) = (1, 0, None);
        loop {
            let e = if self.urgent && started == 1 && chosen.is_none() { rx.recv_timeout(HEDGE).ok() } else { rx.recv().ok() };
            let Some((n, retry, e)) = e else {
                if wanted.strong_count() == 0 {
                    return;
                }
                crate::log!("[llm] slow, asking again");
                start(1);
                started = 2;
                continue;
            };
            if chosen.is_some_and(|c| c != n) {
                continue;
            }
            if chosen.is_none() {
                if let Event::End(Err(e)) = &e {
                    failed += 1;
                    if started == 1 && retry {
                        crate::log!("[llm] asking again: {e}");
                        start(1);
                        started = 2;
                    }
                    if failed < started {
                        continue;
                    }
                }
                chosen = Some(n);
            }
            let end = matches!(e, Event::End(_));
            if out.send(e).is_err() || end {
                return;
            }
        }
    }

    /// Err((worth a retry, message))
    fn once(&self, on: &dyn Fn(Event) -> bool) -> Result<Done, (bool, String)> {
        let mut rq = self.http.post(&self.url).set("content-type", "application/json");
        if !self.urgent {
            rq = rq.timeout(Duration::from_secs(400));
        }
        for (k, v) in &self.headers {
            rq = rq.set(k, v);
        }
        match rq.send_string(&self.body) {
            Ok(r) => (self.read)(r, on).map_err(|e| (true, e)),
            Err(ureq::Error::Status(code, r)) => {
                let s = r.into_string().unwrap_or_default();
                Err((matches!(code, 429 | 500 | 502 | 503 | 504 | 529), format!("HTTP {code}: {}", s.chars().take(300).collect::<String>())))
            }
            Err(e) => Err((true, format!("transport: {e}"))),
        }
    }
}

/// Not every vendor takes an empty list.
fn without_empty_tools(body: &mut Value) {
    if body["tools"].as_array().is_some_and(Vec::is_empty) {
        body.as_object_mut().unwrap().remove("tools");
    }
}

/// Not streamed: everything at once.
fn whole(r: ureq::Response) -> Result<Value, String> {
    let s = r.into_string().map_err(|e| format!("read body: {e}"))?;
    serde_json::from_str(&s).map_err(|e| format!("bad JSON: {e}: {}", s.chars().take(200).collect::<String>()))
}

fn parse_args(s: &str) -> Option<Value> {
    serde_json::from_str::<Value>(if s.is_empty() { "{}" } else { s }).ok().filter(|v| v.is_object())
}

fn sum(usage: &Value, of: &[&str]) -> u64 {
    of.iter().filter_map(|k| usage[k].as_u64()).sum()
}

fn s(v: &Value) -> String {
    match v {
        Value::Null => "-".into(),
        v => v.to_string(),
    }
}

// ---------------- Anthropic Messages (raw HTTP; no official Rust SDK) ----------------
pub const ANTHROPIC_VERSION: &str = "2026-10-21";

pub fn anthropic_base(c: &Config) -> String {
    c.base_url.clone().unwrap_or_else(|| "https://api.anthropic.com".into()).trim_end_matches('/').to_string()
}

struct Anthropic {
    c: Config,
    http: ureq::Agent,
    system: Value,
    tools: Value,
    h: Vec<Value>,
    fallback: bool,
}

impl Anthropic {
    fn new(system: String, tools: &[Tool], c: Config, http: ureq::Agent) -> Self {
        // server-side model fallback only against the first-party endpoint
        let fallback = c.base_url.is_none();
        Anthropic {
            system: json!([{"type": "text", "text": system, "cache_control": {"type": "ephemeral"}}]),
            tools: Self::tools(tools),
            h: vec![],
            fallback,
            c,
            http,
        }
    }

    fn tools(tools: &[Tool]) -> Value {
        tools.iter().map(|t| json!({"name": t.name, "description": t.description, "input_schema": t.parameters, "strict": true})).collect()
    }

    fn request(&self, h: Vec<Value>, urgent: bool) -> Answer {
        let mut body = json!({"model": self.c.model, "max_tokens": self.c.max_tokens, "system": self.system,
                              "tools": self.tools, "messages": h});
        without_empty_tools(&mut body);
        if let Some(e) = &self.c.effort {
            body["output_config"] = json!({"effort": e});
        }
        let mut headers = vec![
            ("x-api-key", self.c.api_key.clone()),
            ("anthropic-version", ANTHROPIC_VERSION.to_string()),
        ];
        if self.fallback {
            body["fallbacks"] = json!("default");
            headers.push(("anthropic-beta", "server-side-fallback-2026-07-01".into()));
        }
        let url = format!("{}/v1/messages", anthropic_base(&self.c));
        Request { urgent, http: self.http.clone(), url, headers, body: body.to_string(), read: read_anthropic }.send()
    }
}

impl Provider for Anthropic {
    fn reset(&mut self) {
        self.h.clear();
    }
    fn set_system(&mut self, system: String) {
        self.system = json!([{"type": "text", "text": system, "cache_control": {"type": "ephemeral"}}]);
    }
    fn set_tools(&mut self, tools: &[Tool]) {
        self.tools = Self::tools(tools);
    }
    fn add_user(&mut self, text: &str) {
        self.h.push(json!({"role": "user", "content": text}));
    }
    fn ask(&self, state: &str) -> Answer {
        self.request(with_state(&self.h, state), !self.c.patient)
    }
    fn add_tool_results(&mut self, results: &[(String, String, bool)]) {
        let c: Vec<Value> = results
            .iter()
            .map(|(id, out, err)| json!({"type": "tool_result", "tool_use_id": id, "content": out, "is_error": err}))
            .collect();
        self.h.push(json!({"role": "user", "content": c}));
    }
    fn add(&mut self, items: Vec<Value>) {
        self.h.extend(items);
    }
    fn add_assistant(&mut self, text: &str) {
        self.h.push(json!({"role": "assistant", "content": text}));
    }
    fn len(&self) -> usize {
        self.h.len()
    }
    fn rewind(&mut self, len: usize) {
        self.h.truncate(len);
    }
    fn ask_aside(&self, len: usize, request: &str) -> Answer {
        let mut h = self.h[..len].to_vec();
        h.push(json!({"role": "user", "content": request}));
        self.request(h, false)
    }
    fn replace(&mut self, len: usize, summary: &str) {
        self.h.splice(..len, summary_items(summary));
    }
}

fn read_anthropic(r: ureq::Response, on: &dyn Fn(Event) -> bool) -> Result<Done, String> {
    let r = whole(r)?;
    for b in r["content"].as_array().into_iter().flatten() {
        on(match b["type"].as_str() {
            Some("text") => Event::Text(b["text"].as_str().unwrap_or("").into()),
            Some("tool_use") => Event::Call(Call {
                id: b["id"].as_str().unwrap_or("").into(),
                name: b["name"].as_str().unwrap_or("").into(),
                args: Some(b["input"].clone()).filter(|v| v.is_object()),
                raw: b["input"].to_string(),
            }),
            _ => continue,
        });
    }
    let stop = match r["stop_reason"].as_str() {
        Some("end_turn") => Stop::End,
        Some("tool_use") => Stop::Tool,
        Some("max_tokens") => Stop::MaxTokens,
        Some("refusal") => Stop::Refusal,
        _ => Stop::Other,
    };
    let u = &r["usage"];
    Ok(Done {
        items: vec![json!({"role": "assistant", "content": r["content"]})],
        stop,
        usage: format!("model={} in={} cache_read={} out={}", r["model"].as_str().unwrap_or("?"),
                       s(&u["input_tokens"]), s(&u["cache_read_input_tokens"]), s(&u["output_tokens"])),
        tokens: sum(u, &["input_tokens", "cache_read_input_tokens", "cache_creation_input_tokens", "output_tokens"]),
    })
}

// ---------------- OpenAI Responses (stateless: store=false) ----------------
struct Responses {
    c: Config,
    http: ureq::Agent,
    system: String,
    tools: Value,
    h: Vec<Value>,
}

impl Responses {
    fn new(system: String, tools: &[Tool], c: Config, http: ureq::Agent) -> Self {
        Responses { c, http, system, tools: Self::tools(tools), h: vec![] }
    }

    fn tools(tools: &[Tool]) -> Value {
        tools.iter().map(|t| json!({"type": "function", "name": t.name, "description": t.description, "parameters": t.parameters})).collect()
    }

    fn request(&self, h: Vec<Value>, urgent: bool) -> Answer {
        let mut body = json!({"model": self.c.model, "instructions": self.system, "input": h,
                              "tools": self.tools, "max_output_tokens": self.c.max_tokens, "store": false});
        without_empty_tools(&mut body);
        if let Some(e) = &self.c.effort {
            body["reasoning"] = json!({"effort": e});
            body["include"] = json!(["reasoning.encrypted_content"]);
        }
        Request { urgent, http: self.http.clone(), url: format!("{}/responses", openai_base(&self.c)), headers: bearer(&self.c),
                  body: body.to_string(), read: read_responses }.send()
    }
}

fn bearer(c: &Config) -> Vec<(&'static str, String)> {
    vec![("authorization", format!("Bearer {}", c.api_key))]
}

pub fn openai_base(c: &Config) -> String {
    c.base_url.clone().unwrap_or_else(|| "https://api.openai.com/v1".into()).trim_end_matches('/').to_string()
}

impl Provider for Responses {
    fn reset(&mut self) {
        self.h.clear();
    }
    fn set_system(&mut self, system: String) {
        self.system = system;
    }
    fn set_tools(&mut self, tools: &[Tool]) {
        self.tools = Self::tools(tools);
    }
    fn add_user(&mut self, text: &str) {
        self.h.push(json!({"role": "user", "content": text}));
    }
    fn ask(&self, state: &str) -> Answer {
        self.request(with_state(&self.h, state), !self.c.patient)
    }
    fn add_tool_results(&mut self, results: &[(String, String, bool)]) {
        for (id, out, _) in results {
            self.h.push(json!({"type": "function_call_output", "call_id": id, "output": out}));
        }
    }
    fn add(&mut self, items: Vec<Value>) {
        self.h.extend(items);
    }
    fn add_assistant(&mut self, text: &str) {
        self.h.push(json!({"role": "assistant", "content": text}));
    }
    fn len(&self) -> usize {
        self.h.len()
    }
    fn rewind(&mut self, len: usize) {
        self.h.truncate(len);
    }
    fn ask_aside(&self, len: usize, request: &str) -> Answer {
        let mut h = self.h[..len].to_vec();
        h.push(json!({"role": "user", "content": request}));
        self.request(h, false)
    }
    fn replace(&mut self, len: usize, summary: &str) {
        self.h.splice(..len, summary_items(summary));
    }
}

fn read_responses(r: ureq::Response, on: &dyn Fn(Event) -> bool) -> Result<Done, String> {
    let r = whole(r)?;
    let (mut items, mut refusal, mut calls) = (vec![], false, false);
    for it in r["output"].as_array().into_iter().flatten() {
        match it["type"].as_str() {
            Some("reasoning") if it["encrypted_content"].is_null() => continue, // not replayable statelessly
            Some("message") => {
                for c in it["content"].as_array().into_iter().flatten() {
                    match c["type"].as_str() {
                        Some("output_text") => drop(on(Event::Text(c["text"].as_str().unwrap_or("").into()))),
                        Some("refusal") => refusal = true,
                        _ => {}
                    }
                }
            }
            Some("function_call") => {
                calls = true;
                let raw = it["arguments"].as_str().unwrap_or("").to_string();
                on(Event::Call(Call {
                    id: it["call_id"].as_str().unwrap_or("").into(),
                    name: it["name"].as_str().unwrap_or("").into(),
                    args: parse_args(&raw),
                    raw,
                }));
            }
            _ => {}
        }
        items.push(it.clone());
    }
    let stop = if refusal {
        Stop::Refusal
    } else if calls {
        Stop::Tool
    } else if r["incomplete_details"]["reason"] == "max_output_tokens" {
        Stop::MaxTokens
    } else {
        Stop::End
    };
    let u = &r["usage"];
    Ok(Done {
        items,
        stop,
        usage: format!("in={} cache_read={} out={}", s(&u["input_tokens"]),
                       s(&u["input_tokens_details"]["cached_tokens"]), s(&u["output_tokens"])),
        tokens: sum(u, &["input_tokens", "output_tokens"]),
    })
}

// ---------------- OpenAI Chat Completions (de-facto format of most other vendors) ----------------
struct Chat {
    c: Config,
    http: ureq::Agent,
    system: String,
    tools: Value,
    h: Vec<Value>,
}

impl Chat {
    fn new(system: String, tools: &[Tool], c: Config, http: ureq::Agent) -> Self {
        Chat { c, http, system, tools: Self::tools(tools), h: vec![] }
    }

    fn tools(tools: &[Tool]) -> Value {
        tools.iter().map(|t| json!({"type": "function", "function": {"name": t.name, "description": t.description, "parameters": t.parameters}})).collect()
    }

    fn request(&self, mut h: Vec<Value>, urgent: bool) -> Answer {
        h.insert(0, json!({"role": "system", "content": self.system}));
        let mut body = json!({"model": self.c.model, "messages": h, "tools": self.tools, "max_tokens": self.c.max_tokens,
                              "stream": true, "stream_options": {"include_usage": true}});
        without_empty_tools(&mut body);
        if let Some(e) = &self.c.effort {
            body["reasoning_effort"] = json!(e);
        }
        Request { urgent, http: self.http.clone(), url: format!("{}/chat/completions", openai_base(&self.c)), headers: bearer(&self.c),
                  body: body.to_string(), read: read_chat }.send()
    }
}

impl Provider for Chat {
    fn reset(&mut self) {
        self.h.clear();
    }
    fn set_system(&mut self, system: String) {
        self.system = system;
    }
    fn set_tools(&mut self, tools: &[Tool]) {
        self.tools = Self::tools(tools);
    }
    fn add_user(&mut self, text: &str) {
        self.h.push(json!({"role": "user", "content": text}));
    }
    fn ask(&self, state: &str) -> Answer {
        self.request(with_state(&self.h, state), !self.c.patient)
    }
    fn add_tool_results(&mut self, results: &[(String, String, bool)]) {
        for (id, out, _) in results {
            self.h.push(json!({"role": "tool", "tool_call_id": id, "content": out}));
        }
    }
    fn add(&mut self, items: Vec<Value>) {
        self.h.extend(items);
    }
    fn add_assistant(&mut self, text: &str) {
        self.h.push(json!({"role": "assistant", "content": text}));
    }
    fn len(&self) -> usize {
        self.h.len()
    }
    fn rewind(&mut self, len: usize) {
        self.h.truncate(len);
    }
    fn ask_aside(&self, len: usize, request: &str) -> Answer {
        let mut h = self.h[..len].to_vec();
        h.push(json!({"role": "user", "content": request}));
        self.request(h, false)
    }
    fn replace(&mut self, len: usize, summary: &str) {
        self.h.splice(..len, summary_items(summary));
    }
}

/// Server-sent events. A call is passed on as soon as its arguments are complete: the end of the stream may take
/// another half second.
fn read_chat(r: ureq::Response, on: &dyn Fn(Event) -> bool) -> Result<Done, String> {
    read_sse(BufReader::new(r.into_reader()), on)
}

fn read_sse(input: impl BufRead, on: &dyn Fn(Event) -> bool) -> Result<Done, String> {
    let (mut text, mut reasoning, mut refusal) = (String::new(), String::new(), String::new());
    let mut calls: Vec<(Value, bool)> = vec![]; // as the history wants them; passed on already?
    let (mut finish, mut usage, mut ended) = (None, Value::Null, false);
    let pass = |c: &mut (Value, bool), complete: bool| {
        let f = &c.0["function"];
        let raw = f["arguments"].as_str().unwrap_or("").to_string();
        if !c.1 && (complete || (!raw.is_empty() && parse_args(&raw).is_some())) {
            c.1 = true;
            return on(Event::Call(Call { id: c.0["id"].as_str().unwrap_or("").into(), name: f["name"].as_str().unwrap_or("").into(),
                                         args: parse_args(&raw), raw }));
        }
        true
    };
    for l in input.lines() {
        let l = l.map_err(|e| format!("read body: {e}"))?;
        let Some(d) = l.strip_prefix("data:").map(str::trim) else { continue };
        if d == "[DONE]" {
            ended = true;
            continue; // read to the end, so that the connection can be used again
        }
        let d: Value = serde_json::from_str(d).map_err(|e| format!("bad event: {e}"))?;
        if !d["error"].is_null() {
            return Err(format!("in the stream: {}", d["error"].to_string().chars().take(300).collect::<String>()));
        }
        if d["usage"].is_object() {
            usage = d["usage"].clone();
        }
        let ch = &d["choices"][0];
        if let Some(f) = ch["finish_reason"].as_str() {
            finish = Some(f.to_string());
        }
        let m = &ch["delta"];
        reasoning += m["reasoning_content"].as_str().unwrap_or(""); // e.g. DeepSeek thinking mode
        refusal += m["refusal"].as_str().unwrap_or("");
        let mut wanted = true;
        if let Some(t) = m["content"].as_str().filter(|t| !t.is_empty()) {
            text += t;
            wanted = on(Event::Text(t.into()));
        }
        for tc in m["tool_calls"].as_array().into_iter().flatten() {
            let i = tc["index"].as_u64().unwrap_or(0) as usize;
            if i > calls.len() {
                return Err("bad event: a call is missing".into());
            }
            if i == calls.len() {
                calls.push((json!({"id": tc["id"], "type": "function", "function": {"name": "", "arguments": ""}}), false));
            }
            let c = &mut calls[i];
            for k in ["name", "arguments"] {
                if let Some(t) = tc["function"][k].as_str() {
                    c.0["function"][k] = json!(format!("{}{t}", c.0["function"][k].as_str().unwrap()));
                }
            }
            wanted &= pass(c, false);
        }
        if !wanted {
            return Err("abandoned".into());
        }
    }
    if !ended && finish.is_none() {
        return Err("the answer was cut off".into());
    }
    for c in &mut calls {
        pass(c, true);
    }
    let mut msg = json!({"role": "assistant", "content": if text.is_empty() { Value::Null } else { json!(text) }});
    let stop = if !refusal.is_empty() {
        Stop::Refusal
    } else if !calls.is_empty() {
        msg["tool_calls"] = calls.into_iter().map(|c| c.0).collect();
        Stop::Tool
    } else {
        match finish.as_deref() {
            Some("stop") => Stop::End,
            Some("length") => Stop::MaxTokens,
            _ => Stop::Other,
        }
    };
    if !reasoning.is_empty() {
        msg["reasoning_content"] = json!(reasoning);
    }
    // thinking takes the user's time even when the provider does not show it
    let said = format!("in={} cache_read={} out={} thinking={}", s(&usage["prompt_tokens"]), s(&usage["prompt_tokens_details"]["cached_tokens"]),
                        s(&usage["completion_tokens"]), s(&usage["completion_tokens_details"]["reasoning_tokens"]));
    Ok(Done { items: vec![msg], stop, usage: said, tokens: sum(&usage, &["prompt_tokens", "completion_tokens"]) })
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;

    fn read(events: &[Value], end: &str) -> (Vec<String>, Result<Done, String>) {
        let mut s: String = events.iter().map(|e| format!("data: {e}\n\n")).collect();
        s += end;
        let seen = RefCell::new(vec![]);
        let r = read_sse(s.as_bytes(), &|e| {
            seen.borrow_mut().push(match e {
                Event::Text(t) => t,
                Event::Call(c) => format!("{}({})", c.name, c.args.map_or("?".into(), |a| a.to_string())),
                Event::End(_) => unreachable!(),
            });
            true
        });
        (seen.into_inner(), r)
    }

    #[test]
    fn a_stream_in_pieces() {
        let call = |i: u64, id: Value, name: Value, args: &str| {
            json!({"choices": [{"delta": {"tool_calls": [{"index": i, "id": id, "function": {"name": name, "arguments": args}}]}}]})
        };
        let (seen, r) = read(&[
            json!({"choices": [{"delta": {"role": "assistant", "content": "好"}}]}),
            call(0, json!("a"), json!("set"), "{\"d\":"),
            call(0, Value::Null, Value::Null, "1}"),
            call(1, json!("b"), json!("list_alarms"), ""),
            json!({"choices": [{"delta": {}, "finish_reason": "tool_calls"}]}),
            json!({"choices": [], "usage": {"prompt_tokens": 5, "completion_tokens": 2}}),
        ], "data: [DONE]\n\n");
        assert_eq!(seen, ["好", "set({\"d\":1})", "list_alarms({})"]);
        let r = r.unwrap();
        assert_eq!(r.stop, Stop::Tool);
        assert_eq!(r.items[0]["tool_calls"][0]["function"]["arguments"], "{\"d\":1}");
        assert!(r.usage.starts_with("in=5") && r.tokens == 7);
        assert!(read(&[json!({"choices": [{"delta": {"content": "半"}}]})], "").1.is_err());
        assert!(read(&[json!({"error": {"message": "x"}})], "").1.is_err());
    }

    #[test]
    fn context_by_any_name() {
        assert_eq!(limit(&json!({"id": "m", "context_length": 65536})), Some(65536));
        assert_eq!(limit(&json!({"limit": {"context": 1000000, "output": 8000}})), Some(1000000));
        assert_eq!(limit(&json!({"id": "m", "context_window": null, "owned_by": "x"})), None);
    }

    #[test]
    fn state_goes_with_the_last_sentence_only() {
        let h = [json!({"role": "user", "content": "一"}), json!({"role": "user", "content": "二"}),
                 json!({"role": "user", "content": [{"type": "tool_result"}]})];
        let h = with_state(&h, "S");
        assert_eq!((&h[0]["content"], &h[1]["content"]), (&json!("一"), &json!("二S")));
    }
}
