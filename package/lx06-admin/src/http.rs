//! Requests and replies in the shape the pages need. HTTP itself is hyper's business.
use form_urlencoded::parse;
use http_body_util::{channel::Channel, BodyExt, Either, Full};
use hyper::body::{Bytes, Incoming};
use hyper::header::{HeaderName, HeaderValue};
use hyper::{HeaderMap, Method, Response, StatusCode};
use std::time::Duration;

/// of the head of a request
pub const MAX_HEAD: usize = 16 * 1024;
const MAX_BODY: usize = 60 * 1024;
const POLICY: &str = "default-src 'none'; script-src 'self'; style-src 'self'; img-src data:; base-uri 'none'; form-action 'self'; frame-ancestors 'none'";

pub type Body = Either<Full<Bytes>, Channel<Bytes>>;

pub struct Request {
    pub method: Method,
    pub path: String,
    query: String,
    headers: HeaderMap,
    body: Vec<u8>,
}

fn field(encoded: &[u8], name: &str) -> Option<String> {
    parse(encoded).find(|(k, _)| k == name).map(|(_, v)| v.into())
}

impl Request {
    pub async fn read(rq: hyper::Request<Incoming>) -> Result<Request, StatusCode> {
        let (head, mut incoming) = rq.into_parts();
        let mut r = Request { method: head.method, path: head.uri.path().into(), query: head.uri.query().unwrap_or("").into(), headers: head.headers, body: vec![] };
        let (mut size, mut whole) = (0, true);
        let all = async {
            // a little of what is too much is still read: whoever is busy sending does not hear the answer
            while let (Some(f), true) = (incoming.frame().await, size < 16 * MAX_BODY) {
                let Ok(data) = f.map_err(|_| StatusCode::BAD_REQUEST)?.into_data() else { continue };
                size += data.len();
                whole = size <= MAX_BODY;
                if whole {
                    r.body.extend_from_slice(&data);
                }
            }
            Ok::<_, StatusCode>(())
        };
        tokio::time::timeout(Duration::from_secs(10), all).await.map_err(|_| StatusCode::REQUEST_TIMEOUT)??;
        if whole { Ok(r) } else { Err(StatusCode::PAYLOAD_TOO_LARGE) }
    }

    /// Empty when there is none.
    pub fn header(&self, name: &str) -> &str {
        self.headers.get(name).and_then(|v| v.to_str().ok()).unwrap_or("")
    }

    pub fn cookie(&self, name: &str) -> &str {
        self.header("cookie").split(';').filter_map(|c| c.trim().split_once('=')).find(|(n, _)| *n == name).map_or("", |(_, v)| v)
    }

    pub fn query(&self, name: &str) -> Option<String> {
        field(self.query.as_bytes(), name)
    }

    /// What a form has sent.
    pub fn form(&self, name: &str) -> Option<String> {
        field(&self.body, name)
    }

    /// The browser's address. The last one is what our proxy has seen itself; anybody can make up the others.
    pub fn client(&self) -> &str {
        self.headers.get_all("x-forwarded-for").iter().next_back().and_then(|v| v.to_str().ok()).unwrap_or("").rsplit(',').next().unwrap_or("").trim()
    }
}

pub struct Reply {
    status: StatusCode,
    headers: Vec<(HeaderName, String)>,
    body: Body,
}

impl Reply {
    pub fn new(status: StatusCode, kind: &str, body: String) -> Reply {
        Reply { status, headers: vec![(hyper::header::CONTENT_TYPE, kind.into())], body: Either::Left(Full::new(body.into())) }
    }

    pub fn html(status: StatusCode, page: maud::Markup) -> Reply {
        Reply::new(status, "text/html; charset=utf-8", page.into_string())
    }

    /// A page that is still being written. The proxy must not hold it back.
    pub fn stream(body: Channel<Bytes>) -> Reply {
        let mut r = Reply::new(StatusCode::OK, "text/html; charset=utf-8", String::new()).with(HeaderName::from_static("x-accel-buffering"), "no");
        r.body = Either::Right(body);
        r
    }

    pub fn to(url: &str) -> Reply {
        Reply::new(StatusCode::SEE_OTHER, "text/plain", String::new()).with(hyper::header::LOCATION, url)
    }

    pub fn with(mut self, name: HeaderName, value: &str) -> Reply {
        self.headers.push((name, value.into()));
        self
    }

    pub fn send(self) -> Response<Body> {
        let mut r = Response::new(self.body);
        *r.status_mut() = self.status;
        let h = r.headers_mut();
        for (k, v) in [("cache-control", "no-store, no-transform"), ("x-content-type-options", "nosniff"), ("referrer-policy", "same-origin"), ("content-security-policy", POLICY)] {
            h.insert(k, HeaderValue::from_static(v));
        }
        for (k, v) in self.headers {
            match HeaderValue::from_str(&v) {
                Ok(v) => drop(h.append(k, v)),
                Err(_) => crate::log!("{k}: not fit for a header"),
            }
        }
        r
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_was_sent() {
        let mut headers = HeaderMap::new();
        headers.append("x-forwarded-for", HeaderValue::from_static("6.6.6.6"));
        headers.append("x-forwarded-for", HeaderValue::from_static("7.7.7.7, 192.168.1.9"));
        headers.append("cookie", HeaderValue::from_static("a=1; session=x=y"));
        let r = Request { method: Method::POST, path: "/".into(), query: "a=%E4%BD%A0+b%zz&c".into(), headers, body: b"text=1%2B1%0A&on=".to_vec() };
        assert_eq!((r.query("a").as_deref(), r.query("b"), r.form("text").as_deref(), r.form("on").as_deref()), (Some("你 b%zz"), None, Some("1+1\n"), Some("")));
        assert_eq!((r.client(), r.cookie("session"), r.cookie("sess")), ("192.168.1.9", "x=y", ""));
    }

    #[test]
    fn one_header_stays_one() {
        let r = Reply::to("/x\r\nSet-Cookie: a=b").send();
        assert!(r.headers().get("location").is_none() && r.headers().get("set-cookie").is_none());
    }
}
