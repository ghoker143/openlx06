//! Sentences that need no model: the speaker's own volume, playback and clock, and the conversation itself. Exact phrasings only; commands
//! for other devices are learned instead (memory.rs).
use crate::util::local_parts;

#[derive(Debug, PartialEq)]
pub enum Quick {
    Volume,
    SetVolume(i64),
    AddVolume(i64),
    Media(&'static str),
    /// whatever makes noise
    Stop,
    Time,
    Date,
    /// begin a new conversation; the present one is gone
    NewTalk,
    /// the same, asked for as a deletion
    DropTalk,
}
use Quick::*;

/// 0..=100, in digits or Chinese ("三十五", "三五", "一百").
fn number(s: &str) -> Option<i64> {
    let digit = |s: &str| "零一二三四五六七八九".chars().position(|c| s.chars().eq([c])).map(|n| n as i64)
        .or(if s == "两" { Some(2) } else { None });
    let n = if let Ok(n) = s.parse() {
        n
    } else if s == "一百" {
        100
    } else if let Some((a, b)) = s.split_once('十') {
        let tens = if a.is_empty() { 1 } else { digit(a)? };
        tens * 10 + if b.is_empty() { 0 } else { digit(b)? }
    } else {
        let mut c = s.char_indices();
        match (c.next(), c.next(), c.next()) {
            (Some(_), Some((i, _)), None) => digit(&s[..i])? * 10 + digit(&s[i..])?,
            _ => digit(s)?,
        }
    };
    (0..=100).contains(&n).then_some(n)
}

pub fn parse(text: &str) -> Option<Quick> {
    let t = text.trim_end_matches(['。', '！', '？', '!', '?', '.']).trim();
    let t = t.trim_start_matches("请").trim_start_matches("帮我").trim_start_matches('把');
    Some(match t {
        "音量" | "音量多少" | "音量是多少" | "现在音量是多少" | "现在音量多少" | "当前音量" => Volume,
        "声音小一点" | "声音调小一点" | "小声一点" | "小点声" | "音量调小一点" | "音量小一点" | "声音小点" => AddVolume(-10),
        "声音大一点" | "声音调大一点" | "大声一点" | "大点声" | "音量调大一点" | "音量大一点" | "声音大点" => AddVolume(10),
        "暂停" | "暂停音乐" | "暂停播放" => Media("pause"),
        "继续播放" | "继续播放音乐" | "恢复播放" => Media("resume"),
        "下一首" | "切歌" | "换一首" => Media("next"),
        "上一首" => Media("previous"),
        "停" | "停止" | "停下" | "别响了" | "停止闹钟" | "关闭闹钟" | "关掉闹钟" | "停止播放" | "别放了" | "别唱了" | "闭嘴" | "安静" => Stop,
        "几点了" | "现在几点" | "现在几点了" | "现在几点钟" => Time,
        "今天几号" | "今天星期几" | "今天是几号" | "今天是星期几" | "今天周几" => Date,
        _ if talk(t).is_some() => talk(t)?,
        _ => {
            let n = ["音量", "声音"].iter().find_map(|w| t.strip_prefix(w))?;
            let n = ["调到", "调成", "设为", "设到", "开到"].iter().find_map(|w| n.strip_prefix(w))?;
            SetVolume(number(n.trim_start_matches("百分之").trim_end_matches(['%', '％']))?)
        }
    })
}

/// "开个新对话", "把当前对话删掉", "清空刚才的聊天记录"
fn talk(t: &str) -> Option<Quick> {
    const NOUNS: [&str; 5] = ["对话", "会话", "聊天记录", "对话记录", "聊天"];
    const WHICH: [&str; 11] = ["这次的", "这次", "这个", "这段", "当前的", "当前", "本次", "刚才的", "刚刚的", "现在的", ""];
    let this = |s: &str| WHICH.iter().any(|w| s.strip_prefix(w).is_some_and(|n| NOUNS.contains(&n)));
    let t = t.trim_end_matches(['吧', '了']);
    if ["开", "开个", "开一个", "开始", "开始一个", "开启", "开启一个", "新开一个", "来个", "换个", "换一个", "重新开始", "重新开始一个", ""].iter()
        .filter_map(|v| t.strip_prefix(v)).any(|n| ["新对话", "新的对话", "新会话", "新的会话"].contains(&n))
        || ["重新开始对话", "重开对话", "重新开个对话", "新开对话"].contains(&t) {
        return Some(NewTalk);
    }
    let gone = ["删除", "删掉", "删了", "清空", "清除", "清掉"].iter().any(|v| t.strip_prefix(v).is_some_and(this))
        || ["删除", "删掉", "删", "清空", "清除", "清掉"].iter().any(|v| t.strip_suffix(v).is_some_and(this));
    gone.then_some(DropTalk)
}

pub fn time(now: i64) -> String {
    let (_, _, _, h, m, _, _) = local_parts(now);
    match m {
        0 => format!("现在{h}点整。"),
        1..=9 => format!("现在{h}点零{m}分。"),
        _ => format!("现在{h}点{m}分。"),
    }
}

pub fn date(now: i64) -> String {
    let (_, mo, d, _, _, _, w) = local_parts(now);
    format!("今天是{mo}月{d}日，星期{}。", ["一", "二", "三", "四", "五", "六", "日"][w as usize])
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn phrases() {
        for (t, n) in [("音量调到30", 30), ("把音量调到三十五。", 35), ("声音调成百分之五十", 50), ("音量设为十", 10), ("音量调到一百", 100), ("音量调到三五", 35)] {
            assert_eq!(parse(t), Some(SetVolume(n)), "{t}");
        }
        assert_eq!(parse("停。"), Some(Stop));
        assert_eq!(parse("下一首"), Some(Media("next")));
        for t in ["开个新对话", "帮我开一个新的对话吧。", "新对话", "重新开始对话"] {
            assert_eq!(parse(t), Some(NewTalk), "{t}");
        }
        for t in ["删除当前对话", "把这次对话删掉", "清空刚才的聊天记录。", "把当前的对话删了吧", "删除对话"] {
            assert_eq!(parse(t), Some(DropTalk), "{t}");
        }
        for t in ["删除昨天的对话", "删除闹钟", "对话是什么", "把对话框删掉", "新对话怎么开"] {
            assert_eq!(parse(t), None, "{t}");
        }
        for t in ["音量调到101", "音量调到很大", "电视音量调到30", "客厅灯", "几点了伦敦", "停车场在哪", ""] {
            assert_eq!(parse(t), None, "{t}");
        }
    }

    #[test]
    fn clock() {
        assert_eq!(time(1766362020), "现在8点零7分。"); // 2025-12-22 00:07 UTC
        assert_eq!(date(1766362020), "今天是12月22日，星期一。");
    }
}
