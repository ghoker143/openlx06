//! Information tools that run on the speaker: weather (Xiaomi weather API, ~0.2 s, no key) and
//! web_fetch (plain HTTP GET + HTML-to-text). Web search is up to the model provider (search.rs).
use serde_json::{json, Value};
use std::io::Read;
use std::net::{IpAddr, Ipv4Addr, SocketAddr, ToSocketAddrs};
use std::sync::Mutex;
use std::time::{Duration, Instant};

const WAPI: &str = "https://weatherapi.market.xiaomi.com/wtr-v3";
// public parameters of the MIUI weather app
const WKEY: &str = "appKey=weather20151024&sign=zUFJoAR2ZVrDy1vF3D07&isGlobal=false&locale=zh_cn";

const BROWSER: &str = "Mozilla/5.0 (Linux; Android 12) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/120 Mobile Safari/537.36";

fn http() -> ureq::Agent {
    ureq::AgentBuilder::new().timeout(Duration::from_secs(10)).redirects(5)
        .user_agent(BROWSER).build()
}

/// China weather code table (weather.com.cn / CMA), used by the Xiaomi weather API.
fn wx(code: &Value) -> String {
    let c = code.as_str().map(str::to_string).unwrap_or_else(|| code.to_string());
    let t = match c.as_str() {
        "0" => "晴", "1" => "多云", "2" => "阴", "3" => "阵雨", "4" => "雷阵雨", "5" => "雷阵雨伴有冰雹",
        "6" => "雨夹雪", "7" => "小雨", "8" => "中雨", "9" => "大雨", "10" => "暴雨", "11" => "大暴雨",
        "12" => "特大暴雨", "13" => "阵雪", "14" => "小雪", "15" => "中雪", "16" => "大雪", "17" => "暴雪",
        "18" => "雾", "19" => "冻雨", "20" => "沙尘暴", "21" => "小到中雨", "22" => "中到大雨", "23" => "大到暴雨",
        "24" => "暴雨到大暴雨", "25" => "大暴雨到特大暴雨", "26" => "小到中雪", "27" => "中到大雪", "28" => "大到暴雪",
        "29" => "浮尘", "30" => "扬沙", "31" => "强沙尘暴", "32" => "飑", "33" => "龙卷风", "35" => "轻雾",
        "53" => "霾", "301" => "雨", "302" => "雪",
        _ => return format!("天气代码{c}"),
    };
    t.into()
}

fn range(v: &Value) -> String {
    let (a, b) = (wx(&v["from"]), wx(&v["to"]));
    if a == b { a } else { format!("{a}转{b}") }
}

/// Where the speaker's home is, by the Mi Home account (only with a login).
fn home() -> Result<(String, f64, f64, String), String> {
    let h = crate::catalog::account()["home"].take();
    let (Some(lat), Some(lon)) = (h["latitude"].as_f64(), h["longitude"].as_f64()) else {
        return Err("没有家的位置：用 ask_xiaomi（silent=true）问小爱，例如“今天天气怎么样”，按它的回答说".into());
    };
    let addr = h["address"].as_str().unwrap_or("家").chars().take(12).collect();
    Ok((format!("weathercn:{}", h["city_id"]), lat, lon, addr))
}

fn find_city(name: &str) -> Result<(String, f64, f64, String), String> {
    let r: Value = http().get(&format!("{WAPI}/location/city/search")).query("name", name).query("locale", "zh_cn")
        .call().map_err(|e| format!("城市查询: {e}"))?.into_json().map_err(|e| format!("城市查询: {e}"))?;
    let c = r.as_array().and_then(|l| l.first()).ok_or(format!("没有找到地点 {name}"))?;
    let f = |k: &str| c[k].as_str().and_then(|s| s.parse().ok()).unwrap_or(0.0);
    Ok((c["locationKey"].as_str().unwrap_or("").into(), f("latitude"), f("longitude"),
        format!("{}（{}）", c["name"].as_str().unwrap_or(name), c["affiliation"].as_str().unwrap_or(""))))
}

/// What the weather service says about a place: its name, the data. Scripts may ask often, it changes slowly.
fn report(place: &str) -> Result<(String, Value), String> {
    static KEPT: Mutex<Vec<(String, Instant, String, Value)>> = Mutex::new(vec![]);
    let place = place.trim();
    let mut kept = KEPT.lock().unwrap();
    kept.retain(|k| k.1.elapsed() < Duration::from_secs(600));
    if let Some(k) = kept.iter().find(|k| k.0 == place) {
        return Ok((k.2.clone(), k.3.clone()));
    }
    drop(kept);
    let (key, lat, lon, name) = if place.is_empty() { home()? } else { find_city(place)? };
    let url = format!("{WAPI}/weather/all?latitude={lat}&longitude={lon}&locationKey={key}&days=15&{WKEY}");
    let d: Value = http().get(&url).call().map_err(|e| format!("天气: {e}"))?.into_json().map_err(|e| format!("天气: {e}"))?;
    if d["current"]["temperature"]["value"].is_null() {
        return Err("天气: 没有数据".into());
    }
    let mut kept = KEPT.lock().unwrap();
    kept.truncate(7);
    kept.push((place.into(), Instant::now(), name.clone(), d.clone()));
    Ok((name, d))
}

/// Where in its lists today and this hour are: around midnight and before it is published anew they begin earlier.
fn offsets(d: &Value, now: i64) -> (usize, usize) {
    let days = &d["forecastDaily"]["sunRiseSet"]["value"];
    let today = crate::util::date(now);
    let day = (0..3).find(|i| days[i]["from"].as_str().is_some_and(|t| t.starts_with(&today))).unwrap_or(0);
    let first = d["forecastHourly"]["temperature"]["pubTime"].as_str().and_then(|p| p.get(..13)).unwrap_or("");
    let hour = (0..24).find(|h| {
        let (.., hh, _, _, _) = crate::util::local_parts(now - h * 3600);
        first == format!("{}T{hh:02}", crate::util::date(now - h * 3600))
    });
    (day, hour.unwrap_or(0) as usize)
}

/// Compact weather report for the model. `place` empty = home.
pub fn weather(place: &str, days: i64) -> Result<Value, String> {
    let (name, d) = report(place)?;
    let now = crate::util::now_secs();
    let f = figures(&d, now);
    let c = &d["current"];
    let daily: Vec<Value> = f["days"].as_array().into_iter().flatten().take(days.clamp(1, 15) as usize).map(|x| {
        json!({"date": x["date"], "weather": x["weather"], "high": x["high"], "low": x["low"], "rain_prob_pct": x["rain_chance"], "aqi": x["aqi"]})
    }).collect();
    let hourly: Vec<String> = f["hours"].as_array().into_iter().flatten().take(12)
        .map(|x| format!("{}时 {} {}℃", x["hour"], x["weather"].as_str().unwrap_or(""), x["temp"])).collect();
    let alerts: Vec<Value> = d["alerts"].as_array().into_iter().flatten()
        .map(|a| json!({"title": a["title"], "detail": a["detail"]})).collect();
    Ok(json!({
        "place": name,
        "now": {"weather": wx(&c["weather"]), "temp": c["temperature"]["value"], "feels_like": c["feelsLike"]["value"],
                "humidity_pct": c["humidity"]["value"], "wind_kmh": c["wind"]["speed"]["value"], "aqi": d["aqi"]["aqi"],
                "pub": c["pubTime"]},
        "minutely": d["minutely"]["precipitation"]["description"],
        "hourly": hourly,
        "daily": daily,
        "alerts": alerts,
    }))
}

/// For scripts: numbers to compare, whether it rains or snows.
pub fn forecast(place: &str) -> Result<Value, String> {
    report(place).map(|(_, d)| figures(&d, crate::util::now_secs()))
}

fn figures(d: &Value, now: i64) -> Value {
    // the service writes most numbers as text
    let n = |v: &Value| match v {
        Value::String(s) => s.parse::<i64>().map(|x| json!(x)).or_else(|_| s.parse::<f64>().map(|x| json!(x))).unwrap_or_default(),
        v => v.clone(),
    };
    let is = |codes: &[&Value], of: &[i64]| codes.iter().any(|c| n(c).as_i64().is_some_and(|c| of.contains(&c)));
    const RAIN: [i64; 17] = [3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 19, 21, 22, 23, 24, 25, 301];
    const SNOW: [i64; 10] = [6, 13, 14, 15, 16, 17, 26, 27, 28, 302];
    let (day, hour) = offsets(d, now);
    let (c, fd, fh) = (&d["current"], &d["forecastDaily"], &d["forecastHourly"]);
    let days: Vec<Value> = (0..15).map_while(|i| {
        let (w, t) = (&fd["weather"]["value"][day + i], &fd["temperature"]["value"][day + i]);
        t.is_object().then(|| json!({"date": crate::util::date(now + i as i64 * 86400), "weather": range(w), "high": n(&t["from"]), "low": n(&t["to"]),
                                     "rain_chance": n(&fd["precipitationProbability"]["value"][day + i]), "aqi": n(&fd["aqi"]["value"][day + i]),
                                     "rain": is(&[&w["from"], &w["to"]], &RAIN), "snow": is(&[&w["from"], &w["to"]], &SNOW)}))
    }).collect();
    let h0: usize = fh["temperature"]["pubTime"].as_str().and_then(|p| p.get(11..13)).and_then(|h| h.parse().ok()).unwrap_or(0);
    let hours: Vec<Value> = (hour..24).map_while(|i| {
        let (w, t) = (&fh["weather"]["value"][i], &fh["temperature"]["value"][i]);
        (!t.is_null()).then(|| json!({"hour": (h0 + i) % 24, "weather": wx(w), "temp": n(t), "rain": is(&[w], &RAIN), "snow": is(&[w], &SNOW)}))
    }).collect();
    json!({
        "now": {"weather": wx(&c["weather"]), "temp": n(&c["temperature"]["value"]), "feels_like": n(&c["feelsLike"]["value"]), "humidity": n(&c["humidity"]["value"]),
                "wind": n(&c["wind"]["speed"]["value"]), "aqi": n(&d["aqi"]["aqi"]), "rain": is(&[&c["weather"]], &RAIN), "snow": is(&[&c["weather"]], &SNOW)},
        "days": days, "hours": hours,
        "alerts": d["alerts"].as_array().into_iter().flatten().map(|a| a["title"].clone()).collect::<Vec<_>>(),
    })
}

/// For the scenes scripts are tried in: a quiet day, but for what the scene says, which has to exist.
pub fn imagined(scene: &Value, now: i64) -> Result<Value, String> {
    fn put(on: &mut Value, new: &Value, path: &str) -> Result<(), String> {
        match (on, new) {
            (Value::Object(o), Value::Object(n)) => n.iter().try_for_each(|(k, v)| {
                let at = format!("{path}.{k}");
                put(o.get_mut(k).ok_or_else(|| format!("情景的 {at} 不存在，字段见 weather() 的说明"))?, v, &at)
            }),
            (Value::Array(o), Value::Array(n)) if path == "weather.alerts" => {
                o.clone_from(n);
                Ok(())
            }
            (Value::Array(o), Value::Array(n)) if n.len() <= o.len() => o.iter_mut().zip(n).enumerate().try_for_each(|(i, (o, n))| put(o, n, &format!("{path}[{i}]"))),
            (o, n) if n.is_null() || (n.is_number() && o.is_number()) || (n.is_boolean() && o.is_boolean()) || (n.is_string() && o.is_string()) => {
                *o = n.clone();
                Ok(())
            }
            (_, n) => Err(format!("情景的 {path} 不能是 {n}")),
        }
    }
    let hour = crate::util::local_parts(now).3 as i64;
    let mut w = json!({
        "now": {"weather": "晴", "temp": 20, "feels_like": 20, "humidity": 50, "wind": 5, "aqi": 40, "rain": false, "snow": false},
        "days": (0..15).map(|i| json!({"date": crate::util::date(now + i * 86400), "weather": "晴", "high": 24, "low": 16, "rain_chance": if i < 5 { json!(0) } else { Value::Null }, "aqi": 40, "rain": false, "snow": false})).collect::<Vec<_>>(),
        "hours": (0..23).map(|i| json!({"hour": (hour + i) % 24, "weather": "晴", "temp": 20, "rain": false, "snow": false})).collect::<Vec<_>>(),
        "alerts": [],
    });
    put(&mut w, scene, "weather")?;
    Ok(w)
}

/// Is this address out on the internet? 198.18.0.0/15 passes: proxies that answer for DNS give everything an
/// address there.
fn public(ip: IpAddr) -> bool {
    match ip {
        IpAddr::V4(v) => {
            let o = v.octets();
            !(v.is_private() || v.is_loopback() || v.is_link_local() || v.is_documentation() || o[0] == 0 || o[0] >= 224
                || (o[0] == 100 && (64..128).contains(&o[1])) || (o[0] == 192 && o[1] == 0 && o[2] == 0))
        }
        IpAddr::V6(v) => {
            let s = v.segments();
            let v4 = |a: u16, b: u16| public(IpAddr::V4(Ipv4Addr::from((a as u32) << 16 | b as u32)));
            match s {
                [0, 0, 0, 0, 0, 0xffff, a, b] | [0x64, 0xff9b, 0, 0, 0, 0, a, b] | [0x2002, a, b, ..] => v4(a, b),
                _ => (s[0] & 0xe000) == 0x2000 && !(s[0] == 0x2001 && s[1] == 0xdb8), // the rest is not in use, or here
            }
        }
    }
}

const PAGE: usize = 5000;
const MAX_BODY: u64 = 1_500_000;

/// What pages are fetched with. They are untrusted and must not steer the agent into the home network, so names are
/// resolved here: what was checked is what is connected to, at every redirect too.
fn outside() -> ureq::Agent {
    ureq::AgentBuilder::new().timeout(Duration::from_secs(10)).redirects(5).user_agent(BROWSER)
        .resolver(|at: &str| {
            let all: Vec<SocketAddr> = at.to_socket_addrs()?.collect();
            if all.iter().all(|a| public(a.ip())) { Ok(all) } else { Err(std::io::Error::other("只允许访问公网地址")) }
        }).build()
}

/// GET a page and return readable text, `PAGE` chars at a time from `offset`.
pub fn fetch(url: &str, offset: usize) -> Result<Value, String> {
    let url = url.trim();
    if !(url.starts_with("http://") || url.starts_with("https://")) || url.len() > 2000 {
        return Err("只支持 http/https 链接".into());
    }
    let r = outside().get(url).call().map_err(|e| match e {
        ureq::Error::Status(code, _) => format!("抓取失败: HTTP {code}"),
        e => format!("抓取失败: {e}"),
    })?;
    let u = r.get_url().to_string();
    let ctype = r.header("content-type").unwrap_or("").to_ascii_lowercase();
    let mut body = vec![];
    r.into_reader().take(MAX_BODY).read_to_end(&mut body).map_err(|e| format!("读取失败: {e}"))?;
    let start = &body[..body.len().min(4096)];
    if start.contains(&0) {
        return Err("这不是文字内容".into());
    }
    if ctype.contains("charset=gb") || r_charset_gb(&String::from_utf8_lossy(start).to_ascii_lowercase()) {
        return Err("该网页是 GBK 编码，暂不支持读取".into());
    }
    let raw = String::from_utf8_lossy(&body);
    let page_title = title(&raw);
    let text = if ctype.contains("html") || raw.trim_start().starts_with('<') { html_text(&raw) } else { raw.into_owned() };
    let chars: Vec<char> = text.chars().collect();
    let start = offset.min(chars.len());
    let end = (start + PAGE).min(chars.len());
    Ok(json!({"url": u, "title": page_title, "total_chars": chars.len(), "offset": start,
              "text": chars[start..end].iter().collect::<String>(),
              "next_offset": if end < chars.len() { json!(end) } else { Value::Null }}))
}

fn r_charset_gb(head: &str) -> bool {
    ["charset=gb", "charset=\"gb", "charset='gb"].iter().any(|p| head.contains(p))
}

fn title(html: &str) -> String {
    let l = html.to_ascii_lowercase();
    l.find("<title").and_then(|a| {
        let s = a + l[a..].find('>')? + 1;
        let e = s + l[s..].find("</title")?;
        Some(entities(html.get(s..e)?.trim()))
    }).unwrap_or_default()
}

fn entities(s: &str) -> String {
    s.replace("&nbsp;", " ").replace("&lt;", "<").replace("&gt;", ">").replace("&quot;", "\"")
        .replace("&#39;", "'").replace("&amp;", "&")
}

/// Crude but dependency-free HTML -> text: drop script/style/nav-ish blocks and tags, keep block breaks.
pub fn html_text(html: &str) -> String {
    let lower = html.to_ascii_lowercase();
    let mut out = String::with_capacity(html.len() / 4);
    let mut i = 0;
    let b = html.as_bytes();
    while i < b.len() {
        if b[i] == b'<' {
            let rest = &lower[i..];
            let mut skip_to = None;
            for tag in ["script", "style", "noscript", "svg", "head", "nav", "footer", "iframe"] {
                if rest[1..].starts_with(tag) && rest[1 + tag.len()..].starts_with([' ', '>', '\n', '\t', '/']) {
                    let close = format!("</{tag}");
                    skip_to = Some(rest.find(&close).map(|e| i + e + close.len()).unwrap_or(b.len()));
                    break;
                }
            }
            let end = if rest.starts_with("<!--") {
                rest.find("-->").map(|e| i + e + 3).unwrap_or(b.len())
            } else { match skip_to {
                Some(e) => lower[e..].find('>').map(|x| e + x + 1).unwrap_or(b.len()),
                None => rest.find('>').map(|x| i + x + 1).unwrap_or(b.len()),
            } };
            let tag = &rest.as_bytes()[1..rest.len().min(4)];
            if ["p", "br", "div", "li", "tr", "h1", "h2", "h3", "h4", "/p", "/di", "/li", "/tr", "/h"].iter().any(|t| tag.starts_with(t.as_bytes())) {
                out.push('\n');
            }
            i = end;
        } else {
            let next = lower[i..].find('<').map(|x| i + x).unwrap_or(b.len());
            out.push_str(&entities(&html[i..next]));
            i = next;
        }
    }
    // collapse whitespace; drop CSS/JS debris; runs of short lines (menus) become one line
    let mut res = String::new();
    let mut short_run = false;
    for line in out.lines().map(|l| l.split_whitespace().collect::<Vec<_>>().join(" ")) {
        let l = line.trim();
        if l.is_empty() || l == "|" || l.contains('{') || l.contains('}') || l.ends_with(';') && l.contains(':') {
            continue;
        }
        let short = l.chars().count() <= 8;
        if short && short_run {
            res.pop();
            res.push(' ');
        }
        res.push_str(l);
        res.push('\n');
        short_run = short;
    }
    res
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn html() {
        let t = html_text("<html><head><title>T</title><script>var x=1;</script></head><body><nav>menu</nav><p>你好 &amp; 世界</p><div>第二段<br>第三行</div><!-- c --></body></html>");
        assert_eq!(t, "你好 & 世界 第二段 第三行\n");
        assert_eq!(html_text("<p>正文第一段写得足够长了</p><!-- c --><script>var x;</script><p>正文第二段也足够长了</p>"), "正文第一段写得足够长了\n正文第二段也足够长了\n");
        assert_eq!(html_text("<li>首页</li><li>新闻</li><p>这是一段足够长的正文内容，应该单独成行。</p>"), "首页 新闻\n这是一段足够长的正文内容，应该单独成行。\n");
        assert_eq!(title("<title> A &amp; B </title>"), "A & B");
    }

    #[test]
    fn blocks_lan() {
        for u in ["http://127.0.0.1/", "http://192.168.5.1/", "http://user@[::1]:8080/", "http://localhost:8888/", "http://2130706433/", "http://[::ffff:192.168.1.1]/"] {
            assert!(fetch(u, 0).is_err_and(|e| e.contains("公网")), "{u}: {:?}", fetch(u, 0));
        }
        assert!(fetch("file:///etc/passwd", 0).is_err());
        for (ip, yes) in [("8.8.8.8", true), ("198.18.0.7", true), ("100.64.0.1", false), ("0.0.0.0", false), ("224.0.0.251", false), ("169.254.1.1", false),
                          ("2408:8000::1", true), ("fe80::1", false), ("fd00::1", false), ("ff02::fb", false), ("::", false), ("64:ff9b::c0a8:101", false), ("2002:a00:1::", false)] {
            assert_eq!(public(ip.parse().unwrap()), yes, "{ip}");
        }
    }

    #[test]
    fn weather_in_figures() {
        let now = 1_798_015_800; // 2026-12-23 16:50
        let list = |v: Value| json!({"value": v});
        let d = json!({
            "current": {"weather": "1", "temperature": {"value": "4"}, "feelsLike": {"value": "4"}, "humidity": {"value": "33"}, "wind": {"speed": {"value": "5.5"}}},
            "aqi": {"aqi": "42"}, "alerts": [{"title": "大风蓝色预警", "detail": "x"}],
            "forecastDaily": {"sunRiseSet": list(json!([{"from": "2026-12-22T07:33:00+08:00"}, {"from": "2026-12-23T07:33:00+08:00"}, {"from": "2026-12-24T07:34:00+08:00"}])),
                "weather": list(json!([{"from": "0", "to": "0"}, {"from": "1", "to": "7"}, {"from": "14", "to": "2"}])),
                "temperature": list(json!([{"from": "9", "to": "1"}, {"from": "7", "to": "-4"}, {"from": "0", "to": "-6"}])), "precipitationProbability": list(json!(["0", "13"]))},
            "forecastHourly": {"temperature": {"pubTime": "2026-12-23T15:00:00+08:00", "value": [6, 5, 3]}, "weather": list(json!([1, 7, 2]))}});
        let f = figures(&d, now);
        assert_eq!((&f["now"]["temp"], &f["now"]["wind"], &f["now"]["rain"], &f["alerts"][0]), (&json!(4), &json!(5.5), &json!(false), &json!("大风蓝色预警")));
        assert_eq!(f["days"].as_array().unwrap().len(), 2, "yesterday is over");
        assert_eq!(f["days"][0], json!({"date": "2026-12-23", "weather": "多云转小雨", "high": 7, "low": -4, "rain_chance": 13, "aqi": null, "rain": true, "snow": false}));
        assert!(f["days"][1]["snow"] == true && f["days"][1]["rain_chance"].is_null());
        assert_eq!(f["hours"][0], json!({"hour": 16, "weather": "小雨", "temp": 5, "rain": true, "snow": false}));

        let w = imagined(&json!({"days": [{}, {"rain": true}], "alerts": ["暴雨"]}), now).unwrap();
        assert!(w["days"][1]["rain"] == true && w["days"][0]["rain"] == false && w["days"][1]["date"] == "2026-12-24" && w["alerts"] == json!(["暴雨"]) && w["hours"][0]["hour"] == 16);
        for (a, b) in [("days", "hours"), ("now", "now")] {
            let keys = |v: &Value| v.as_object().map(|o| o.keys().cloned().collect::<Vec<_>>());
            assert!(keys(&w[a][0]) == keys(&f[a][0]) && keys(&w[b][0]) == keys(&f[b][0]) && keys(&w["now"]) == keys(&f["now"]), "scripts are tried with what they get");
        }
        for bad in [json!({"tomorrow": 1}), json!({"days": [{"raining": true}]}), json!({"now": {"temp": "热"}})] {
            assert!(imagined(&bad, now).is_err(), "{bad}");
        }
    }
}
