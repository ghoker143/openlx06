//! Xiaomi IoT cloud (api.io.mi.com, RC4-signed), with the session of account.rs.
use crate::account::{self, Creds};
use base64::{engine::general_purpose::STANDARD as B64, Engine};
use rc4::{consts::U32, KeyInit, Rc4, StreamCipher};
use serde_json::Value;
use sha1::Sha1;
use sha2::{Digest, Sha256};
use std::time::Duration;

const API: &str = "https://api.io.mi.com/app";

pub struct Cloud {
    api: String,
    c: std::sync::Mutex<Creds>,
    http: ureq::Agent,
}

fn rc4(key: &[u8], data: &[u8]) -> Vec<u8> {
    let mut c = Rc4::<U32>::new(key.into());
    let mut drop = [0u8; 1024];
    c.apply_keystream(&mut drop);
    let mut out = data.to_vec();
    c.apply_keystream(&mut out);
    out
}

fn sig(path: &str, signed_nonce: &str, params: &[(String, String)]) -> String {
    let mut parts = vec!["POST".to_string(), path.to_string()];
    parts.extend(params.iter().map(|(k, v)| format!("{k}={v}")));
    parts.push(signed_nonce.to_string());
    let mut h = Sha1::new();
    h.update(parts.join("&").as_bytes());
    B64.encode(h.finalize())
}

impl Cloud {
    pub fn load() -> Result<Cloud, String> {
        Ok(Cloud { api: std::env::var("LX06_MIOT_API").unwrap_or_else(|_| API.into()), c: Creds::load()?.into(), http: ureq::AgentBuilder::new().timeout(Duration::from_secs(20)).build() })
    }

    pub fn call(&self, path: &str, data: &Value) -> Result<Value, String> {
        let c = self.c.lock().unwrap().clone();
        if let Some(r) = self.request(&c, path, data)? {
            return Ok(r);
        }
        let c = account::renew(&c).map_err(|e| format!("{e}；这台设备先用 ask_xiaomi 让小爱去做"))?;
        *self.c.lock().unwrap() = c.clone();
        self.request(&c, path, data)?.ok_or_else(|| "Mi Home does not accept the session it has just renewed.".into())
    }

    /// None: the session has expired.
    fn request(&self, c: &Creds, path: &str, data: &Value) -> Result<Option<Value>, String> {
        let mut n = crate::util::random_bytes(8);
        n.extend(((crate::util::now_secs() / 60) as u32).to_be_bytes());
        let nonce = B64.encode(&n);
        let ss = B64.decode(&c.ssecurity).map_err(|_| "bad ssecurity")?;
        let mut h = Sha256::new();
        h.update(&ss);
        h.update(&n);
        let sn_raw: Vec<u8> = h.finalize().to_vec();
        let sn = B64.encode(&sn_raw);

        let mut params = vec![("data".to_string(), data.to_string())];
        let rh = sig(path, &sn, &params);
        params.push(("rc4_hash__".into(), rh));
        let mut enc: Vec<(String, String)> =
            params.iter().map(|(k, v)| (k.clone(), B64.encode(rc4(&sn_raw, v.as_bytes())))).collect();
        let signature = sig(path, &sn, &enc);
        enc.push(("signature".into(), signature));
        enc.push(("ssecurity".into(), c.ssecurity.clone()));
        enc.push(("_nonce".into(), nonce));
        let form: Vec<(&str, &str)> = enc.iter().map(|(k, v)| (k.as_str(), v.as_str())).collect();
        let cookie = format!(
            "userId={}; serviceToken={}; yetAnotherServiceToken={}; locale=zh_CN; timezone=GMT+08:00; channel=MI_APP_STORE",
            c.userId, c.serviceToken, c.serviceToken
        );
        let r = self
            .http
            .post(&format!("{}{path}", self.api))
            .set("User-Agent", &c.user_agent())
            .set("Accept-Encoding", "identity")
            .set("x-xiaomi-protocal-flag-cli", "PROTOCAL-HTTP2")
            .set("MIOT-ENCRYPT-ALGORITHM", "ENCRYPT-RC4")
            .set("Cookie", &cookie)
            .send_form(&form);
        let body = match r {
            Ok(r) => r.into_string().map_err(|e| e.to_string())?,
            Err(ureq::Error::Status(401 | 426, _)) => return Ok(None),
            Err(e) => return Err(format!("cloud {path}: {e}")),
        };
        let raw = B64.decode(body.trim()).map_err(|_| format!("cloud {path}: non-base64 reply"))?;
        let out: Value = serde_json::from_slice(&rc4(&sn_raw, &raw)).map_err(|e| format!("cloud {path}: {e}"))?;
        if out["code"].as_i64() != Some(0) {
            return Err(format!("cloud {path}: {} {}", out["code"], out["message"]));
        }
        Ok(Some(out["result"].clone()))
    }
}
