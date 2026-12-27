//! Languages and voices: which language a word is in, and which installed voice speaks it.
use super::{English, ipa};
use serde_json::Value;
use std::{
    cmp::Reverse,
    collections::HashSet,
    io::Read,
    path::{Path, PathBuf},
};
use unicode_normalization::UnicodeNormalization;

/// How deep voices may lie below their folder: `en/en_GB/alba/medium/` in the official collection.
const MAX_DEPTH: usize = 5;
/// Ends the search in a folder that is not a collection of voices, such as a home directory.
const MAX_ENTRIES: usize = 20_000;
/// The largest description of a voice that is read. Real ones have a few kilobytes.
const MAX_DESCRIPTION: u64 = 1024 * 1024;

/// A language as the voices name it: lower case, with a hyphen, and one name for a language that
/// has several (`no` and `nb`, `zh` and `cmn`). Empty for `auto` and for no language.
pub fn tag(language: &str) -> String {
    let language = language.trim().to_lowercase().replace('_', "-");
    if matches!(language.as_str(), "" | "auto") {
        return String::new();
    }
    let (base, region) = language.split_once('-').unwrap_or((&language, ""));
    let normal = crate::language::normalize(base);
    let base = match normal.as_str() {
        "no" | "nn" => "nb",
        "iw" => "he",
        "zh" if matches!(region, "hk" | "mo") => "yue",
        "zh" => "cmn",
        base => base,
    };
    // The regions and scripts of Chinese are read by the same voice.
    if region.is_empty() || matches!(base, "cmn" | "yue") {
        base.to_owned()
    } else {
        format!("{base}-{region}")
    }
}

/// The part of a tag before the region.
pub fn base(tag: &str) -> &str {
    tag.split('-').next().unwrap_or(tag)
}

/// The language to speak `text` in, as a [`tag`]; English without a region gets the chosen
/// accent. `named` counts unless the text has not one letter of its script, such as an English
/// word while the source language is set to Ukrainian. Then, and for `auto`, the text decides
/// among `own`, the person's languages, likeliest first.
pub fn language_of(text: &str, named: &str, own: &[&str], english: English) -> String {
    let named = tag(named);
    let language = if !named.is_empty() && ipa::is_written_like(&named, text) {
        named
    } else {
        guess(text, own)
    };
    match (language.as_str(), english) {
        ("en", English::British) => "en-gb".into(),
        ("en", English::American) => "en-us".into(),
        _ => language,
    }
}

/// The letters each alphabet has besides a–z, or besides the Cyrillic letters all of them share.
/// When several alphabets fit a word, the first one wins.
const LETTERS: [(&str, &str); 29] = [
    ("de", "äöüß"),
    ("fr", "àâæçèéêëîïôœùûüÿ"),
    ("es", "áéíñóúü"),
    ("pt", "àáâãçéêíóôõú"),
    ("it", "àèéìíòóù"),
    ("pl", "ąćęłńóśźż"),
    ("cs", "áčďéěíňóřšťúůýž"),
    ("tr", "âçğıîöşüû"),
    ("sv", "åäéö"),
    ("da", "åæéø"),
    ("hu", "áéíóöőúüű"),
    ("ro", "âăîșşțţ"),
    ("fi", "åäö"),
    ("sk", "áäčďéíĺľňóôŕšťúýž"),
    ("hr", "ćčđšž"),
    ("lt", "ąčęėįšųūž"),
    ("lv", "āčēģīķļņšūž"),
    ("et", "äõöšüž"),
    ("nl", "éèëïóöü"),
    ("ca", "àçèéíïòóúü"),
    ("eo", "ĉĝĥĵŝŭ"),
    ("is", "áæðéíóöúýþ"),
    ("uk", "ґєії"),
    ("ru", "ёъыэ"),
    ("be", "ёіўыэ"),
    ("bg", "ъ"),
    ("sr", "ђјљњћџ"),
    ("mk", "ѓѕјќљњџ"),
    ("kk", "әғіқңөұүһёъыэ"),
];

/// The language of a text nobody has named yet. One word is too short for statistics: whatlang
/// takes "water" for Danish as soon as Danish is allowed. So a short text in plain Latin letters
/// is English, and other letters name the language, first among the person's own.
fn guess(text: &str, own: &[&str]) -> String {
    let text: String = text.nfc().collect();
    if text.split_whitespace().count() <= 3 {
        let letters: Vec<char> = text
            .to_lowercase()
            .chars()
            .filter(|c| c.is_alphabetic())
            .collect();
        if letters.iter().all(char::is_ascii) {
            return "en".into();
        }
        let special: Vec<char> = letters
            .into_iter()
            .filter(|c| !c.is_ascii())
            .filter(|c| !matches!(c, 'а'..='я') || matches!(c, 'ъ' | 'ы' | 'э'))
            .collect();
        let fits = |language: &str| {
            !special.is_empty()
                && LETTERS.iter().any(|(known, alphabet)| {
                    *known == base(language) && special.iter().all(|c| alphabet.contains(*c))
                })
        };
        let mine = own.iter().map(|language| tag(language)).find(|l| fits(l));
        let other = || {
            LETTERS
                .iter()
                .map(|(l, _)| (*l).to_owned())
                .find(|l| fits(l))
        };
        if let Some(language) = mine.or_else(other) {
            return language;
        }
    }
    crate::language::detect_among(&text, own).map_or_else(|| "en".into(), |found| tag(&found))
}

/// The voice of espeak-ng for `language` among those it has.
pub fn espeak_voice(voices: &[String], language: &str) -> Option<String> {
    let base = base(language);
    let mut wanted = vec![language.to_owned()];
    match language {
        "en-ca" => wanted.extend(["en-us".into(), "en-gb".into()]),
        "en-us" => wanted.push("en-gb".into()),
        // Its other voices are accents of regions.
        _ if base == "en" => wanted.extend(["en-gb".into(), "en-us".into()]),
        "es" | "es-es" => (),
        _ if base == "es" => wanted.push("es-419".into()),
        _ => (),
    }
    wanted.extend([base.to_owned(), format!("{base}-{base}")]);
    let region = format!("{base}-");
    wanted
        .into_iter()
        .find(|voice| voices.contains(voice))
        .or_else(|| {
            voices
                .iter()
                .find(|voice| voice.starts_with(&region))
                .cloned()
        })
}

/// The languages in the table that `espeak-ng --voices` prints.
pub fn parse_espeak_voices(table: &str) -> Vec<String> {
    table
        .lines()
        .skip(1)
        .filter_map(|line| line.split_whitespace().nth(1))
        .map(str::to_lowercase)
        .collect()
}

/// A voice for Piper: a model, and its description beside it.
#[derive(Clone, Debug, PartialEq)]
pub struct PiperVoice {
    /// The file name without its ending: `en_GB-alba-medium`.
    pub name: String,
    pub language: String,
    pub model: PathBuf,
    /// How long it holds each sound, as its maker chose it. A larger one is slower.
    pub length_scale: f64,
    quality: usize,
}

impl PiperVoice {
    pub fn quality_name(&self) -> &'static str {
        match self.quality {
            0 => "x_low",
            1 => "low",
            2 => "medium",
            _ => "high",
        }
    }

    /// A clean human-readable speaker name derived from the voice filename (e.g. `en_US-lessac-high`
    /// -> `Lessac`, `en_GB-northern_english_male-medium` -> `Northern English Male`).
    pub fn speaker_label(&self) -> String {
        let parts: Vec<&str> = self.name.split('-').collect();
        let raw = if parts.len() >= 3
            && parts[0].contains('_')
            && parts[0].len() <= 7
            && matches!(
                parts[parts.len() - 1]
                    .to_ascii_lowercase()
                    .replace('-', "_")
                    .as_str(),
                "x_low" | "low" | "medium" | "high"
            ) {
            parts[1..parts.len() - 1].join(" ")
        } else if parts.len() >= 2 && parts[0].contains('_') && parts[0].len() <= 7 {
            parts[1..].join(" ")
        } else {
            self.name.clone()
        };
        raw.split(['_', '-', ' '])
            .filter(|word| !word.is_empty())
            .map(|word| {
                let mut chars = word.chars();
                match chars.next() {
                    Some(first) => first.to_uppercase().collect::<String>() + chars.as_str(),
                    None => String::new(),
                }
            })
            .collect::<Vec<_>>()
            .join(" ")
    }
}

/// The best voice for `language`: from its region, or a preferred fallback accent, or from the
/// country the language is named after, or bare language, or any other; then the one that sounds
/// best.
pub fn piper_voice<'a>(voices: &'a [PiperVoice], language: &str) -> Option<&'a PiperVoice> {
    let base = base(language);
    let home = format!("{base}-{base}");
    let preferred = match language {
        "en-ca" => Some("en-us"),
        "en-us" => Some("en-gb"),
        _ if base == "en" => Some("en-gb"),
        "es" | "es-es" => None,
        _ if base == "es" => Some("es-419"),
        _ => None,
    };
    voices
        .iter()
        .filter(|voice| self::base(&voice.language) == base)
        .min_by_key(|voice| {
            let distance = [Some(language), preferred, Some(home.as_str()), Some(base)]
                .into_iter()
                .flatten()
                .position(|wanted| voice.language == wanted)
                .unwrap_or(4);
            (distance, Reverse(voice.quality), &voice.name)
        })
}

fn data_dir() -> PathBuf {
    let home = PathBuf::from(std::env::var_os("HOME").unwrap_or_default());
    std::env::var_os("XDG_DATA_HOME")
        .map(PathBuf::from)
        .filter(|path| path.is_absolute())
        .unwrap_or_else(|| {
            if cfg!(target_os = "macos") {
                home.join("Library/Application Support")
            } else {
                home.join(".local/share")
            }
        })
}

/// Default folder where downloaded Piper neural voices are stored (`~/.local/share/piper/voices`).
pub fn default_download_dir() -> PathBuf {
    data_dir().join("piper/voices")
}

/// Where Piper's voices usually are.
pub fn usual_folders() -> Vec<PathBuf> {
    let data = data_dir();
    let mut folders: Vec<PathBuf> = ["piper/voices", "piper-voices", "piper", "piper-tts"]
        .iter()
        .map(|name| data.join(name))
        .collect();
    folders.extend(
        [
            "/usr/local/share/piper-voices",
            "/usr/share/piper-voices",
            "/usr/share/piper-tts",
        ]
        .map(PathBuf::from),
    );
    folders
}

/// Every voice in `folders`, deduplicated by canonical path and sorted by name. Voices may lie a
/// few folders deep.
pub fn piper_voices(folders: &[PathBuf]) -> Vec<PiperVoice> {
    let mut voices = Vec::new();
    let mut seen = HashSet::new();
    let mut waiting: Vec<(PathBuf, usize)> =
        folders.iter().map(|folder| (folder.clone(), 0)).collect();
    let mut entries = 0;
    while let Some((folder, depth)) = waiting.pop() {
        let Ok(files) = std::fs::read_dir(&folder) else {
            continue;
        };
        for path in files.flatten().map(|file| file.path()) {
            entries += 1;
            if entries > MAX_ENTRIES {
                break;
            }
            if path.extension().is_some_and(|ending| ending == "onnx") {
                let key = std::fs::canonicalize(&path).unwrap_or_else(|_| path.clone());
                if seen.insert(key) {
                    voices.extend(read_piper_voice(&path));
                }
            } else if depth < MAX_DEPTH && path.is_dir() {
                waiting.push((path, depth + 1));
            }
        }
    }
    voices.sort_by(|a, b| (&a.name, &a.model).cmp(&(&b.name, &b.model)));
    voices
}

/// Reads the description of a voice. Without one Piper cannot use the model.
fn read_piper_voice(model: &Path) -> Option<PiperVoice> {
    let name = model.file_name()?.to_str()?.strip_suffix(".onnx")?;
    let mut description = String::new();
    std::fs::File::open(model.with_file_name(format!("{name}.onnx.json")))
        .ok()?
        .take(MAX_DESCRIPTION)
        .read_to_string(&mut description)
        .ok()?;
    let description: Value = serde_json::from_str(&description).ok()?;
    // `en_GB-alba-medium`; a voice somebody trained may be called anything.
    let mut parts = name.split('-');
    let named = parts
        .next()
        .filter(|code| code.contains('_') && code.len() <= 7);
    fn nonempty(value: Option<&str>) -> Option<&str> {
        value.filter(|text| !text.trim().is_empty())
    }
    let language = nonempty(description["language"]["code"].as_str())
        .or(named)
        .or_else(|| nonempty(description["espeak"]["voice"].as_str()))
        .map(tag)?;
    let quality_rank = |quality: &str| {
        let normal = quality.trim().to_ascii_lowercase().replace('-', "_");
        ["x_low", "low", "medium", "high"]
            .iter()
            .position(|known| *known == normal)
    };
    let quality = description["audio"]["quality"]
        .as_str()
        .and_then(quality_rank)
        .or_else(|| parts.next_back().and_then(quality_rank))
        .unwrap_or(1);
    let length_scale = description["inference"]["length_scale"]
        .as_f64()
        .filter(|scale| (0.2..=5.0).contains(scale))
        .unwrap_or(1.0);
    (!language.is_empty()).then(|| PiperVoice {
        name: name.to_owned(),
        language,
        model: model.to_owned(),
        length_scale,
        quality,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn languages_have_one_name() {
        for (language, expected) in [
            ("en", "en"),
            ("EN_us", "en-us"),
            ("eng", "en"),
            ("English", "en"),
            ("pt-BR", "pt-br"),
            ("no", "nb"),
            ("nn-NO", "nb-no"),
            ("iw", "he"),
            ("zh", "cmn"),
            ("zh-Hans", "cmn"),
            ("zh_TW", "cmn"),
            ("zh-HK", "yue"),
            ("auto", ""),
            ("", ""),
        ] {
            assert_eq!(tag(language), expected, "{language}");
        }
    }

    #[test]
    fn a_word_without_a_language_is_english_unless_its_letters_say_otherwise() {
        let own = ["uk", "en", "de", "auto"];
        for (text, expected) in [
            ("ubiquitous", "en-gb"),
            // Real words of several languages; whatlang would guess.
            ("water", "en-gb"),
            ("Haus", "en-gb"),
            ("take off", "en-gb"),
            ("don't", "en-gb"),
            ("2026", "en-gb"),
            ("Straße", "de"),
            ("schön", "de"),
            // The same letter written as two characters.
            ("scho\u{308}n", "de"),
            ("szczęście", "pl"),
            ("niño", "es"),
            ("coração", "pt"),
            ("příliš", "cs"),
            ("değil", "tr"),
            ("oiseau élégant", "fr"),
            ("дякую, їжак", "uk"),
            ("вітер", "uk"),
            ("объявление", "ru"),
            ("ўсё", "be"),
            ("ευχαριστώ", "el"),
            ("ありがとう", "ja"),
            ("안녕하세요", "ko"),
            ("你好", "cmn"),
            ("שלום", "he"),
        ] {
            for named in ["", "auto"] {
                assert_eq!(
                    language_of(text, named, &own, English::British),
                    expected,
                    "{text}"
                );
            }
        }
        // The person's own languages come first: ö is Swedish for this one.
        assert_eq!(
            language_of("höst", "auto", &["sv", "en"], English::British),
            "sv"
        );
        // A sentence is long enough to be recognised.
        let german = "Das ist ein ganz gewöhnlicher deutscher Satz über das Wetter von heute.";
        assert_eq!(language_of(german, "auto", &["uk"], English::British), "de");
    }

    #[test]
    fn a_named_language_counts_unless_the_text_is_in_another_script() {
        let of = |text, named, english| language_of(text, named, &["uk", "en"], english);
        assert_eq!(of("Haus", "de", English::British), "de");
        assert_eq!(of("water", "en", English::British), "en-gb");
        assert_eq!(of("water", "en", English::American), "en-us");
        // A region decides for itself.
        assert_eq!(of("water", "en-US", English::British), "en-us");
        assert_eq!(of("water", "en_GB", English::American), "en-gb");
        assert_eq!(of("coração", "pt-BR", English::British), "pt-br");
        // An English word while the source is set to Ukrainian.
        assert_eq!(of("water", "uk", English::American), "en-us");
        assert_eq!(of("日本", "ja", English::British), "ja");
    }

    #[test]
    fn espeak_voices_are_found_by_language_and_region() {
        let table = "\
Pty Language       Age/Gender VoiceName          File                 Other Languages
 5  cmn             --/M      Chinese_(Mandarin,_latin_as_English) sit/cmn (zh-cmn 5)(zh 5)
 5  de              --/M      German             gmw/de
 5  en-029          --/M      English_(Caribbean) gmw/en-029          (en 10)
 2  en-gb           --/M      English_(Great_Britain) gmw/en          (en 2)
 2  en-us           --/M      English_(America)  gmw/en-US            (en 3)
 5  es              --/M      Spanish_(Spain)    roa/es
 5  es-419          --/M      Spanish_(Latin_America) roa/es-419      (es-mx 6)
 5  fr-be           --/M      French_(Belgium)   roa/fr-BE            (fr 8)
 5  fr-fr           --/M      French_(France)    roa/fr               (fr 5)
 5  pt              --/M      Portuguese_(Portugal) roa/pt            (pt-pt 5)
 5  pt-br           --/M      Portuguese_(Brazil) roa/pt-BR           (pt 6)
 5  vi-vn-x-south   --/M      Vietnamese_(Southern) aav/vi-VN-x-south
";
        let voices = parse_espeak_voices(table);
        assert_eq!(voices.len(), 12);
        for (language, expected) in [
            ("en-gb", Some("en-gb")),
            ("en-us", Some("en-us")),
            ("en-ca", Some("en-us")),
            ("en-au", Some("en-gb")),
            ("fr", Some("fr-fr")),
            ("fr-ca", Some("fr-fr")),
            ("es-mx", Some("es-419")),
            ("es-es", Some("es")),
            ("pt-br", Some("pt-br")),
            ("pt-pt", Some("pt")),
            ("de-at", Some("de")),
            ("cmn", Some("cmn")),
            ("vi", Some("vi-vn-x-south")),
            ("tlh", None),
            ("uk", None),
        ] {
            assert_eq!(
                espeak_voice(&voices, language).as_deref(),
                expected,
                "{language}"
            );
        }
    }

    fn write_voice(folder: &Path, name: &str, description: Option<Value>) {
        std::fs::create_dir_all(folder).unwrap();
        std::fs::write(folder.join(format!("{name}.onnx")), b"model").unwrap();
        if let Some(description) = description {
            std::fs::write(
                folder.join(format!("{name}.onnx.json")),
                description.to_string(),
            )
            .unwrap();
        }
    }

    #[test]
    fn piper_voices_are_read_from_their_folders() {
        use serde_json::json;
        let root = tempfile::tempdir().unwrap();
        let folder = root.path();
        let described = |code: &str, quality: &str| {
            Some(json!({"audio": {"quality": quality}, "language": {"code": code}}))
        };
        // Sorted into folders as the official collection is.
        write_voice(
            &folder.join("en/en_GB/alba/medium"),
            "en_GB-alba-medium",
            described("en_GB", "medium"),
        );
        write_voice(folder, "en_GB-cori-high", described("en_GB", "high"));
        write_voice(folder, "en_US-amy-low", described("en_US", "low"));
        // Older descriptions name no language; the file name does.
        write_voice(
            folder,
            "de_DE-thorsten-medium",
            Some(json!({"espeak": {"voice": "de"}})),
        );
        // Somebody's own voice, named freely, that takes its time.
        write_voice(
            folder,
            "grandfather",
            Some(json!({"espeak": {"voice": "uk"}, "inference": {"length_scale": 1.25}})),
        );
        write_voice(folder, "pt_BR-faber-medium", described("pt_BR", "medium"));
        write_voice(folder, "pt_PT-tugão-medium", described("pt_PT", "medium"));
        // Not usable: no description, a broken one, a language nobody named.
        write_voice(folder, "fr_FR-siwis-low", None);
        write_voice(folder, "nameless", Some(json!({})));
        std::fs::write(folder.join("it_IT-paola-medium.onnx"), b"model").unwrap();
        std::fs::write(folder.join("it_IT-paola-medium.onnx.json"), b"{").unwrap();

        let voices = piper_voices(&[folder.to_owned(), folder.join("missing")]);
        let best = |language: &str| piper_voice(&voices, language).map(|voice| &*voice.name);
        assert_eq!(voices.len(), 7);
        assert_eq!(best("en-gb"), Some("en_GB-cori-high"));
        assert_eq!(best("en-us"), Some("en_US-amy-low"));
        assert_eq!(best("de"), Some("de_DE-thorsten-medium"));
        assert_eq!(best("uk"), Some("grandfather"));
        assert_eq!(best("pt"), Some("pt_PT-tugão-medium"));
        assert_eq!(best("pt-br"), Some("pt_BR-faber-medium"));
        assert_eq!(best("fr"), None);
        let scale = |language: &str| piper_voice(&voices, language).unwrap().length_scale;
        assert_eq!((scale("uk"), scale("de")), (1.25, 1.0));
        // Without a voice from the region another one of the language speaks.
        assert_eq!(best("en-au"), Some("en_GB-cori-high"));
        assert_eq!(best("en-ca"), Some("en_US-amy-low"));
    }

    #[test]
    fn espeak_prefers_standard_english_over_unusual_variants() {
        let table = "\
Pty Language       Age/Gender VoiceName          File                 Other Languages
 5  en-029          --/M      English_(Caribbean) gmw/en-029          (en 10)
 2  en-us           --/M      English_(America)  gmw/en-US            (en 3)
";
        let voices = parse_espeak_voices(table);
        assert_eq!(espeak_voice(&voices, "en-gb").as_deref(), Some("en-us"));
        assert_eq!(espeak_voice(&voices, "en-au").as_deref(), Some("en-us"));
    }

    #[test]
    fn piper_reads_mixed_case_quality_empty_language_and_ranks_accents() {
        use serde_json::json;
        let root = tempfile::tempdir().unwrap();
        let folder = root.path();
        // Empty JSON language falls back to filename; mixed-case/hyphen quality normalizes cleanly.
        write_voice(
            folder,
            "en_GB-alba-x_low",
            Some(json!({"audio": {"quality": "x-low"}, "language": {"code": "  "}})),
        );
        write_voice(
            folder,
            "en_GB-cori-high",
            Some(json!({"audio": {"quality": "HIGH"}, "language": {"code": "en_GB"}})),
        );
        // Missing/blank JSON quality falls back to the filename suffix ("high" > "low").
        write_voice(
            folder,
            "en_US-libritts-high",
            Some(json!({"audio": {"quality": ""}, "language": {"code": "en_US"}})),
        );
        write_voice(
            folder,
            "en_US-amy-low",
            Some(json!({"audio": {"quality": "low"}, "language": {"code": "en_US"}})),
        );
        write_voice(
            folder,
            "es_MX-claude-high",
            Some(json!({"audio": {"quality": "high"}, "language": {"code": "es_MX"}})),
        );
        write_voice(
            folder,
            "es_419-latin-medium",
            Some(json!({"audio": {"quality": "medium"}, "language": {"code": "es_419"}})),
        );

        let voices = piper_voices(&[folder.to_owned()]);
        let best = |language: &str| piper_voice(&voices, language).map(|voice| &*voice.name);
        assert_eq!(best("en-gb"), Some("en_GB-cori-high"));
        assert_eq!(best("en-us"), Some("en_US-libritts-high"));
        assert_eq!(best("en-ca"), Some("en_US-libritts-high"));
        assert_eq!(best("en-au"), Some("en_GB-cori-high"));
        assert_eq!(best("es-ar"), Some("es_419-latin-medium"));
        assert_eq!(best("es-mx"), Some("es_MX-claude-high"));
        let xlow = voices
            .iter()
            .find(|v| v.name == "en_GB-alba-x_low")
            .unwrap();
        assert_eq!(xlow.language, "en-gb");
        assert_eq!(xlow.quality, 0);
        assert_eq!(xlow.quality_name(), "x_low");
        assert_eq!(xlow.speaker_label(), "Alba");
    }

    #[test]
    fn piper_voices_deduplicates_nested_folders_and_formats_speaker_labels() {
        use serde_json::json;
        let root = tempfile::tempdir().unwrap();
        let parent = root.path().join("piper");
        let child = parent.join("voices");
        write_voice(
            &child,
            "en_US-lessac-high",
            Some(json!({"audio": {"quality": "high"}, "language": {"code": "en_US"}})),
        );
        write_voice(
            &child,
            "en_GB-northern_english_male-medium",
            Some(json!({"audio": {"quality": "medium"}, "language": {"code": "en_GB"}})),
        );
        // Searching both child and parent must list each voice once.
        let voices = piper_voices(&[child, parent]);
        assert_eq!(voices.len(), 2);
        let us = voices
            .iter()
            .find(|v| v.name == "en_US-lessac-high")
            .unwrap();
        assert_eq!(us.speaker_label(), "Lessac");
        assert_eq!(us.quality_name(), "high");
        let gb = voices
            .iter()
            .find(|v| v.name == "en_GB-northern_english_male-medium")
            .unwrap();
        assert_eq!(gb.speaker_label(), "Northern English Male");
        assert_eq!(gb.quality_name(), "medium");
    }
}
