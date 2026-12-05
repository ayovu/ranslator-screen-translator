//! Dictionary entries for single words and short phrases: alternative translations grouped by
//! part of speech, reverse translations, definitions with examples and a transliteration, like
//! the word cards of Google Translate, DeepL or Crow Translate.
//!
//! The data comes from the keyless Google Translate endpoint (`client=gtx`) with `dt=bd`
//! (dictionary), `dt=md` (definitions), `dt=ex` (examples) and `dt=rm` (transliteration).
//!
//! Privacy: a word is looked up only when it has already gone to Google for the translation
//! (the Google provider, or Automatic mode using online engines), or when the person turned on
//! `dictionary.online_lookup`. With a local engine (Ollama, a local command) or another chosen
//! service, nothing is sent to Google by default.
//!
//! Native message: `dictionary_entry {request_id, word, source, target, groups: [{pos, terms:
//! [{word, reverse, score, article?}]}], definitions: [{pos, text, example}], transliteration}`,
//! sent after the `translation` it belongs to. Lookups that find nothing send nothing.
use crate::{
    config::Config,
    language,
    process::Cancellation,
    provider::{Translation, google, http},
};
use anyhow::Result;
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{collections::VecDeque, sync::Mutex, time::Duration};

/// Inputs longer than this are sentences, not dictionary words.
pub const MAX_CHARS: usize = 40;
pub const MAX_WORDS: usize = 3;
/// Scripts written without spaces count characters instead of words.
const MAX_CJK_CHARS: usize = 12;
const MAX_GROUPS: usize = 6;
const MAX_TERMS: usize = 10;
const MAX_REVERSE: usize = 4;
const MAX_DEFINITIONS_PER_POS: usize = 2;
const MAX_DEFINITIONS: usize = 4;
const TIMEOUT_SECONDS: u64 = 8;
const CACHE_ENTRIES: usize = 64;
const NAME: &str = "Google Translate";

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    /// Shows the dictionary card for single words and short phrases.
    pub enabled: bool,
    /// Also looks words up on Google when the translation came from a local engine or another
    /// service. Off by default: the word would otherwise never leave the computer.
    pub online_lookup: bool,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            online_lookup: false,
        }
    }
}

#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct Term {
    pub word: String,
    /// Source-language words this term translates back to.
    pub reverse: Vec<String>,
    /// Relative frequency reported by the service, from 0 to 1.
    pub score: f64,
    /// Grammatical article for languages that have one, such as `die` for German nouns.
    #[serde(skip_serializing_if = "String::is_empty")]
    pub article: String,
}
#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct Group {
    /// Part of speech in English (`noun`, `verb`…); the interface translates it.
    pub pos: String,
    pub terms: Vec<Term>,
}
#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct Definition {
    pub pos: String,
    /// In the source language.
    pub text: String,
    pub example: String,
}
#[derive(Clone, Debug, Default, PartialEq, Serialize)]
pub struct Entry {
    pub word: String,
    pub source: String,
    pub target: String,
    pub groups: Vec<Group>,
    pub definitions: Vec<Definition>,
    /// Latin transliteration of a word written in another script, such as `kniga` for `книга`.
    pub transliteration: String,
}

/// The word to look up when `text` is a single word or short phrase, without surrounding
/// punctuation; `None` for sentences, multi-line text and text without letters.
pub fn word(text: &str) -> Option<String> {
    let word = text
        .trim()
        .trim_matches(|c: char| c.is_whitespace() || ".,;:!?¡¿\"'«»“”„‘’()[]{}…".contains(c));
    let chars = word.chars().count();
    if word.is_empty()
        || word.contains(['\n', '\r', '\t'])
        || chars > MAX_CHARS
        || word.split_whitespace().count() > MAX_WORDS
        || !word.chars().any(char::is_alphabetic)
        || (word.chars().any(unspaced_script) && chars > MAX_CJK_CHARS)
    {
        return None;
    }
    Some(word.into())
}
fn unspaced_script(c: char) -> bool {
    matches!(c as u32,
        0x3040..=0x30ff // Hiragana, Katakana
        | 0x3400..=0x4dbf | 0x4e00..=0x9fff | 0xf900..=0xfaff // CJK ideographs
        | 0xac00..=0xd7af // Hangul syllables
        | 0x0e00..=0x0e7f // Thai
    )
}
/// Letters outside the Latin script, where a transliteration helps reading.
fn non_latin(text: &str) -> bool {
    text.chars().any(|c| {
        c.is_alphabetic()
            && !matches!(c as u32, 0..=0x024f | 0x1e00..=0x1eff | 0x2c60..=0x2c7f | 0xa720..=0xa7ff)
    })
}

/// Whether the word may be sent to Google. `config` is the configuration the translation used,
/// with Automatic mode resolved (`provider::resolve_auto`): `google` when Google Translate was
/// chosen or Automatic mode found no local model. `produced_by` is the provider that answered;
/// `google` also covers Automatic mode falling back from a local model to Google.
pub fn allowed(config: &Config, produced_by: &str) -> bool {
    let options = &config.dictionary;
    let already_sent = produced_by == "google" || config.provider == "google";
    options.enabled && (already_sent || options.online_lookup)
}

/// A lookup prepared on the translation worker after a successful translation.
pub struct Request {
    endpoint: String,
    request_id: String,
    word: String,
    source: String,
    target: String,
}
impl Request {
    /// `None` when the text is not a short word, the dictionary is off, or privacy settings
    /// do not allow sending the word to Google.
    pub fn new(
        config: &Config,
        text: &str,
        translation: &Translation,
        request_id: &str,
    ) -> Option<Self> {
        let word = word(text)?;
        if !allowed(config, &translation.provider)
            || translation.target.is_empty()
            || translation.source == translation.target
        {
            return None;
        }
        Some(Self {
            endpoint: endpoint(config).into(),
            request_id: request_id.into(),
            word,
            source: translation.source.clone(),
            target: translation.target.clone(),
        })
    }
    /// The `dictionary_entry` message, or `None` when the service has no entry, the request
    /// failed (the dictionary is supplementary, so failures stay silent) or was cancelled.
    pub fn run(&self, cancel: &Cancellation) -> Option<Value> {
        let entry = lookup_at(
            &self.endpoint,
            &self.word,
            &self.source,
            &self.target,
            cancel,
        )?;
        let mut value = serde_json::to_value(entry).ok()?;
        value["type"] = json!("dictionary_entry");
        value["request_id"] = json!(self.request_id);
        Some(value)
    }
}

fn endpoint(config: &Config) -> &str {
    config
        .service_endpoints
        .get("google")
        .map_or(google::DEFAULT_ENDPOINT, String::as_str)
}

/// Looks `word` up from `source` (`auto` when unknown) into `target`. This always contacts
/// Google unless the result is cached; callers check [`allowed`] first.
pub fn lookup(
    config: &Config,
    word: &str,
    source: &str,
    target: &str,
    cancel: &Cancellation,
) -> Option<Entry> {
    lookup_at(endpoint(config), word, source, target, cancel)
}

/// Recent lookups, including words without an entry, so repeated selections of the same word
/// neither wait nor send it again. Least recently used entries are dropped first.
static CACHE: Mutex<VecDeque<(String, Option<Entry>)>> = Mutex::new(VecDeque::new());

fn lookup_at(
    endpoint: &str,
    word: &str,
    source: &str,
    target: &str,
    cancel: &Cancellation,
) -> Option<Entry> {
    let key = serde_json::to_string(&json!([endpoint, word, source, target])).ok()?;
    {
        let mut cache = CACHE.lock().unwrap_or_else(|poison| poison.into_inner());
        if let Some(index) = cache.iter().position(|(entry, _)| *entry == key) {
            let hit = cache.remove(index)?;
            let result = hit.1.clone();
            cache.push_back(hit);
            return result;
        }
    }
    // Network failures are not cached: the next selection of the word tries again.
    let entry = fetch(endpoint, word, source, target, cancel).ok()?;
    let mut cache = CACHE.lock().unwrap_or_else(|poison| poison.into_inner());
    if cache.len() >= CACHE_ENTRIES {
        cache.pop_front();
    }
    cache.push_back((key, entry.clone()));
    entry
}

fn fetch(
    endpoint: &str,
    word: &str,
    source: &str,
    target: &str,
    cancel: &Cancellation,
) -> Result<Option<Entry>> {
    crate::provider::validate_endpoint(endpoint)?;
    let agent: ureq::Agent = ureq::Agent::config_builder()
        .timeout_global(Some(Duration::from_secs(TIMEOUT_SECONDS)))
        .max_redirects(0)
        .build()
        .into();
    let sl = if source.is_empty() || source == "auto" {
        "auto".into()
    } else {
        google::code(source)
    };
    let tl = google::code(target);
    let response = http::send(NAME, cancel, || {
        agent
            .post(endpoint)
            .query("client", "gtx")
            .query("sl", &sl)
            .query("tl", &tl)
            // English part-of-speech names are stable keys the interface translates.
            .query("hl", "en")
            .query("dt", "t")
            .query("dt", "bd")
            .query("dt", "md")
            .query("dt", "ex")
            .query("dt", "rm")
            .query("ie", "UTF-8")
            .query("oe", "UTF-8")
            .send_form([("q", word)])
    })?;
    let value = http::read_json(NAME, response)?;
    Ok(parse(&value, word, source, target))
}

fn text(value: &Value) -> Option<&str> {
    value
        .as_str()
        .map(str::trim)
        .filter(|text| !text.is_empty())
}
fn array(value: &Value) -> &[Value] {
    value.as_array().map_or(&[], Vec::as_slice)
}
/// Example sentences mark the word with `<b>`; the interface shows plain text.
fn plain(html: &str) -> String {
    let mut output = String::with_capacity(html.len());
    let mut rest = html;
    while let Some(start) = rest.find('<') {
        output.push_str(&rest[..start]);
        match rest[start..].find('>') {
            Some(end) => rest = &rest[start + end + 1..],
            None => {
                rest = &rest[start..];
                break;
            }
        }
    }
    output.push_str(rest);
    output
        .replace("&quot;", "\"")
        .replace("&#39;", "'")
        .replace("&lt;", "<")
        .replace("&gt;", ">")
        .replace("&amp;", "&")
        .split_whitespace()
        .collect::<Vec<_>>()
        .join(" ")
}

/// Reads a `dt=t,bd,md,ex,rm` response. The layout is undocumented nested arrays, so every
/// level is optional: `[0]` sentences plus a transliteration row `[null, null, target
/// translit, source translit]`, `[1]` dictionary groups `[pos, [terms], [[term, [reverse],
/// null, score, article?]]]`, `[2]` detected source, `[12]` definitions `[pos, [[gloss, id,
/// example?]]]` and `[13]` examples `[[[html, …, id]]]`. Returns `None` when the response has
/// neither dictionary groups nor definitions.
pub fn parse(value: &Value, word: &str, source: &str, target: &str) -> Option<Entry> {
    let mut groups: Vec<Group> = Vec::new();
    for group in array(&value[1]) {
        let pos = text(&group[0]).unwrap_or_default().to_lowercase();
        let mut terms: Vec<Term> = Vec::new();
        let detailed = array(&group[2]);
        if detailed.is_empty() {
            // Older answers list only the words.
            terms.extend(array(&group[1]).iter().filter_map(text).map(|word| Term {
                word: word.into(),
                ..Term::default()
            }));
        }
        for term in detailed {
            let Some(word) = text(&term[0]) else {
                continue;
            };
            let mut reverse: Vec<String> = Vec::new();
            for back in array(&term[1]).iter().filter_map(text) {
                if !reverse.iter().any(|known| known == back) && reverse.len() < MAX_REVERSE {
                    reverse.push(back.into());
                }
            }
            terms.push(Term {
                word: word.into(),
                reverse,
                score: term[3].as_f64().filter(|s| s.is_finite()).unwrap_or(0.0),
                article: text(&term[4]).unwrap_or_default().into(),
            });
        }
        let mut seen = std::collections::HashSet::new();
        terms.retain(|term| seen.insert(term.word.to_lowercase()));
        terms.truncate(MAX_TERMS);
        if terms.is_empty() {
            continue;
        }
        // The same part of speech can appear twice (for different base forms): merge them.
        if let Some(existing) = groups.iter_mut().find(|g| g.pos == pos) {
            for term in terms {
                if existing.terms.len() < MAX_TERMS
                    && !existing
                        .terms
                        .iter()
                        .any(|t| t.word.eq_ignore_ascii_case(&term.word))
                {
                    existing.terms.push(term);
                }
            }
        } else if groups.len() < MAX_GROUPS {
            groups.push(Group { pos, terms });
        }
    }

    let examples: Vec<(&str, String)> = array(&value[13])
        .iter()
        .flat_map(array)
        .filter_map(|example| {
            let id = text(&example[5])?;
            Some((id, plain(text(&example[0])?)))
        })
        .collect();
    let mut definitions = Vec::new();
    for group in array(&value[12]) {
        let pos = text(&group[0]).unwrap_or_default().to_lowercase();
        for gloss in array(&group[1]).iter().take(MAX_DEFINITIONS_PER_POS) {
            let Some(definition) = text(&gloss[0]) else {
                continue;
            };
            let example = text(&gloss[2]).map(plain).or_else(|| {
                let id = text(&gloss[1])?;
                examples
                    .iter()
                    .find(|(example, _)| *example == id)
                    .map(|(_, text)| text.clone())
            });
            definitions.push(Definition {
                pos: pos.clone(),
                text: plain(definition),
                example: example.unwrap_or_default(),
            });
        }
    }
    definitions.truncate(MAX_DEFINITIONS);

    if groups.is_empty() && definitions.is_empty() {
        return None;
    }
    // The transliteration row has no translated text in its first cell.
    let transliteration = array(&value[0])
        .iter()
        .filter(|row| row[0].is_null())
        .find_map(|row| text(&row[3]))
        .filter(|translit| non_latin(word) && !translit.eq_ignore_ascii_case(word))
        .unwrap_or_default();
    let detected = text(&value[2]).map(language::normalize);
    let source = match source {
        "" | "auto" => detected.unwrap_or_else(|| "auto".into()),
        known => known.into(),
    };
    Some(Entry {
        word: word.into(),
        source,
        target: target.into(),
        groups,
        definitions,
        transliteration: transliteration.into(),
    })
}
