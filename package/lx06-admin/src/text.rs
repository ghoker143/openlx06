//! The languages of the page. The English text is the key, in the code as well as in what the agent answers; another
//! language is a table of (English, translated) and a line in ALL. What it lacks stays English.
pub struct Lang {
    /// as in <html lang>
    pub code: &'static str,
    words: &'static [(&'static str, &'static str)],
}

static ALL: [&Lang; 1] = [&Lang { code: "en", words: &[] }];

/// The first one the browser asks for that there is.
pub fn choose(accept_language: &str) -> &'static Lang {
    let wanted = accept_language.split(',').map(|l| l.split([';', '-']).next().unwrap_or("").trim());
    wanted.filter_map(|w| ALL.iter().find(|l| l.code.eq_ignore_ascii_case(w))).next().unwrap_or(&ALL[0])
}

impl Lang {
    pub fn t<'a>(&self, english: &'a str) -> &'a str {
        self.words.iter().find(|(e, _)| *e == english).map_or(english, |(_, t)| *t)
    }

    /// With something put in for each {}.
    pub fn fill(&self, english: &str, with: &[&dyn std::fmt::Display]) -> String {
        let mut parts = self.t(english).split("{}");
        let mut out = parts.next().unwrap_or("").to_string();
        for (i, p) in parts.enumerate() {
            out += &with.get(i).map(ToString::to_string).unwrap_or_default();
            out += p;
        }
        out
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn languages() {
        assert_eq!((choose("zh-CN,zh;q=0.9,en;q=0.8").code, choose("").code), ("en", "en"));
        let l = Lang { code: "de", words: &[("{} of {}", "{} von {}")] };
        assert_eq!((l.fill("{} of {}", &[&1, &"{}"]).as_str(), l.t("Save")), ("1 von {}", "Save"));
    }
}
