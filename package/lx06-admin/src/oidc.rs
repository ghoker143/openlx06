//! Signing in with OpenID Connect: the authorization code flow with PKCE. The ID token comes straight from the
//! provider over TLS, which stands in for checking its signature (OpenID Connect Core 3.1.3.7, 6).
use crate::http::Request;
use crate::sessions::Who;
use crate::{now, random, safe, Config};
use base64::{engine::general_purpose::{STANDARD, URL_SAFE_NO_PAD}, Engine};
use serde_json::Value;
use hmac::{Hmac, Mac};
use sha2::{Digest, Sha256};
use std::sync::Mutex;
use std::time::{Duration, Instant};

const PATIENCE: Duration = Duration::from_secs(600);
/// before the network has set the clock, no certificate is valid
const CLOCK_SET: u64 = 1_700_000_000;

pub struct Provider {
    issuer: String,
    client_id: String,
    secret: String,
    callback: String,
    scope: String,
    group: Option<String>,
    users: Vec<String>,
    http: ureq::Agent,
    /// where to authorize, and where to fetch the token
    ends: Mutex<Option<(String, String)>>,
    /// new with every start
    key: [u8; 32],
    began: Instant,
}

fn encode(s: &str) -> String {
    form_urlencoded::byte_serialize(s.as_bytes()).collect()
}

impl Provider {
    pub fn new(c: &Config) -> Provider {
        let group = c.group.clone().filter(|g| !g.is_empty());
        let scope = c.scope.clone().unwrap_or_else(|| format!("openid profile{}", if group.is_some() { " groups" } else { "" }));
        Provider {
            issuer: c.issuer.clone(), client_id: c.client_id.clone(), secret: c.client_secret.clone(), callback: format!("{}/callback", c.url), scope, group,
            users: c.users.clone(), http: ureq::AgentBuilder::new().redirects(0).timeout(Duration::from_secs(15)).build(), ends: Mutex::default(), key: crate::random_bytes(), began: Instant::now(),
        }
    }

    fn ends(&self) -> Result<(String, String), String> {
        let mut ends = self.ends.lock().unwrap();
        if let Some(e) = &*ends {
            return Ok(e.clone());
        }
        if now() < CLOCK_SET {
            return Err("The speaker has just started and does not know the time yet. Try again in a minute.".into());
        }
        let d: Value = self.http.get(&format!("{}/.well-known/openid-configuration", self.issuer)).call().map_err(|e| failed("reading its configuration", e))?
            .into_json().map_err(|_| "The configuration of the identity provider cannot be understood.")?;
        if d["issuer"].as_str().map(|i| i.trim_end_matches('/')) != Some(&self.issuer) {
            return Err("The identity provider calls its issuer something else than admin.toml does.".into());
        }
        let end = |k: &str| d[k].as_str().filter(|u| safe(u)).map(str::to_string).ok_or_else(|| format!("The identity provider names no usable {k}."));
        Ok(ends.insert((end("authorization_endpoint")?, end("token_endpoint")?)).clone())
    }

    /// Nothing is kept here about a sign-in that has begun, or strangers could fill the place up. The browser gets a
    /// random ticket; state, nonce and verifier follow from it, for those who have the key.
    fn from_ticket(&self, ticket: &str, what: &str) -> Hmac<Sha256> {
        let mut m = Hmac::<Sha256>::new_from_slice(&self.key).expect("any length will do");
        m.update(format!("{what} {ticket}").as_bytes());
        m
    }

    fn part(&self, ticket: &str, what: &str) -> String {
        URL_SAFE_NO_PAD.encode(self.from_ticket(ticket, what).finalize().into_bytes())
    }

    /// Is it a ticket of ours that has not expired, and does the state belong to it? `now`: since we began.
    fn valid(&self, ticket: &str, state: &str, now: Duration) -> bool {
        let given = ticket.split_once('.').and_then(|(t, _)| t.parse().ok()).map(Duration::from_secs);
        given.and_then(|t| now.checked_sub(t)).is_some_and(|age| age < PATIENCE)
            && URL_SAFE_NO_PAD.decode(state).is_ok_and(|s| self.from_ticket(ticket, "state").verify_slice(&s).is_ok())
    }

    /// Where to send the browser, and the cookie it has to bring back.
    pub fn begin(&self) -> Result<(String, String), String> {
        let (authorize, _) = self.ends()?;
        let ticket = format!("{}.{}", self.began.elapsed().as_secs(), random());
        let challenge = URL_SAFE_NO_PAD.encode(Sha256::digest(self.part(&ticket, "verifier")));
        let url = format!("{authorize}{}response_type=code&client_id={}&redirect_uri={}&scope={}&state={}&nonce={}&code_challenge={challenge}&code_challenge_method=S256",
                          if authorize.contains('?') { '&' } else { '?' }, encode(&self.client_id), encode(&self.callback), encode(&self.scope), self.part(&ticket, "state"), self.part(&ticket, "nonce"));
        Ok((url, ticket))
    }

    /// The browser is back.
    pub fn finish(&self, rq: &Request, ticket: &str) -> Result<Who, String> {
        if !self.valid(ticket, &rq.query("state").unwrap_or_default(), self.began.elapsed()) {
            return Err("This sign-in has expired. Please sign in again.".into());
        }
        if let Some(e) = rq.query("error") {
            let e: String = e.chars().take(60).collect();
            return Err(if e == "access_denied" { "The identity provider refused: this account has no access, or you cancelled.".into() } else { format!("The identity provider reports: {e}") });
        }
        let code = rq.query("code").ok_or("The identity provider gave no code.")?;
        let (_, token) = self.ends()?;
        let basic = STANDARD.encode(format!("{}:{}", encode(&self.client_id), encode(&self.secret)));
        let r: Value = self.http.post(&token).set("Authorization", &format!("Basic {basic}"))
            .send_form(&[("grant_type", "authorization_code"), ("code", &code), ("redirect_uri", &self.callback), ("client_id", &self.client_id), ("code_verifier", &self.part(ticket, "verifier"))])
            .map_err(|e| failed("asking for the token", e))?.into_json().map_err(|_| "The answer of the identity provider cannot be understood.")?;
        self.admit(r["id_token"].as_str().unwrap_or(""), &self.part(ticket, "nonce"), now())
    }

    /// Is the token for us, for this sign-in, and may they come in?
    fn admit(&self, token: &str, nonce: &str, now: u64) -> Result<Who, String> {
        let c: Value = token.split('.').nth(1).and_then(|c| URL_SAFE_NO_PAD.decode(c.trim_end_matches('=')).ok()).and_then(|c| serde_json::from_slice(&c).ok())
            .ok_or("The identity provider gave no ID token.")?;
        let ours = match &c["aud"] {
            Value::Array(a) => a.iter().any(|a| *a == self.client_id.as_str()) && (a.len() == 1 || c["azp"] == self.client_id.as_str()),
            a => *a == self.client_id.as_str(),
        };
        if c["iss"].as_str().map(|i| i.trim_end_matches('/')) != Some(&self.issuer) || !ours || c["nonce"] != nonce {
            return Err("The ID token is not for this sign-in.".into());
        }
        if c["exp"].as_f64().is_none_or(|e| e + 60.0 < now as f64) {
            return Err("The ID token has expired. Check the clocks of the speaker and the identity provider.".into());
        }
        let text = |k: &str| c[k].as_str().unwrap_or("");
        let sub = text("sub");
        if sub.is_empty() {
            return Err("The ID token has no sub.".into());
        }
        // Kanidm: "name@domain"; everybody else: just the name
        let same = |have: &str, want: &str| have == want || (!want.contains('@') && have.split_once('@').is_some_and(|(n, _)| n == want));
        let member = self.group.as_ref().is_some_and(|g| c["groups"].as_array().into_iter().flatten().filter_map(Value::as_str).any(|x| same(x, g)));
        let named = self.users.iter().any(|u| u == sub || same(text("preferred_username"), u));
        let shown = [text("name"), text("preferred_username"), sub].into_iter().find(|n| !n.is_empty()).unwrap_or(sub);
        let name: String = shown.chars().filter(|c| !c.is_control()).take(40).collect();
        if !member && !named {
            return Err(format!("{name} is not an administrator of this speaker."));
        }
        Ok(Who { name })
    }
}

/// Without the URL or what was sent.
fn failed(what: &str, e: ureq::Error) -> String {
    match e {
        ureq::Error::Status(n, r) => {
            let why: Value = r.into_json().unwrap_or_default();
            format!("The identity provider answered HTTP {n} when {what}: {}", why["error"].as_str().unwrap_or("").chars().take(60).collect::<String>())
        }
        ureq::Error::Transport(t) => format!("The identity provider cannot be reached ({what}): {}", t.kind()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn provider(more: &str) -> Provider {
        Provider::new(&Config::parse(&format!("url = \"https://a.b\"\nproxy = [\"127.0.0.1\"]\nissuer = \"https://idm/x\"\nclient_id = \"c\"\nclient_secret = \"s\"\n{more}")).ok().unwrap())
    }

    #[test]
    fn a_ticket_is_for_one_browser_and_a_while() {
        let (p, other) = (provider("group = \"g\""), provider("group = \"g\""));
        let (t, s) = ("100.abc", p.part("100.abc", "state"));
        let at = Duration::from_secs;
        assert!(p.valid(t, &s, at(100)) && p.valid(t, &s, at(699)));
        assert!(!p.valid(t, &s, at(700)) && !p.valid(t, &s, at(99)), "too late, or from the future");
        assert!(!other.valid(t, &s, at(100)), "another key");
        for (t, s) in [("101.abc", s.as_str()), ("100.abd", &s), ("", &s), ("abc", &s), (t, ""), (t, "AAAA"), (t, &p.part(t, "nonce")), (t, &s[1..])] {
            assert!(!p.valid(t, s, at(100)), "{t} {s}");
        }
    }

    #[test]
    fn who_may_come_in() {
        let good = json!({"iss": "https://idm/x", "aud": "c", "exp": 1000, "nonce": "n", "sub": "u1", "name": "小明", "preferred_username": "ming@idm", "groups": ["uuid", "admins@idm"]});
        let try_with = |p: &Provider, change: Value| {
            let mut c = good.clone();
            c.as_object_mut().unwrap().extend(change.as_object().unwrap().clone());
            p.admit(&format!("h.{}.s", URL_SAFE_NO_PAD.encode(c.to_string())), "n", 1000).map(|w| w.name)
        };
        let p = provider("group = \"admins\"");
        assert_eq!(try_with(&p, json!({})), Ok("小明".into()));
        assert!(try_with(&p, json!({"aud": ["c"]})).is_ok());
        assert!(try_with(&p, json!({"aud": ["c", "d"], "azp": "c"})).is_ok());
        for bad in [json!({"iss": "https://evil"}), json!({"aud": "d"}), json!({"aud": ["c", "d"]}), json!({"exp": 900}), json!({"exp": null}), json!({"nonce": "m"}), json!({"sub": null}),
                    json!({"groups": []}), json!({"groups": null}), json!({"groups": ["admins2@idm"]}), json!({"groups": "admins"})] {
            assert!(try_with(&p, bad.clone()).is_err(), "{bad}");
        }
        assert!(p.admit("", "n", 0).is_err() && p.admit("a.b.c", "n", 0).is_err());
        assert!(try_with(&provider("group = \"admins@other\""), json!({})).is_err());
        assert!(try_with(&provider("users = [\"ming\"]"), json!({"groups": null})).is_ok());
        assert!(try_with(&provider("users = [\"u2\"]"), json!({})).is_err(), "the group was not asked for");
    }
}
