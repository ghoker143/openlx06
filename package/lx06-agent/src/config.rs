//! Paths and settings. The settings file is HOME/agent.toml (see agent.example.toml).
use serde::Deserialize;
use serde_json::{json, Value};
use std::path::PathBuf;

/// Everything the agent keeps: settings, memory, device catalog.
pub fn home(f: &str) -> PathBuf {
    PathBuf::from(std::env::var("LX06_AGENT_HOME").unwrap_or_else(|_| "/data/lx06/agent".into())).join(f)
}

pub fn socket(service: &str) -> PathBuf {
    PathBuf::from(std::env::var("LX06_RUN").unwrap_or_else(|_| "/run/lx06".into())).join(format!("{service}.sock"))
}

#[derive(Deserialize, Clone)]
#[serde(deny_unknown_fields)]
pub struct Config {
    /// anthropic | openai-responses | openai-chat
    pub provider: String,
    pub model: String,
    pub base_url: Option<String>,
    #[serde(default)]
    pub api_key: String,
    pub effort: Option<String>,
    #[serde(default = "max_tokens")]
    pub max_tokens: u32,
    /// what the model can take in tokens; only needed where the provider's list of models does not say
    pub context: Option<u64>,
    /// seconds per model request; the assistant gives a silent turn up after 60
    #[serde(default = "timeout")]
    pub timeout: u64,
    /// may the web be searched, if the provider can? (search.rs)
    #[serde(default = "yes")]
    pub web_search: bool,
    /// loudest volume the agent may set
    #[serde(default = "max_volume")]
    pub max_volume: i64,
    /// the household's music server (music.rs); without it Xiaomi plays the music
    pub music: Option<Music>,
    #[serde(default)]
    pub mcp: Mcp,
    #[serde(default)]
    pub script: Script,
    /// nobody waits for the answer
    #[serde(skip)]
    pub patient: bool,
}

/// The model that writes the scripts of rules (writer.rs). What is not given is as in the conversation.
#[derive(Deserialize, Clone, Default)]
#[serde(deny_unknown_fields)]
pub struct Script {
    pub provider: Option<String>,
    pub model: Option<String>,
    pub base_url: Option<String>,
    pub api_key: Option<String>,
    pub effort: Option<String>,
    pub max_tokens: Option<u32>,
}

/// Music Assistant: http://host:port, and a token of the user made for the speaker.
#[derive(Deserialize, Clone)]
#[serde(deny_unknown_fields)]
pub struct Music {
    pub url: String,
    pub token: String,
}

/// Who may use the speaker over the network, see mcp.rs.
#[derive(Deserialize, Clone, Default)]
#[serde(deny_unknown_fields)]
pub struct Mcp {
    #[serde(default = "listen")]
    pub listen: String,
    /// name = token; nothing listens while there are none
    #[serde(default)]
    pub clients: std::collections::BTreeMap<String, String>,
}

fn listen() -> String {
    "0.0.0.0:8765".into()
}

fn max_tokens() -> u32 {
    4096
}
fn timeout() -> u64 {
    25
}
fn yes() -> bool {
    true
}
fn max_volume() -> i64 {
    80
}

impl Config {
    pub fn writer(&self) -> Config {
        let (c, s) = (self.clone(), self.script.clone());
        // another provider has another address and key
        let own = s.provider.is_some();
        Config {
            base_url: s.base_url.or(c.base_url.filter(|_| !own)),
            api_key: s.api_key.unwrap_or(if own { String::new() } else { c.api_key }),
            provider: s.provider.unwrap_or(c.provider),
            model: s.model.unwrap_or(c.model),
            effort: Some(s.effort.unwrap_or_else(|| "high".into())),
            max_tokens: s.max_tokens.unwrap_or(32000),
            timeout: 400,
            patient: true,
            ..self.clone()
        }
    }

    pub fn load() -> Result<Config, String> {
        let p = home("agent.toml");
        let s = std::fs::read_to_string(&p).map_err(|e| format!("{}: {e}", p.display()))?;
        Config::parse(&s)
    }

    fn parse(s: &str) -> Result<Config, String> {
        // the parser's message quotes the offending line, which may hold the key
        toml::from_str(s).map_err(|e| format!("agent.toml: {}", e.message()))
    }

    /// For the web page: everything but the secrets.
    pub fn shown(&self) -> Value {
        let s = &self.script;
        json!({
            "provider": self.provider, "model": self.model, "base_url": self.base_url, "api_key": !self.api_key.is_empty(), "effort": self.effort,
            "max_tokens": self.max_tokens, "context": self.context, "timeout": self.timeout, "web_search": self.web_search, "max_volume": self.max_volume,
            "script.provider": s.provider, "script.model": s.model, "script.base_url": s.base_url, "script.api_key": s.api_key.is_some(),
            "script.effort": s.effort, "script.max_tokens": s.max_tokens,
            "music.url": self.music.as_ref().map(|m| &m.url), "music.token": self.music.is_some(),
        })
    }

    /// Where the secrets go: what each is sent to, and the secret.
    fn trusts(&self) -> [(&'static str, String, String); 3] {
        let model = |c: &Config| (format!("{} {}", c.provider, c.base_url.as_deref().unwrap_or("")), c.api_key.clone());
        let ((a, b), (c, d)) = (model(self), model(&self.writer()));
        let m = self.music.as_ref().map(|m| (m.url.clone(), m.token.clone())).unwrap_or_default();
        [("the model", a, b), ("the script model", c, d), ("Music Assistant", m.0, m.1)]
    }
}

/// What the web page may set; "music" can only be taken away as a whole.
const SETTINGS: [&str; 18] = ["provider", "model", "base_url", "api_key", "effort", "max_tokens", "context", "timeout", "web_search", "max_volume",
                              "script.provider", "script.model", "script.base_url", "script.api_key", "script.effort", "script.max_tokens", "music.url", "music.token"];

/// agent.toml with these settings changed (null: taken out), its comments kept. The new file and what it says.
pub fn change(old: &str, set: &Value) -> Result<(String, Config), String> {
    let was = Config::parse(old)?;
    let mut doc: toml_edit::DocumentMut = old.parse().map_err(|_| "agent.toml cannot be understood.")?;
    for (k, v) in set.as_object().ok_or("The settings are missing.")? {
        if !SETTINGS.contains(&k.as_str()) {
            return Err(format!("There is no setting {k}."));
        }
        let (table, key) = match k.split_once('.') {
            Some((t, key)) => (doc.entry(t).or_insert(toml_edit::table()).as_table_like_mut().ok_or("agent.toml cannot be understood.")?, key),
            None => (doc.as_table_mut() as &mut dyn toml_edit::TableLike, k.as_str()),
        };
        let new: toml_edit::Value = match v {
            Value::Null => {
                table.remove(key);
                continue;
            }
            Value::String(s) if s.trim().is_empty() => {
                table.remove(key);
                continue;
            }
            Value::String(s) => s.trim().into(),
            Value::Bool(b) => (*b).into(),
            Value::Number(n) => n.as_i64().ok_or_else(|| format!("{k} must be a whole number."))?.into(),
            _ => return Err(format!("{k} has a wrong value.")),
        };
        // the comment behind it stays
        match table.get_mut(key).and_then(|i| i.as_value_mut()) {
            Some(old) => {
                let d = old.decor().clone();
                *old = new;
                *old.decor_mut() = d;
            }
            None => drop(table.insert(key, toml_edit::value(new))),
        }
    }
    for t in ["script", "music"] {
        if doc.get(t).and_then(|t| t.as_table_like()).is_some_and(|t| t.is_empty()) {
            doc.remove(t);
        }
    }
    let text = doc.to_string();
    let new = Config::parse(&text)?;
    if !["anthropic", "openai-responses", "openai-chat"].contains(&new.provider.as_str()) {
        return Err(format!("Unknown interface {}.", new.provider));
    }
    if !(0..=100).contains(&new.max_volume) || !(5..=600).contains(&new.timeout) || new.max_tokens == 0 {
        return Err("The volume limit must be 0–100, the timeout 5–600 seconds, and the longest answer more than 0.".into());
    }
    // whoever has the page must not be able to send a secret they cannot read to a place of their own
    for ((what, a, x), (_, b, y)) in was.trusts().into_iter().zip(new.trusts()) {
        if a != b && x == y && !y.is_empty() {
            return Err(format!("With a new address or interface for {what}, its key has to be entered again."));
        }
    }
    Ok((text, new))
}

/// Take a client of MCP out of the file.
pub fn drop_client(old: &str, name: &str) -> Option<String> {
    let mut doc: toml_edit::DocumentMut = old.parse().ok()?;
    doc.get_mut("mcp")?.get_mut("clients")?.as_table_like_mut()?.remove(name)?;
    Some(doc.to_string())
}

#[cfg(test)]
mod tests {
    use super::*;

    const OLD: &str = "provider = \"openai-chat\" # how it speaks\nmodel = \"a\"\nbase_url = \"http://x\"\napi_key = \"k\"\n# more thought\n[script]\neffort = \"max\"\n[mcp.clients]\npc = \"t\"\n";

    #[test]
    fn changes_only_what_it_is_told() {
        let (s, c) = change(OLD, &json!({"model": "b", "script.model": "c", "music.url": "http://m", "music.token": "t"})).unwrap();
        assert!(s.contains("# how it speaks") && s.contains("# more thought") && s.contains("pc = \"t\""), "{s}");
        assert_eq!((c.model.as_str(), c.writer().model.as_str(), c.music.is_some(), c.api_key.as_str()), ("b", "c", true, "k"));
        let (s, c) = change(&s, &json!({"music.url": null, "music.token": null, "script.model": ""})).unwrap();
        assert!(c.music.is_none() && c.script.model.is_none() && !s.contains("[music]"), "{s}");
        assert!(!c.shown().to_string().contains("\"k\""));
        for bad in [json!({"model": null}), json!({"mcp.listen": "x"}), json!({"provider": "x", "api_key": "n"}), json!({"max_volume": 101}), json!({"timeout": "x"}), json!({"music.url": "http://m"})] {
            assert!(change(OLD, &bad).is_err(), "{bad}");
        }
        assert!(!drop_client(OLD, "pc").unwrap().contains("pc"));
        assert!(drop_client(OLD, "x").is_none());
    }

    #[test]
    fn a_secret_stays_where_it_is() {
        for steal in [json!({"base_url": "http://evil"}), json!({"script.base_url": "http://evil"}), json!({"provider": "anthropic"})] {
            assert!(change(OLD, &steal).is_err(), "{steal}");
        }
        assert!(change(OLD, &json!({"base_url": "http://y", "api_key": "new"})).is_ok());
        let (s, _) = change(OLD, &json!({"music.url": "http://m", "music.token": "t"})).unwrap();
        assert!(change(&s, &json!({"music.url": "http://evil"})).is_err());
    }
}
