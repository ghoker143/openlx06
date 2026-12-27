//! Infrared air conditioners. Xiaomi's cloud has the code set and the last setting of every remote in the Mi Home
//! app; a whole setting is one `ac_key`, and one code (infrared.rs).
use serde_json::{json, Value};

/// what the cloud calls such a remote
pub const MODEL: &str = "miir.aircondition.";
/// in the cloud's order
pub const MODES: [(&str, &str); 5] = [("cool", "制冷"), ("heat", "制热"), ("auto", "自动"), ("fan", "送风"), ("dry", "除湿")];
pub const FANS: [(&str, &str); 4] = [("auto", "自动"), ("low", "低速"), ("mid", "中速"), ("high", "高速")];

pub fn word(words: &[(&str, &'static str)], key: &str) -> Option<&'static str> {
    words.iter().find(|(k, _)| *k == key).map(|(_, w)| *w)
}

fn index(words: &[(&str, &str)], key: &str) -> Result<i64, String> {
    words.iter().position(|(k, _)| *k == key).map(|i| i as i64).ok_or_else(|| format!("没有 {key} 这个选项"))
}

fn name(words: &[(&str, &'static str)], i: i64) -> &'static str {
    words.get(i as usize).map_or("未知", |(_, w)| w)
}

fn numbers(v: &Value) -> Vec<i64> {
    v.as_array().into_iter().flatten().filter_map(Value::as_i64).collect()
}

/// The `ac_key` for what the user wants. `last`: the cloud's `ac_state`, what is not said stays like that;
/// `can`: the `functions` of the code set.
pub fn key(last: &Value, can: &Value, a: &Value) -> Result<String, String> {
    if a["power"] == false {
        return Ok("P1".into());
    }
    let said = ["mode", "fan", "vane"].iter().any(|k| a[k].as_str().is_some_and(|s| !s.is_empty())) || a["temperature"].as_i64().is_some_and(|t| t != 0);
    if !said && a["power"] != true {
        return Err("没说要设什么".into());
    }
    match setting(last, can, a) {
        Err(_) if !said => Ok("P0".into()), // the cloud may know
        r => r,
    }
}

fn setting(last: &Value, can: &Value, a: &Value) -> Result<String, String> {
    let s = |k: &str| a[k].as_str().unwrap_or("");
    let temperature = a["temperature"].as_i64().filter(|t| *t != 0);
    let mode = if s("mode").is_empty() { last["mode"].as_i64().ok_or("不知道空调现在的模式，请问用户要什么模式")? } else { index(&MODES, s("mode"))? };
    let word = name(&MODES, mode);
    let direct = match s("vane") {
        "" => last["direct"].as_i64(),
        "auto" => Some(0),
        v => match v.parse().ok().filter(|v| numbers(&can["swing"]["directs"]).contains(v)) {
            Some(v) => Some(v),
            None => return Err(format!("这台空调能固定的风向是 {:?}", numbers(&can["swing"]["directs"]))),
        },
    };
    let can = can["modes"].as_array().into_iter().flatten().find(|m| m["mode"] == mode).ok_or_else(|| format!("这台空调没有{word}模式"))?;
    let (temps, speeds) = (temperatures(can), numbers(&can["speeds"]));
    let t = match temperature.or_else(|| last["temperature"].as_i64().filter(|t| temps.contains(t))) {
        Some(t) if temps.contains(&t) => Some(t),
        Some(_) if temps.is_empty() => return Err(format!("这台空调在{word}模式下不能设温度")),
        Some(_) => return Err(format!("{word}模式能设的温度是 {temps:?}")),
        None if temps.is_empty() => None,
        None => return Err("不知道空调现在设的温度，请问用户要多少度".into()),
    };
    let f = if s("fan").is_empty() {
        last["speed"].as_i64().filter(|f| speeds.contains(f)).or(speeds.first().copied())
    } else {
        let f = index(&FANS, s("fan"))?;
        if !speeds.contains(&f) {
            return Err(format!("{word}模式没有{}风", name(&FANS, f)));
        }
        Some(f)
    };
    Ok(join(mode, t, f, direct))
}

/// A mode without temperatures lists 0.
fn temperatures(mode: &Value) -> Vec<i64> {
    numbers(&mode["temps"]).into_iter().filter(|t| *t > 0).collect()
}

/// `direct`: the louvres; 0, which is not written, lets them swing, then from the highest to the lowest
fn join(mode: i64, temperature: Option<i64>, speed: Option<i64>, direct: Option<i64>) -> String {
    let part = |c: char, v: Option<i64>| v.map_or(String::new(), |v| format!("_{c}{v}"));
    format!("M{mode}{}{}{}", part('T', temperature), part('S', speed), part('D', direct.filter(|d| *d > 0)))
}

/// Every key there is; those with the louvres as they are come first.
pub fn keys(can: &Value, last: &Value) -> Vec<String> {
    let or_none = |v: Vec<i64>| if v.is_empty() { vec![None] } else { v.into_iter().map(Some).collect() };
    let mut out = vec!["P1".to_string()];
    let now = last["direct"].as_i64().unwrap_or(0);
    let mut directs = numbers(&can["swing"]["directs"]);
    directs.push(0);
    directs.retain(|d| *d != now);
    directs.insert(0, now);
    for (d, m) in directs.iter().flat_map(|d| can["modes"].as_array().into_iter().flatten().map(move |m| (*d, m))) {
        let Some(mode) = m["mode"].as_i64() else { continue };
        for t in or_none(temperatures(m)) {
            out.extend(or_none(numbers(&m["speeds"])).into_iter().map(|s| join(mode, t, s, Some(d))));
        }
    }
    out
}

/// How to name every key there is, for the model.
pub const HELP: &str = "P1 关，P0 开；整个状态写成一个键，如 M1_T21_S1_D5：M 模式（0 制冷 1 制热 2 自动 3 送风 4 除湿），T 温度（temps 为 [0] 的模式不写 T），\
S 风速（0 自动，1–3 低中高），D 风向（directs 里的数，1 最高、数越大越低；不写 D 是自动摆动）。没要改的部分照 now 写";

/// The key of a state.
pub fn now(s: &Value) -> Option<String> {
    let n = |k: &str| s[k].as_i64();
    Some(join(n("mode")?, n("temperature").filter(|t| *t > 0), n("speed"), n("direct")))
}

/// The cloud's `ac_state` after a key.
pub fn after(last: &Value, key: &str) -> Value {
    let mut s = if last.is_object() { last.clone() } else { json!({}) };
    s["power_off"] = json!((key == "P1") as i64);
    if key.starts_with('M') {
        s["temperature"] = json!(-1);
        for part in key.split('_') {
            let field = match &part[..1] { "M" => "mode", "T" => "temperature", "S" => "speed", _ => "direct" };
            s[field] = json!(part[1..].parse::<i64>().unwrap_or(0));
        }
    }
    s
}

/// The cloud's `ac_state` in words.
pub fn describe(s: &Value) -> String {
    let Some(mode) = s["mode"].as_i64() else { return "状态未知".into() };
    let t = s["temperature"].as_i64().filter(|t| *t > 0).map_or(String::new(), |t| format!(" {t}度"));
    let vane = s["direct"].as_i64().map_or(String::new(), |d| if d > 0 { format!(" 风向{d}") } else { " 风向自动".into() });
    let set = format!("{}{t} 风速{}{vane}", name(&MODES, mode), name(&FANS, s["speed"].as_i64().unwrap_or(-1)));
    if s["power_off"] == 1 { format!("关着，之前是{set}") } else { format!("开着，{set}") }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_is_not_said_stays() {
        let can = json!({"modes": [{"mode": 0, "speeds": [0, 1, 2, 3], "temps": [16, 20, 26]}, {"mode": 1, "speeds": [0, 1], "temps": [20]},
                                   {"mode": 2, "speeds": [0, 1], "temps": [0]}, {"mode": 3, "speeds": [1, 2, 3], "temps": [0]}], "swing": {"directs": [1, 2, 3], "type": 2}});
        let last = json!({"mode": 0, "temperature": 26, "speed": 2, "power_off": 1, "direct": 0});
        let k = |a: Value| key(&last, &can, &a);
        assert_eq!(k(json!({"power": false, "mode": "heat"})).unwrap(), "P1");
        assert_eq!(k(json!({"power": true})).unwrap(), "M0_T26_S2");
        assert_eq!(key(&Value::Null, &can, &json!({"power": true})).unwrap(), "P0");
        assert_eq!(key(&json!({"mode": 2, "speed": 1, "direct": 3}), &can, &json!({"fan": "auto"})).unwrap(), "M2_S0_D3");
        assert_eq!(k(json!({"temperature": 20})).unwrap(), "M0_T20_S2");
        assert_eq!(k(json!({"fan": "high"})).unwrap(), "M0_T26_S3");
        assert_eq!(k(json!({"mode": "auto", "fan": "auto"})).unwrap(), "M2_S0");
        assert_eq!(k(json!({"mode": "heat", "temperature": 20})).unwrap(), "M1_T20_S0", "a speed this mode does not have");
        assert_eq!(k(json!({"mode": "fan"})).unwrap(), "M3_S2");
        assert_eq!(k(json!({"vane": "3"})).unwrap(), "M0_T26_S2_D3");
        assert_eq!(key(&json!({"mode": 2, "speed": 1, "direct": 3}), &can, &json!({"vane": "auto"})).unwrap(), "M2_S1");
        for bad in [json!({"vane": "4"}), json!({}), json!({"mode": "dry"}), json!({"mode": "auto", "temperature": 20}), json!({"temperature": 40}),
                    json!({"mode": "heat"}), json!({"mode": "fan", "fan": "auto"}), json!({"mode": "x"})] {
            assert!(k(bad.clone()).is_err(), "{bad}");
        }
        assert!(key(&Value::Null, &can, &json!({"temperature": 20})).is_err());
    }

    #[test]
    fn a_key_is_a_state() {
        let can = json!({"modes": [{"mode": 0, "speeds": [0, 1], "temps": [16, 17]}, {"mode": 2, "speeds": [1], "temps": [0]}, {"mode": 4}], "swing": {"directs": [1, 2], "type": 2}});
        let last = json!({"mode": 0, "temperature": 16, "speed": 0, "power_off": 1, "direct": 2});
        let keys = keys(&can, &last);
        assert_eq!((keys.len(), keys[7].as_str(), keys[18].as_str()), (19, "M0_T16_S0_D1", "M4"));
        assert_eq!(keys[..7], ["P1", "M0_T16_S0_D2", "M0_T16_S1_D2", "M0_T17_S0_D2", "M0_T17_S1_D2", "M2_S1_D2", "M4_D2"]);
        let on = after(&last, "M2_S1_D2");
        assert_eq!(on, json!({"mode": 2, "temperature": -1, "speed": 1, "power_off": 0, "direct": 2}));
        assert_eq!(after(&on, "P1"), json!({"mode": 2, "temperature": -1, "speed": 1, "power_off": 1, "direct": 2}));
    }

    #[test]
    fn says_how_it_is_set() {
        assert_eq!(describe(&json!({"mode": 1, "temperature": 20, "speed": 1, "power_off": 0})), "开着，制热 20度 风速低速");
        assert_eq!(describe(&json!({"mode": 2, "temperature": -1, "speed": 0, "power_off": 1, "direct": 5})), "关着，之前是自动 风速自动 风向5");
        assert_eq!(now(&json!({"mode": 2, "temperature": -1, "speed": 0, "direct": 5})).unwrap(), "M2_S0_D5");
        assert_eq!(describe(&Value::Null), "状态未知");
    }
}
