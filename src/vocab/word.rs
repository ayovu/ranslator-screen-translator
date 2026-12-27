//! What a word is: its fields and their limits, the rule that makes two words the same word, times
//! and ids. Sections 3, 4 and 5 of `VOCAB_SYNC_CONTRACT.md`. Nothing here reads or writes a file.
use crate::language;
use anyhow::{Result, anyhow, bail};
use serde_json::{Map, Value};
use time::{OffsetDateTime, format_description::well_known::Rfc3339};
use unicode_normalization::UnicodeNormalization;

/// Fields under their names in the contract.
pub type Fields = Map<String, Value>;

/// Who saved the words that are kept here.
pub const SOURCE_APP: &str = "ranslator";
/// The longest word or phrase, in code points like every limit here. A longer one is refused.
pub const MAX_TERM: usize = 200;
/// The language of a word when nobody knows it.
pub const UNKNOWN: &str = "und";

const MAX_TRANSLATION: usize = 500;
const MAX_LANGUAGE: usize = 35;
const MAX_IPA: usize = 200;
const MAX_PART_OF_SPEECH: usize = 40;
const MAX_DEFINITION: usize = 1000;
const MAX_CONTEXT: usize = 1000;
const MAX_TITLE: usize = 200;

/// A word as its owner sees it: what the server sent last with the changes that still wait on top.
#[derive(Clone, PartialEq)]
#[cfg_attr(test, derive(Debug))]
pub struct Word {
    pub id: String,
    pub term: String,
    pub translation: Option<String>,
    pub source_lang: String,
    pub target_lang: Option<String>,
    pub ipa: Option<String>,
    /// The sounds were made by rule (espeak-ng), so better ones may replace them.
    pub ipa_made: bool,
    pub part_of_speech: Option<String>,
    pub definition: Option<String>,
    pub context_sentence: Option<String>,
    pub source_app: String,
    pub source_title: Option<String>,
    pub source_url: Option<String>,
    pub known: bool,
    /// Times are milliseconds since 1970 here and compared as numbers: the server writes
    /// `…00.000Z` where a device may have written `…00Z`.
    pub created_at: i64,
    pub updated_at: i64,
    pub deleted_at: Option<i64>,
}

impl Word {
    pub fn removed(&self) -> bool {
        self.deleted_at.is_some()
    }

    /// A word from an answer of the server. `None` when it has no id or no term, which no server
    /// that follows the contract sends.
    pub fn from_server(fields: &Fields) -> Option<Self> {
        let id = fields.get("id")?.as_str()?;
        if id.is_empty() || id.len() > 64 {
            return None;
        }
        let mut word = Self {
            id: id.to_owned(),
            term: String::new(),
            translation: None,
            source_lang: UNKNOWN.into(),
            target_lang: None,
            ipa: None,
            ipa_made: false,
            part_of_speech: None,
            definition: None,
            context_sentence: None,
            source_app: String::new(),
            source_title: None,
            source_url: None,
            known: false,
            created_at: 0,
            updated_at: 0,
            deleted_at: None,
        };
        word.apply(fields);
        word.updated_at = fields.get("updated_at").and_then(time).unwrap_or(0);
        (!word.term.is_empty()).then_some(word)
    }

    /// Puts changed fields on the word. Fields it does not know, and `updated_at`, are left alone.
    /// Sounds made by rule never take the place of better ones, and go with the old letters.
    pub fn apply(&mut self, fields: &Fields) {
        if self.outgrows_its_sounds(fields) {
            self.ipa = None;
            self.ipa_made = false;
        }
        for (name, value) in fields {
            match name.as_str() {
                "term" => set(&mut self.term, value),
                "translation" => self.translation = text(value),
                "source_lang" => set(&mut self.source_lang, value),
                "target_lang" => self.target_lang = text(value),
                "ipa" if !self.keeps_its_sounds(fields) => {
                    self.ipa = text(value);
                    self.ipa_made = self.ipa.is_some() && flag(fields, "ipa_made");
                }
                "part_of_speech" => self.part_of_speech = text(value),
                "definition" => self.definition = text(value),
                "context_sentence" => self.context_sentence = text(value),
                "source_app" => set(&mut self.source_app, value),
                "source_title" => self.source_title = text(value),
                "source_url" => self.source_url = text(value),
                "known" => self.known = value.as_bool().unwrap_or(self.known),
                "created_at" => self.created_at = time(value).unwrap_or(self.created_at),
                "deleted_at" => self.deleted_at = time(value),
                _ => (),
            }
        }
    }

    /// Whether the word has sounds from a dictionary or a person, and `fields` only made ones.
    pub fn keeps_its_sounds(&self, fields: &Fields) -> bool {
        self.ipa.is_some() && !self.ipa_made && flag(fields, "ipa_made")
    }

    /// Whether `fields` bring other letters or another language to a word whose sounds were made by
    /// rule: those belong to the old letters.
    pub fn outgrows_its_sounds(&self, fields: &Fields) -> bool {
        let other = |name: &str, now: &str| {
            fields
                .get(name)
                .and_then(text)
                .is_some_and(|value| value != now)
        };
        self.ipa_made && (other("term", &self.term) || other("source_lang", &self.source_lang))
    }

    /// Whether the word has something in this field that an addition must not touch. The sentence,
    /// its title and its address are one thing.
    pub fn has(&self, name: &str) -> bool {
        match name {
            "translation" => self.translation.is_some(),
            "source_lang" => self.source_lang != UNKNOWN,
            // It belongs to the translation that is there.
            "target_lang" => self.translation.is_some() || self.target_lang.is_some(),
            "ipa" | "ipa_made" => self.ipa.is_some(),
            "part_of_speech" => self.part_of_speech.is_some(),
            "definition" => self.definition.is_some(),
            "context_sentence" | "source_title" | "source_url" => {
                self.context_sentence.is_some()
                    || self.source_title.is_some()
                    || self.source_url.is_some()
            }
            _ => true,
        }
    }

    /// Removes from `fields` what an addition may not touch.
    pub fn only_missing(&self, fields: &mut Fields) {
        // Whoever finds out the language also knows how the word sounds in it.
        let silent =
            self.ipa_made && !self.has("source_lang") && fields.contains_key("source_lang");
        fields.retain(|name, _| {
            !self.has(name) || (silent && matches!(name.as_str(), "ipa" | "ipa_made"))
        });
    }

    /// The whole word as it is sent. What is empty is left out: the server has nothing there either.
    pub fn whole(&self) -> Fields {
        let mut fields = Fields::new();
        let mut put = |name: &str, value: &Option<String>| {
            if let Some(value) = value {
                fields.insert(name.into(), value.as_str().into());
            }
        };
        put("translation", &self.translation);
        put("target_lang", &self.target_lang);
        put("ipa", &self.ipa);
        put("part_of_speech", &self.part_of_speech);
        put("definition", &self.definition);
        put("context_sentence", &self.context_sentence);
        put("source_title", &self.source_title);
        put("source_url", &self.source_url);
        if self.ipa.is_some() {
            fields.insert("ipa_made".into(), self.ipa_made.into());
        }
        fields.insert("term".into(), self.term.as_str().into());
        fields.insert("source_lang".into(), self.source_lang.as_str().into());
        fields.insert("source_app".into(), self.source_app.as_str().into());
        fields.insert("known".into(), self.known.into());
        fields.insert("created_at".into(), iso(self.created_at).into());
        if let Some(at) = self.deleted_at {
            fields.insert("deleted_at".into(), iso(at).into());
        }
        fields
    }
}

fn set(field: &mut String, value: &Value) {
    if let Some(value) = text(value) {
        *field = value;
    }
}
/// An empty string counts as nothing.
fn text(value: &Value) -> Option<String> {
    value
        .as_str()
        .filter(|value| !value.is_empty())
        .map(str::to_owned)
}
fn flag(fields: &Fields, name: &str) -> bool {
    fields.get(name).and_then(Value::as_bool).unwrap_or(false)
}

/// What the interface knows about a word when Save is pressed, or adds to it later.
#[derive(Clone, Default)]
pub struct Details {
    pub translation: Option<String>,
    pub source_lang: Option<String>,
    pub target_lang: Option<String>,
    pub ipa: Option<String>,
    pub part_of_speech: Option<String>,
    pub definition: Option<String>,
    pub context: Option<String>,
    pub title: Option<String>,
}

impl Details {
    /// Reads the fields of a message as they are named there. A field that is not in the message
    /// is not in the result either. `term` finds the place of the word in a very long sentence.
    pub fn from_message(message: &Value, term: &str) -> Self {
        let read = |name: &str, limit: usize| message[name].as_str().and_then(|v| short(v, limit));
        let translation = read("translation", MAX_TRANSLATION);
        Self {
            // The language of a translation says nothing without one.
            target_lang: translation
                .as_ref()
                .and_then(|_| message["target"].as_str().and_then(tag)),
            translation,
            source_lang: message["source"].as_str().and_then(tag),
            ipa: message["ipa"].as_str().and_then(sounds),
            part_of_speech: read("part_of_speech", MAX_PART_OF_SPEECH).map(|v| v.to_lowercase()),
            definition: read("definition", MAX_DEFINITION),
            context: message["context"].as_str().and_then(|v| sentence(v, term)),
            title: read("title", MAX_TITLE),
        }
    }

    /// The same as fields of the contract. Sounds from Ranslator are always made by rule.
    pub fn fields(&self) -> Fields {
        let mut fields = Fields::new();
        for (name, value) in [
            ("translation", &self.translation),
            ("source_lang", &self.source_lang),
            ("target_lang", &self.target_lang),
            ("ipa", &self.ipa),
            ("part_of_speech", &self.part_of_speech),
            ("definition", &self.definition),
            ("context_sentence", &self.context),
            ("source_title", &self.title),
        ] {
            if let Some(value) = value {
                fields.insert(name.into(), value.as_str().into());
            }
        }
        if self.ipa.is_some() {
            fields.insert("ipa_made".into(), true.into());
        }
        fields
    }
}

/// The fields an edit from the interface changes, under their names in the contract. An empty text
/// empties the field; what cannot be read as the field's type is left out.
pub fn changes(message: &Value) -> Fields {
    let mut fields = Fields::new();
    let Some(object) = message.as_object() else {
        return fields;
    };
    for (name, value) in object {
        if name == "known" {
            if let Some(known) = value.as_bool() {
                fields.insert(name.clone(), known.into());
            }
            continue;
        }
        let Some(value) = value.as_str().or_else(|| value.is_null().then_some("")) else {
            continue;
        };
        let (name, value) = match name.as_str() {
            "translation" => ("translation", short(value, MAX_TRANSLATION)),
            "part_of_speech" => (
                "part_of_speech",
                short(value, MAX_PART_OF_SPEECH).map(|v| v.to_lowercase()),
            ),
            "definition" => ("definition", short(value, MAX_DEFINITION)),
            "ipa" => ("ipa", sounds(value)),
            "target" => ("target_lang", tag(value)),
            "source" => match tag(value) {
                Some(value) => ("source_lang", Some(value)),
                None => continue,
            },
            _ => continue,
        };
        if name == "ipa" && value.is_some() {
            fields.insert("ipa_made".into(), true.into());
        }
        // Without a translation there is nothing whose language could be named.
        if name == "translation" && value.is_none() {
            fields.insert("target_lang".into(), Value::Null);
        }
        fields.insert(name.into(), value.map_or(Value::Null, Value::String));
    }
    if fields.get("translation").is_some_and(Value::is_null) {
        fields.insert("target_lang".into(), Value::Null);
    }
    fields
}

/// The word or phrase as it is kept: one line, without the spaces and punctuation around it.
pub fn term(value: &str) -> Result<String> {
    let line = line(value);
    let term = line.trim_matches(edge);
    if term.is_empty() {
        bail!("There is no word to save here.");
    }
    if term.chars().count() > MAX_TERM {
        bail!("This text is too long to be saved as a word. Select one word or a short phrase.");
    }
    Ok(term.to_owned())
}

/// What makes two words the same word, together with their languages: NFKC, one space between
/// words, straight apostrophes, no punctuation around, and lower case except in German.
pub fn key(term: &str, source_lang: &str) -> String {
    // An apostrophe is replaced before and after: NFKC takes some of them apart.
    let normal: String = term
        .chars()
        .map(straight)
        .collect::<String>()
        .nfkc()
        .map(straight)
        .collect();
    let normal = line(&normal);
    let bare = match normal.trim_matches(edge) {
        "" => normal.as_str(),
        bare => bare,
    };
    if family(source_lang) == "de" {
        bare.to_owned()
    } else {
        bare.to_lowercase()
    }
}

fn straight(c: char) -> char {
    match c {
        '\u{2018}' | '\u{2019}' | '\u{201B}' | '\u{02BC}' | '\u{02B9}' | '\u{2032}' | '`'
        | '\u{00B4}' | '\u{FF07}' => '\'',
        c => c,
    }
}

/// The language without its region: `en` for `en-gb`.
pub fn family(tag: &str) -> String {
    language::normalize(tag)
}

/// A language as the contract writes it: a BCP 47 tag in lower case. `None` when it is not known.
pub fn tag(value: &str) -> Option<String> {
    let value = value.trim().replace('_', "-").to_lowercase();
    let (primary, rest) = value.split_once('-').unwrap_or((&value, ""));
    // Also understands `eng` and `English`.
    let base = language::normalize(primary);
    if !(2..=3).contains(&base.len())
        || !base.bytes().all(|b| b.is_ascii_lowercase())
        || base == UNKNOWN
    {
        return None;
    }
    let region = !rest.is_empty()
        && rest.split('-').all(|part| {
            (1..=8).contains(&part.len()) && part.bytes().all(|b| b.is_ascii_alphanumeric())
        });
    let whole = format!("{base}-{rest}");
    Some(if region && whole.len() <= MAX_LANGUAGE {
        whole
    } else {
        base
    })
}

/// Characters that take no room and only get in the way of finding a word again. The joiners of
/// Persian and Indian scripts are not among them.
fn invisible(c: char) -> bool {
    matches!(c, '\u{AD}' | '\u{200B}' | '\u{200E}' | '\u{200F}' | '\u{202A}'..='\u{202E}'
        | '\u{2060}' | '\u{2066}'..='\u{2069}' | '\u{FEFF}')
}

/// One line with single spaces.
fn line(value: &str) -> String {
    let mut out = String::with_capacity(value.len());
    for c in value.chars().filter(|c| !invisible(*c)) {
        if c.is_whitespace() || c.is_control() {
            if !out.ends_with(' ') {
                out.push(' ');
            }
        } else {
            out.push(c);
        }
    }
    out.trim().to_owned()
}

/// Spaces and punctuation, as they stand around a word that was picked from a text.
fn edge(c: char) -> bool {
    c.is_whitespace() || punctuation(c)
}
fn punctuation(c: char) -> bool {
    if c.is_ascii() {
        // The others are symbols: `C++`, `$100` and `<br>` keep theirs.
        return c.is_ascii_punctuation()
            && !matches!(c, '$' | '+' | '<' | '=' | '>' | '^' | '`' | '|' | '~');
    }
    matches!(c,
        '¡' | '§' | '«' | '¶' | '·' | '»' | '¿'
        | '\u{37E}' | '\u{387}' | '\u{55A}'..='\u{55F}' | '\u{589}' | '\u{58A}'
        | '\u{5BE}' | '\u{5C0}' | '\u{5C3}' | '\u{5C6}' | '\u{5F3}' | '\u{5F4}'
        | '\u{609}' | '\u{60A}' | '\u{60C}' | '\u{60D}' | '\u{61B}' | '\u{61D}'..='\u{61F}'
        | '\u{66A}'..='\u{66D}' | '\u{6D4}' | '\u{700}'..='\u{70D}' | '\u{964}' | '\u{965}'
        | '\u{970}' | '\u{DF4}' | '\u{E4F}' | '\u{E5A}' | '\u{E5B}' | '\u{F04}'..='\u{F12}'
        | '\u{F3A}'..='\u{F3D}' | '\u{104A}'..='\u{104F}' | '\u{10FB}' | '\u{1360}'..='\u{1368}'
        | '\u{17D4}'..='\u{17D6}' | '\u{17D8}'..='\u{17DA}' | '\u{1800}'..='\u{180A}'
        | '\u{2010}'..='\u{2027}' | '\u{2030}'..='\u{2043}' | '\u{2045}'..='\u{2051}'
        | '\u{2053}'..='\u{205E}' | '\u{207D}' | '\u{207E}' | '\u{208D}' | '\u{208E}'
        | '\u{2308}'..='\u{230B}' | '\u{2329}' | '\u{232A}' | '\u{2768}'..='\u{2775}'
        | '\u{27E6}'..='\u{27EF}' | '\u{2983}'..='\u{2998}' | '\u{2E00}'..='\u{2E4F}'
        | '\u{3001}'..='\u{3003}' | '\u{3008}'..='\u{3011}' | '\u{3014}'..='\u{301F}'
        | '\u{3030}' | '\u{303D}' | '\u{30A0}' | '\u{30FB}' | '\u{FE10}'..='\u{FE19}'
        | '\u{FE30}'..='\u{FE52}' | '\u{FE54}'..='\u{FE61}' | '\u{FE63}' | '\u{FE68}'
        | '\u{FE6A}' | '\u{FE6B}' | '\u{FF01}'..='\u{FF03}' | '\u{FF05}'..='\u{FF0A}'
        | '\u{FF0C}'..='\u{FF0F}' | '\u{FF1A}' | '\u{FF1B}' | '\u{FF1F}' | '\u{FF20}'
        | '\u{FF3B}'..='\u{FF3D}' | '\u{FF3F}' | '\u{FF5B}' | '\u{FF5D}' | '\u{FF5F}'..='\u{FF65}')
}

/// A text of at most `limit` code points; nothing when it is empty. Line breaks stay.
fn short(value: &str, limit: usize) -> Option<String> {
    let clean: String = value
        .chars()
        .filter(|c| !invisible(*c) && (!c.is_control() || *c == '\n'))
        .collect();
    let cut: String = clean.trim().chars().take(limit).collect();
    let cut = cut.trim_end();
    (!cut.is_empty()).then(|| cut.to_owned())
}

/// A transcription without the slashes or brackets around it.
fn sounds(value: &str) -> Option<String> {
    let value = line(value);
    short(
        value.trim_matches(|c: char| c.is_whitespace() || matches!(c, '/' | '[' | ']')),
        MAX_IPA,
    )
}

/// The sentence a word was met in. Of a very long one the part around the word is kept. The word
/// alone is not a sentence.
fn sentence(value: &str, term: &str) -> Option<String> {
    let value = line(value);
    if value.is_empty() || key(&value, UNKNOWN) == key(term, UNKNOWN) {
        return None;
    }
    let letters: Vec<char> = value.chars().collect();
    if letters.len() <= MAX_CONTEXT {
        return Some(value);
    }
    let wanted = term.to_lowercase();
    let lower = value.to_lowercase();
    // Lower case can have another length; then the place is a little off, which does no harm.
    let place = lower
        .find(&wanted)
        .map_or(0, |at| lower[..at].chars().count())
        .min(letters.len());
    let room = MAX_CONTEXT.saturating_sub(term.chars().count()) / 2;
    let start = place.saturating_sub(room).min(letters.len() - MAX_CONTEXT);
    let part: String = letters[start..start + MAX_CONTEXT].iter().collect();
    Some(part.trim().to_owned())
}

/// Milliseconds since 1970 as the contract writes a time, always with three decimals.
pub fn iso(milliseconds: i64) -> String {
    let at = OffsetDateTime::from_unix_timestamp_nanos(i128::from(milliseconds) * 1_000_000)
        .unwrap_or(OffsetDateTime::UNIX_EPOCH);
    format!(
        "{:04}-{:02}-{:02}T{:02}:{:02}:{:02}.{:03}Z",
        at.year(),
        u8::from(at.month()),
        at.day(),
        at.hour(),
        at.minute(),
        at.second(),
        at.millisecond()
    )
}
/// Reads `…:00Z` and `…:00.000Z` alike, as milliseconds since 1970.
pub fn instant(value: &str) -> Option<i64> {
    let at = OffsetDateTime::parse(value, &Rfc3339).ok()?;
    i64::try_from(at.unix_timestamp_nanos().div_euclid(1_000_000)).ok()
}
fn time(value: &Value) -> Option<i64> {
    value.as_str().and_then(instant)
}
/// The time of this computer in milliseconds since 1970.
pub fn now() -> i64 {
    std::time::SystemTime::now()
        .duration_since(std::time::UNIX_EPOCH)
        .map_or(0, |since| since.as_millis() as i64)
}

/// A random UUID (version 4).
pub fn new_id() -> Result<String> {
    let mut bytes = random::<16>()?;
    bytes[6] = bytes[6] & 0x0f | 0x40;
    bytes[8] = bytes[8] & 0x3f | 0x80;
    let hex = hex(&bytes);
    Ok(format!(
        "{}-{}-{}-{}-{}",
        &hex[..8],
        &hex[8..12],
        &hex[12..16],
        &hex[16..20],
        &hex[20..]
    ))
}
/// How this installation calls itself in every request, for as long as it lives.
pub fn new_client() -> Result<String> {
    Ok(format!("ranslator-{}", hex(&random::<4>()?)))
}
fn random<const N: usize>() -> Result<[u8; N]> {
    let mut bytes = [0; N];
    getrandom::fill(&mut bytes)
        .map_err(|_| anyhow!("This computer gives out no random numbers, so nothing was saved."))?;
    Ok(bytes)
}
fn hex(bytes: &[u8]) -> String {
    bytes.iter().map(|byte| format!("{byte:02x}")).collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use serde_json::json;

    fn object(value: Value) -> Fields {
        value.as_object().unwrap().clone()
    }

    #[test]
    fn a_term_is_one_line_without_what_stands_around_it() {
        for (given, kept) in [
            ("ubiquitous", "ubiquitous"),
            ("  “ubiquitous,”\n", "ubiquitous"),
            ("take\n  off…", "take off"),
            ("¿Dónde?", "Dónde"),
            ("(well-being)", "well-being"),
            ("don’t", "don’t"),
            ("C++", "C++"),
            ("«тривалий»", "тривалий"),
            ("「言葉」。", "言葉"),
            ("كلمة؟", "كلمة"),
            ("co\u{ad}operate\u{200b}", "cooperate"),
            // The joiner in a Persian word is a part of its spelling.
            ("می\u{200c}خواهم", "می\u{200c}خواهم"),
        ] {
            assert_eq!(term(given).unwrap(), kept, "{given:?}");
        }
        for empty in ["", "  \n", "?!…", "\u{200b}"] {
            assert!(term(empty).is_err(), "{empty:?}");
        }
        // The limit counts characters, not bytes.
        assert_eq!(term(&"є".repeat(200)).unwrap().chars().count(), 200);
        let error = term(&"є".repeat(201)).err().unwrap().to_string();
        assert!(error.contains("too long") && !error.contains('є'));
    }

    #[test]
    fn two_words_are_the_same_by_the_rule_of_the_contract() {
        let same = |a: &str, b: &str, language: &str| key(a, language) == key(b, language);
        assert!(same("Ubiquitous", "ubiquitous", "en"));
        assert!(same("take  off", "Take off.", "en-gb"));
        assert!(same("don’t", "don't", "en"));
        assert!(same("п’ять", "п'ять", "uk"));
        assert!(same("пʼять", "п´ять", "uk"));
        // NFKC: a ligature, full width letters, a letter with its accent apart.
        assert!(same("ﬁnd", "find", "en"));
        assert!(same("ｗｏｒｄ", "word", "en"));
        assert!(same("cafe\u{301}", "café", "fr"));
        assert!(same("“word”", "word", "en"));
        // German writes nouns with a capital, and keeps them apart from verbs.
        assert!(!same("Essen", "essen", "de"));
        assert!(!same("Essen", "essen", "de-at"));
        assert!(same("Essen", "essen", "nl"));
        assert!(!same("word", "words", "en"));
        // Something without a letter still has a key.
        assert_eq!(key("?!", "en"), "?!");
    }

    #[test]
    fn languages_are_lower_case_tags() {
        for (given, kept) in [
            ("en", Some("en")),
            ("pt-BR", Some("pt-br")),
            ("zh_Hans", Some("zh-hans")),
            ("eng", Some("en")),
            ("Ukrainian", Some("uk")),
            ("yue", Some("yue")),
            ("en-", Some("en")),
            ("en-not a region", Some("en")),
            ("", None),
            ("auto", None),
            ("und", None),
            ("?", None),
            ("eng+ukr", None),
        ] {
            assert_eq!(tag(given).as_deref(), kept, "{given:?}");
        }
        assert_eq!(family("en-gb"), family("en"));
        assert_ne!(family("en"), family(UNKNOWN));
        assert!(
            tag(&format!(
                "en-{}",
                "abcdefgh-".repeat(6).trim_end_matches('-')
            ))
            .unwrap()
                == "en"
        );
    }

    #[test]
    fn times_are_read_with_and_without_decimals_and_written_with_them() {
        assert_eq!(
            instant("2026-12-25T22:10:00Z"),
            instant("2026-12-25T22:10:00.000Z")
        );
        let at = instant("2026-12-25T22:10:00.412Z").unwrap();
        assert_eq!(iso(at), "2026-12-25T22:10:00.412Z");
        assert_eq!(iso(at + 1), "2026-12-25T22:10:00.413Z");
        assert_eq!(iso(at - 412), "2026-12-25T22:10:00.000Z");
        assert_eq!(
            instant("2026-12-25T23:10:00+01:00"),
            instant("2026-12-25T22:10:00Z")
        );
        // More decimals than a millisecond has are not rounded up into the future.
        assert_eq!(instant("2026-12-25T22:10:00.4129Z"), Some(at));
        assert_eq!(iso(0), "1970-01-01T00:00:00.000Z");
        assert_eq!(iso(-1), "1969-12-31T23:59:59.999Z");
        assert_eq!(instant("yesterday"), None);
        assert!(iso(i64::MAX).starts_with("1970-"));
        assert!(now() > at - 366 * 86_400_000);
    }

    #[test]
    fn ids_are_random_and_have_the_form_the_server_expects() {
        let id = new_id().unwrap();
        assert_eq!(id.len(), 36);
        assert_eq!(id.as_bytes()[14], b'4');
        assert!(matches!(id.as_bytes()[19], b'8' | b'9' | b'a' | b'b'));
        assert!(
            id.chars()
                .all(|c| c == '-' || c.is_ascii_digit() || ('a'..='f').contains(&c))
        );
        assert_ne!(id, new_id().unwrap());
        let client = new_client().unwrap();
        assert_eq!(client.len(), "ranslator-".len() + 8);
        assert!((3..=64).contains(&client.len()));
    }

    #[test]
    fn details_are_cut_to_the_limits_and_never_refused() {
        let long = "я".repeat(3000);
        let details = Details::from_message(
            &json!({"translation": long, "source": "RU", "target": "pt_BR", "ipa": "/juː/",
                "part_of_speech": "Noun", "definition": long, "context": "Очень длинное слово.",
                "title": long}),
            "слово",
        )
        .fields();
        let length = |name: &str| details[name].as_str().unwrap().chars().count();
        assert_eq!(length("translation"), 500);
        assert_eq!(length("definition"), 1000);
        assert_eq!(length("source_title"), 200);
        assert_eq!(details["ipa"], "juː");
        assert_eq!(details["ipa_made"], true);
        assert_eq!(details["part_of_speech"], "noun");
        assert_eq!(details["source_lang"], "ru");
        assert_eq!(details["target_lang"], "pt-br");
        // Wrong types and empty texts are nothing, and without a translation no language of it.
        let details = Details::from_message(
            &json!({"translation": " ", "target": "uk", "ipa": 5, "source": "auto", "context": "Word."}),
            "word",
        )
        .fields();
        assert!(details.is_empty(), "{details:?}");
    }

    #[test]
    fn a_long_sentence_keeps_the_part_around_the_word() {
        let text = format!("{} Ubiquitous {}", "a ".repeat(900), "b ".repeat(900));
        let kept = sentence(&text, "ubiquitous").unwrap();
        assert!(kept.contains("Ubiquitous"));
        assert!(kept.chars().count() <= 1000);
        assert!(kept.starts_with('a') && kept.ends_with('b'));
        // At either end the whole length is used.
        let kept = sentence(&format!("Ubiquitous {}", "c ".repeat(900)), "ubiquitous").unwrap();
        assert!(kept.starts_with("Ubiquitous") && kept.chars().count() >= 999);
        let kept = sentence(&format!("{}ubiquitous", "c ".repeat(900)), "ubiquitous").unwrap();
        assert!(kept.ends_with("ubiquitous") && kept.chars().count() >= 999);
    }

    #[test]
    fn an_edit_says_what_is_emptied_and_leaves_out_what_it_does_not_know() {
        let fields = changes(&json!({"translation": "", "known": true, "ipa": "[wɜːd]",
            "definition": null, "part_of_speech": 7, "deleted_at": "now", "id": "x", "source": "?"}));
        assert_eq!(
            Value::Object(fields),
            json!({"translation": null, "target_lang": null, "known": true, "ipa": "wɜːd",
                "ipa_made": true, "definition": null})
        );
        assert!(changes(&json!("text")).is_empty());
    }

    #[test]
    fn made_sounds_never_replace_better_ones() {
        let mut word = Word::from_server(&object(json!({
            "id": "a", "term": "word", "source_lang": "en", "ipa": "wɜːd", "ipa_made": false})))
        .unwrap();
        word.apply(&object(json!({"ipa": "wˈɜːd", "ipa_made": true})));
        assert_eq!((word.ipa.as_deref(), word.ipa_made), (Some("wɜːd"), false));
        // Better ones replace made ones and one another, and an empty field takes any.
        word.apply(&object(json!({"ipa": "wɝd"})));
        assert_eq!((word.ipa.as_deref(), word.ipa_made), (Some("wɝd"), false));
        word.apply(&object(json!({"ipa": null})));
        word.apply(&object(json!({"ipa": "wˈɜːd", "ipa_made": true})));
        assert_eq!((word.ipa.as_deref(), word.ipa_made), (Some("wˈɜːd"), true));
        word.apply(&object(json!({"ipa": "wɜːd", "ipa_made": false})));
        assert_eq!((word.ipa.as_deref(), word.ipa_made), (Some("wɜːd"), false));
    }

    #[test]
    fn a_whole_word_carries_everything_there_is() {
        let sent = object(json!({"id": "a", "term": "word", "translation": "слово",
            "source_lang": "en", "target_lang": "uk", "ipa": "wɜːd", "ipa_made": true,
            "part_of_speech": "noun", "definition": "a unit of language",
            "context_sentence": "A word is enough.", "source_app": "commissariat",
            "source_title": "Page", "source_url": "https://news.example/", "known": true,
            "created_at": "2026-12-25T22:10:00Z", "updated_at": "2026-12-25T22:11:00.5Z",
            "deleted_at": null, "times_met": 3, "something_new": {"a": 1}}));
        let word = Word::from_server(&sent).unwrap();
        assert_eq!(iso(word.updated_at), "2026-12-25T22:11:00.500Z");
        let mut again = word.whole();
        again.insert("id".into(), "a".into());
        again.insert("updated_at".into(), iso(word.updated_at).into());
        assert_eq!(Word::from_server(&again).unwrap(), word);
        assert!(!again.contains_key("deleted_at"));
        for broken in [
            json!({"term": "word"}),
            json!({"id": "", "term": "word"}),
            json!({"id": "a", "term": ""}),
            json!({"id": 5, "term": "word"}),
        ] {
            assert!(Word::from_server(&object(broken)).is_none());
        }
    }
}
