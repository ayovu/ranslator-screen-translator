//! Transcriptions (IPA) as dictionaries write them, from what espeak-ng prints.
//!
//! This file uses nothing but the standard library, so that a server which transcribes words
//! with espeak-ng can take it over unchanged and write the same. [`from_espeak`] is the whole
//! way from the program's output to what a reader sees; [`stress_before_syllable`] is the part
//! that moves the stress marks.

/// How espeak-ng is started for [`from_espeak`]; `-v` and the voice follow. The text goes to its
/// standard input and must end with a newline: without one the last letter is lost
/// ("ubiquitous" becomes `jˈuːbɪkwˌɪtuː`). `--sep=z` writes [`BETWEEN_SOUNDS`].
pub const ARGUMENTS: [&str; 4] = ["-q", "--ipa", "--sep=z", "--stdin"];

/// The zero width non-joiner that `espeak-ng --sep=z` writes between two sounds. It tells the
/// one sound `tʃ` of "enchant" from the `t` and `ʃ` of "nutshell".
const BETWEEN_SOUNDS: char = '\u{200C}';
const STRESS: [char; 2] = ['ˈ', 'ˌ'];

/// Languages in which espeak-ng 1.52 stresses the wrong syllable too often, or gets the sounds
/// wrong. A learner would take the mistake for the truth, so there is no transcription for them,
/// and a voice that follows espeak-ng's rules is announced as uncertain (see [`is_uncertain`]).
///
/// Measured on common words, as the share with a wrong stress: Ukrainian 31 of 122 in one check
/// and 13 of 37 in another (`βˈoda` for "вода́", `rˈuka` for "рука́"), Bulgarian 11 of 26,
/// Belarusian 33 %, Slovene 26 %, Lithuanian more than half.
///
/// Latvian, Danish and Icelandic have wrong sounds. So has Korean, in 753 of 1500 words: its
/// consonants do not change beside each other ("입니다" is `imnida`, not `ipnidɐ`), and k is a `q`.
/// Norwegian has them in 303 of 1500: a last e is an `a` ("skole" would be "skola").
///
/// In the same checks Russian had no mistake in 27 and in 112 words, and English, German,
/// Spanish, Italian and Polish were good. Romanian (10 %) and Croatian (8 %) were good enough to
/// stay.
pub const UNCERTAIN: [&str; 12] = [
    "uk", "be", "bg", "sl", "lt", "lv", "da", "is", "ko", "no", "nb", "nn",
];

/// Where espeak-ng writes something else than the dictionaries of a language: the voices, by the
/// beginning of their name, what it writes, and what stands here instead; `_` is
/// [`BETWEEN_SOUNDS`]. Tried in this order. Listed is only what can be replaced in every word;
/// lists of about 1500 words were searched for exceptions.
const LETTERS: [(&str, &str, &str); 38] = [
    // "about", "wanted", "curious"; American "hurry" and "bird", where the r is heard.
    ("en", "ɐ", "ə"),
    ("en", "ᵻ", "ɪ"),
    ("en", "ɹ_ɹ", "_ɹ"),
    ("en-us", "ɜː_ɹ", "ɝː"),
    ("en-us", "ɜː", "ɝː"),
    // "Wasser", "Uhr", "rot", "Bahn", "heute".
    ("de", "ɜ", "ɐ"),
    ("de", "ɾ", "ʁ"),
    ("de", "r", "ʁ"),
    ("de", "ɑː", "aː"),
    ("de", "ɔø", "ɔʏ"),
    // "nuit".
    ("fr", "y_ˈi", "ɥ_ˈi"),
    ("fr", "y_i", "ɥ_i"),
    // "scuola", "università", "gnocchi".
    ("it", "ʊ_ˈɔ", "w_ˈɔ"),
    ("it", "ʊ", "u"),
    ("it", "ɪ", "i"),
    // "calle" in America.
    ("es", "j_j", "ʝ"),
    // "leite" and "casa" in Brazil.
    ("pt", "y", "i"),
    ("pt", "æ", "ɐ"),
    // "câine".
    ("ro", "yɪ", "ɨj"),
    // "voda", "вода".
    ("hr", "æ", "a"),
    ("bs", "æ", "a"),
    ("sr", "ɐ", "a"),
    // "rieka": Slovak stresses the first syllable, and "ie" is one.
    ("sk", "i__ˈ", "ˈi_"),
    // "gün", "alma", "sjö".
    ("tr", "ø", "y"),
    ("hu", "ɑ", "ɒ"),
    ("sv", "sx", "ɧ"),
    // ん is a nasal vowel before a vowel or s, but an m before p, b and m: "さんぽ".
    ("ja", "ũ_p", "m_p"),
    ("ja", "ũ_b", "m_b"),
    ("ja", "ũ_m", "m_m"),
    // "царь", "ключ", "язык", "семья", "платье", "друзья", "вода", "люблю", "стол".
    ("ru", "r_ɪ^", "rʲ"),
    ("ru", "u\"", "ʉ"),
    ("ru", "y", "ɨ"),
    ("ru", "j_ˈj", "ˈj"),
    ("ru", "j_j", "j"),
    ("ru", "ʑ", "zʲ"),
    ("ru", "ɑ", "a"),
    ("ru", "ɭʲ", "lʲ"),
    ("ru", "ɭ", "ɫ"),
];
/// Russian letters after which espeak-ng forgets the soft sign ("день", "соль", "голубь",
/// "кровь"), with the sounds they can have in its output.
const SOFTENED: [(&str, &str); 5] = [
    ("л", "ɭ"),
    ("н", "n"),
    ("бп", "bp"),
    ("вф", "vf"),
    ("м", "m"),
];

/// Whether espeak-ng's rules for the language of `voice`, with any region, are [`UNCERTAIN`].
/// This holds for the sound as well: espeak-ng makes it from the same rules, and so do Piper's
/// voices.
pub fn is_uncertain(voice: &str) -> bool {
    UNCERTAIN.contains(&language(voice))
}

/// Whether there are transcriptions for the language of `voice`. Not where espeak-ng is too often
/// wrong ([`UNCERTAIN`]), and not for Chinese, Vietnamese, Thai, Burmese and Shan, whose tones it
/// writes as digits.
pub fn transcribes(voice: &str) -> bool {
    let has_tones = matches!(
        language(voice),
        "cmn" | "zh" | "yue" | "hak" | "nan" | "vi" | "th" | "my" | "shn"
    );
    !has_tones && !is_uncertain(voice)
}

/// The transcription of `text` without slashes, from the `output` of espeak-ng (started with
/// [`ARGUMENTS`]) for the voice `voice`: stress marks at the beginning of the syllable, no marks
/// that only espeak-ng uses.
///
/// `None` when a reader could not rely on it:
/// * the language has no transcription here ([`transcribes`]);
/// * the script leaves the vowels out (Arabic and Hebrew without vowel signs), or espeak-ng
///   cannot know them: Japanese おう is one long vowel in most words and two in some verbs;
/// * the text has letters the voice does not read. It names them instead ("Chinese letter",
///   "Cyrillic ve") or changes to another voice in the middle;
/// * a character is left that is not IPA.
///
/// French and Japanese get no stress marks, as in their dictionaries.
pub fn from_espeak(voice: &str, text: &str, output: &str) -> Option<String> {
    let language = language(voice);
    if !transcribes(language) || !shows_vowels(language, text) || !reads_all(language, text) {
        return None;
    }
    let rules = Rules::of(language);
    let words: Vec<String> = repair(voice, text, output)?
        .split_whitespace()
        .map(|word| move_stress(word, rules))
        .collect();
    let mut ipa = words.join(" ").replace(BETWEEN_SOUNDS, "");
    if matches!(language, "fr" | "ja") {
        ipa = ipa.replace(STRESS, "");
    }
    let is_open = language == "ja" && ipa.contains("o\u{31E}ɯ");
    (!ipa.is_empty() && !is_open && ipa.chars().all(is_ipa)).then_some(ipa)
}

/// The sounds of the same output one by one, without stress marks: what two words are compared
/// by. Also for languages without a transcription, where they are not for a reader: the same
/// mistake in both words does not make them different.
pub fn sounds_of(voice: &str, text: &str, output: &str) -> Vec<String> {
    repair(voice, text, output)
        .unwrap_or_else(|| output.to_owned())
        .split_whitespace()
        .flat_map(|word| {
            let word = word.replace(STRESS, &BETWEEN_SOUNDS.to_string());
            sounds(&word, true)
                .iter()
                .map(|sound| sound.text.to_owned())
                .collect::<Vec<_>>()
        })
        .collect()
}

/// Moves the stress marks `ˈ` and `ˌ` from before the vowel, where espeak-ng writes them, to the
/// beginning of the syllable, where dictionaries write them: `juːbˈɪkwɪtəs` becomes
/// `juːˈbɪkwɪtəs`, `ɛkstɹˈɔːdɪnəɹi` becomes `ɛkˈstɹɔːdɪnəɹi`.
///
/// What it does: of the consonants between two vowels, the longest group that can begin a
/// syllable goes with the stressed vowel. At the beginning of a word that is all of them. The
/// groups are those of English, German and the Slavic languages. It understands the plain output
/// (`--ipa`), tie bars (`--tie`) and separated sounds (`--sep=z`); the last is the most exact,
/// because only there a `ts` of one sound (German "z") differs from a `t` and an `s`. In plain
/// output `tʃ`, `dʒ`, `tɕ` and `dʑ` count as one sound, `ts` and `dz` as two.
///
/// What it does not do: it changes, adds and removes no character but the place of the marks. It
/// knows neither the word nor the language, so the border inside a compound or after a prefix
/// stays unknown (`ʌnˈeɪbəl` would become `ʌˈneɪbəl`), and Spanish or Turkish, which divide
/// other groups, need the rules [`from_espeak`] adds. It does not judge whether the
/// transcription is right.
pub fn stress_before_syllable(ipa: &str) -> String {
    ipa.split(' ')
        .map(|word| move_stress(word, Rules::default()))
        .collect::<Vec<_>>()
        .join(" ")
}

/// What a language allows at the beginning of a syllable inside a word.
#[derive(Clone, Copy)]
struct Rules {
    /// One consonant at most: Turkish `ɪsˈtijɔr`.
    single: bool,
    /// A group can begin with s: English `əˈsliːp`, but Spanish `esˈtaɾ`.
    s_group: bool,
    /// The prefix "un-" keeps its n: `ʌnˈjuːʒuːəl`.
    un: bool,
}
impl Default for Rules {
    fn default() -> Self {
        Self {
            single: false,
            s_group: true,
            un: false,
        }
    }
}
impl Rules {
    fn of(language: &str) -> Self {
        Self {
            single: matches!(
                language,
                "ar" | "az" | "et" | "fa" | "fi" | "kk" | "ky" | "tk" | "tr" | "tt" | "ug" | "uz"
            ),
            s_group: !matches!(
                language,
                "an" | "ca" | "es" | "eu" | "gl" | "id" | "it" | "ms" | "pt"
            ),
            un: language == "en",
        }
    }
}

fn move_stress(word: &str, rules: Rules) -> String {
    let separated = word.contains(BETWEEN_SOUNDS);
    let mut moved = String::with_capacity(word.len());
    let mut rest = word;
    while let Some(at) = rest.find(STRESS) {
        let (before, after) = rest.split_at(at);
        let mark = after.chars().next().unwrap_or_default();
        let begins_word = moved.chars().all(|c| STRESS.contains(&c));
        let syllable = syllable_start(before, separated, begins_word, rules);
        moved.push_str(&before[..syllable]);
        moved.push(mark);
        moved.push_str(&before[syllable..]);
        rest = &after[mark.len_utf8()..];
    }
    moved.push_str(rest);
    moved
}

/// Where in `before`, the text between the last mark and the next, the stressed syllable begins.
fn syllable_start(before: &str, separated: bool, begins_word: bool, rules: Rules) -> usize {
    let sounds = sounds(before, separated);
    let Some(vowel) = sounds
        .iter()
        .rposition(|sound| kind(sound.text) == Kind::Vowel)
    else {
        return 0;
    };
    let consonants: Vec<&str> = sounds[vowel + 1..].iter().map(|sound| sound.text).collect();
    let mut taken = consonants.len().min(1);
    while taken < consonants.len() && !rules.single {
        let next = consonants.len() - taken;
        if !can_begin(consonants[next - 1], &consonants[next..], rules.s_group) {
            break;
        }
        taken += 1;
    }
    let is_prefix = begins_word && vowel == 0 && sounds[0].text == "ʌ";
    if rules.un && is_prefix && taken == consonants.len() && consonants.first() == Some(&"n") {
        taken -= 1;
    }
    sounds
        .get(sounds.len() - taken)
        .map_or(before.len(), |sound| sound.start)
}

/// Whether `first` can begin a syllable together with the `group` that follows it.
fn can_begin(first: &str, group: &[&str], s_group: bool) -> bool {
    use Kind::*;
    let (a, b) = (letter(first), letter(group[0]));
    let (first_kind, next_kind) = (kind(first), kind(group[0]));
    let is_s = first_kind == Fricative && matches!(a, 's' | 'ʃ');
    let is_lateral = |c: char| matches!(c, 'l' | 'ɫ' | 'ɭ' | 'ʎ' | 'ʟ');
    // A third sound: s before stɹ, spl and the like, or a glide after two others (plw).
    let longer = (is_s && next_kind == Plosive)
        || (matches!(first_kind, Plosive | Fricative)
            && next_kind == Liquid
            && group.get(1).is_some_and(|third| kind(third) == Glide));
    if group.len() > 1 && !longer {
        return false;
    }
    match next_kind {
        Glide => {
            matches!(first_kind, Plosive | Fricative | Affricate | Nasal | Liquid)
                && (b == 'j' || a != 'ɹ')
        }
        Liquid => match (first_kind, a) {
            (Plosive, _) => !(matches!(a, 't' | 'd' | 'ʈ' | 'ɖ') && is_lateral(b)),
            (_, 's') => s_group && is_lateral(b),
            (_, 'ʃ') => s_group || !is_lateral(b),
            (_, 'θ' | 'ð') => !is_lateral(b),
            (_, 'f' | 'v' | 'x' | 'ɣ' | 'χ' | 'β' | 'ɸ') => true,
            _ => false,
        },
        Nasal => s_group && is_s && matches!(b, 'm' | 'n' | 'ɲ'),
        Plosive => {
            s_group && is_s && (matches!(b, 'p' | 't') || a == 's' && matches!(b, 'k' | 'c'))
        }
        // German "Quelle", "schwer", "zwei".
        Fricative => {
            b == 'v'
                && (matches!((first_kind, a), (Plosive, 'k') | (Fricative, 'ʃ'))
                    || first_kind == Affricate && first.ends_with('s'))
        }
        // One letter in Ukrainian and Polish: "щ", "ść".
        Affricate => (a == 'ʃ' && group[0].ends_with('ʃ')) || (a == 'ɕ' && group[0].ends_with('ɕ')),
        Vowel | Other => false,
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Kind {
    Vowel,
    Plosive,
    Affricate,
    Fricative,
    Nasal,
    Liquid,
    Glide,
    Other,
}

/// One sound: a letter with its marks, or the letters that make one sound together.
struct Sound<'a> {
    text: &'a str,
    /// Where it begins in the word.
    start: usize,
}

/// Divides a part of a word without stress marks. `separated`: the word has separators, so
/// letters without one between them are one sound.
fn sounds(word: &str, separated: bool) -> Vec<Sound<'_>> {
    let mut starts = Vec::new();
    let mut joined = false;
    for (at, c) in word.char_indices() {
        if c == BETWEEN_SOUNDS {
            joined = false;
        } else if is_tie(c) {
            joined = true;
        } else if !is_mark(c) || starts.is_empty() {
            if !joined {
                starts.push(at);
            }
            joined = separated;
        }
    }
    let end = |index: usize| starts.get(index).copied().unwrap_or(word.len());
    let mut sounds: Vec<Sound> = Vec::with_capacity(starts.len());
    let mut index = 0;
    while index < starts.len() {
        let start = starts[index];
        let mut stop = end(index + 1);
        if !separated && is_affricate(&word[start..end(index + 2)], &word[end(index + 2)..]) {
            index += 1;
            stop = end(index + 1);
        }
        sounds.push(Sound {
            text: word[start..stop].trim_matches(BETWEEN_SOUNDS),
            start,
        });
        index += 1;
    }
    sounds
}

/// Whether two letters of plain output are one sound. The ʃ before p and t belongs to them
/// instead (German "entstehen"), and pf is one only right before the stressed vowel
/// ("empfehlen", but not "upfront").
fn is_affricate(pair: &str, after: &str) -> bool {
    match pair.trim_end_matches(is_mark) {
        "tʃ" | "dʒ" => !after.starts_with(['p', 't']),
        "tɕ" | "dʑ" | "tʂ" | "dʐ" | "ʈʂ" | "ɖʐ" => true,
        "pf" => after.is_empty(),
        _ => false,
    }
}

fn letter(sound: &str) -> char {
    sound.chars().next().unwrap_or_default()
}

fn kind(sound: &str) -> Kind {
    // l̩, n̩ and r̩ carry a syllable; i̯ and u̯ do not.
    if sound.contains(['\u{329}', '\u{30D}']) {
        return Kind::Vowel;
    }
    let letters = || sound.chars().filter(|c| !is_mark(*c) && !is_tie(*c));
    if letters().any(is_vowel) {
        return if sound.contains('\u{32F}') && letters().count() == 1 {
            Kind::Glide
        } else {
            Kind::Vowel
        };
    }
    let first = letter(sound);
    match first {
        'p' | 'b' | 't' | 'd' | 'ʈ' | 'ɖ' | 'c' | 'ɟ' | 'k' | 'ɡ' | 'g' | 'q' | 'ɢ' => {
            if letters().any(|c| "fsʃzʒɕʑʂʐ".contains(c)) {
                Kind::Affricate
            } else {
                Kind::Plosive
            }
        }
        'f' | 'v' | 'θ' | 'ð' | 's' | 'z' | 'ʃ' | 'ʒ' | 'ɕ' | 'ʑ' | 'ʂ' | 'ʐ' | 'ç' | 'ʝ' | 'x'
        | 'ɣ' | 'χ' | 'ɧ' | 'h' | 'ɦ' | 'ħ' | 'ʕ' | 'β' | 'ɸ' | 'ɬ' => Kind::Fricative,
        'm' | 'ɱ' | 'n' | 'ɲ' | 'ŋ' | 'ɳ' | 'ɴ' => Kind::Nasal,
        'l' | 'ɫ' | 'ɭ' | 'ʎ' | 'ʟ' | 'r' | 'ɹ' | 'ɾ' | 'ɻ' | 'ɽ' | 'ʀ' | 'ʁ' => {
            Kind::Liquid
        }
        'j' | 'w' | 'ɥ' | 'ʋ' | 'ɰ' => Kind::Glide,
        _ => Kind::Other,
    }
}

fn is_vowel(c: char) -> bool {
    "aæɐɑɒʌəɚɜɝɞɘeɛiɨɪᵻyʏøœɶoɔɤuɯʉʊᵿɵäãẽĩõũ".contains(c)
}
fn is_tie(c: char) -> bool {
    matches!(c, '\u{361}' | '\u{35C}' | '\u{200D}')
}
/// A sign that belongs to the letter before it.
fn is_mark(c: char) -> bool {
    (matches!(c, '\u{300}'..='\u{36F}' | '\u{1AB0}'..='\u{1AFF}' | '\u{1DC0}'..='\u{1DFF}')
        && !is_tie(c))
        || "ːˑʰʱʲʷˠˤⁿˡ˞ᵊᵝʼ".contains(c)
}
/// Whether a reader knows `c` from other transcriptions.
fn is_ipa(c: char) -> bool {
    c == ' '
        || STRESS.contains(&c)
        || is_mark(c)
        || matches!(c, 'ʔ' | '\u{361}' | '\u{35C}')
        || kind(c.encode_utf8(&mut [0; 4])) != Kind::Other
}

/// The output with the letters dictionaries use ([`LETTERS`]). `None` when it does not fit the
/// text.
fn repair(voice: &str, text: &str, output: &str) -> Option<String> {
    // Hyphens stand where a word was divided for the rules.
    let mut output = output.replace('-', "").replace('g', "ɡ");
    if language(voice) == "ru" {
        output = soften(text, &output)?;
    }
    let voice = voice.replace('_', "-").to_lowercase();
    let is_of = |name: &str| {
        voice
            .strip_prefix(name)
            .is_some_and(|rest| rest.is_empty() || rest.starts_with('-'))
    };
    let separated = |letters: &str| letters.replace('_', &BETWEEN_SOUNDS.to_string());
    for (_, written, meant) in LETTERS.iter().filter(|(name, ..)| is_of(name)) {
        output = output.replace(&separated(written), &separated(meant));
    }
    Some(output)
}

/// Gives a Russian consonant its soft sign back. The letters are counted in the text and in the
/// output, so that the third л is the third `ɭ`; `None` when there are not as many.
fn soften(text: &str, output: &str) -> Option<String> {
    let text: Vec<char> = text.to_lowercase().chars().collect();
    let mut output = output.to_owned();
    for (letters, sounds) in SOFTENED {
        let mut soft: Vec<bool> = Vec::new();
        for (index, letter) in text.iter().enumerate() {
            if letters.contains(*letter) {
                soft.push(text.get(index + 1) == Some(&'ь'));
            }
        }
        if !soft.contains(&true) {
            continue;
        }
        let mut marks = soft.iter();
        let mut softened = String::with_capacity(output.len() + 2);
        let mut rest = output.chars().peekable();
        while let Some(c) = rest.next() {
            softened.push(c);
            if sounds.contains(c) && *marks.next()? && rest.peek() != Some(&'ʲ') {
                softened.push('ʲ');
            }
        }
        if marks.next().is_some() {
            return None;
        }
        output = softened;
    }
    Some(output)
}

fn language(voice: &str) -> &str {
    voice.split(['-', '_']).next().unwrap_or(voice)
}

/// Whether `text` is written with its vowels. Arabic and Hebrew are only in dictionaries and
/// textbooks, with vowel signs.
fn shows_vowels(language: &str, text: &str) -> bool {
    if !matches!(language, "ar" | "he") {
        return true;
    }
    let is_sign = |c: char| matches!(c, '\u{64B}'..='\u{652}' | '\u{5B0}'..='\u{5BB}');
    let signs = text.chars().filter(|c| is_sign(*c)).count();
    let letters = text
        .chars()
        .filter(|c| c.is_alphabetic() && !is_sign(*c))
        .count();
    signs * 2 >= letters
}

/// The scripts in which a language is written, as far as espeak-ng's voices read them.
fn scripts(language: &str) -> &'static [Script] {
    use Script::*;
    match language {
        "ru" | "uk" | "be" | "bg" | "mk" | "ba" | "cv" | "kk" | "ky" | "tt" => &[Cyrillic],
        "sr" => &[Cyrillic, Latin],
        "el" | "grc" => &[Greek],
        "hy" | "hyw" => &[Armenian],
        "ka" => &[Georgian],
        "he" => &[Hebrew],
        "ar" | "fa" | "ur" | "ug" | "sd" => &[Arabic],
        "hi" | "mr" | "ne" | "kok" => &[Devanagari],
        "bn" | "as" | "bpy" => &[Bengali],
        "pa" => &[Gurmukhi],
        "gu" => &[Gujarati],
        "or" => &[Oriya],
        "ta" => &[Tamil],
        "te" => &[Telugu],
        "kn" => &[Kannada],
        "ml" => &[Malayalam],
        "si" => &[Sinhala],
        "th" => &[Thai],
        "my" | "shn" => &[Myanmar],
        "am" => &[Ethiopic],
        "ko" => &[Hangul],
        "ja" => &[Kana],
        "cmn" | "zh" | "yue" | "hak" | "nan" => &[Han],
        "chr" => &[Cherokee],
        _ => &[Latin],
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Script {
    Latin,
    Cyrillic,
    Greek,
    Armenian,
    Georgian,
    Hebrew,
    Arabic,
    Devanagari,
    Bengali,
    Gurmukhi,
    Gujarati,
    Oriya,
    Tamil,
    Telugu,
    Kannada,
    Malayalam,
    Sinhala,
    Thai,
    Myanmar,
    Ethiopic,
    Hangul,
    Kana,
    Han,
    Cherokee,
    Unknown,
}

/// The script of a letter; `None` for everything else, also for apostrophes that count as
/// letters.
fn script(c: char) -> Option<Script> {
    use Script::*;
    if !c.is_alphabetic() || matches!(c, '\u{2B0}'..='\u{2FF}') {
        return None;
    }
    Some(match u32::from(c) {
        0x41..=0x24F | 0x1E00..=0x1EFF | 0x2C60..=0x2C7F | 0xA720..=0xA7FF => Latin,
        0xFB00..=0xFB06 | 0xFF21..=0xFF5A => Latin,
        0x370..=0x3FF | 0x1F00..=0x1FFF => Greek,
        0x400..=0x52F | 0x1C80..=0x1C8F | 0x2DE0..=0x2DFF | 0xA640..=0xA69F => Cyrillic,
        0x530..=0x58F | 0xFB13..=0xFB17 => Armenian,
        0x590..=0x5FF | 0xFB1D..=0xFB4F => Hebrew,
        0x600..=0x6FF | 0x750..=0x77F | 0x8A0..=0x8FF | 0xFB50..=0xFEFF => Arabic,
        0x900..=0x97F => Devanagari,
        0x980..=0x9FF => Bengali,
        0xA00..=0xA7F => Gurmukhi,
        0xA80..=0xAFF => Gujarati,
        0xB00..=0xB7F => Oriya,
        0xB80..=0xBFF => Tamil,
        0xC00..=0xC7F => Telugu,
        0xC80..=0xCFF => Kannada,
        0xD00..=0xD7F => Malayalam,
        0xD80..=0xDFF => Sinhala,
        0xE00..=0xE7F => Thai,
        0x1000..=0x109F => Myanmar,
        0x10A0..=0x10FF | 0x1C90..=0x1CBF | 0x2D00..=0x2D2F => Georgian,
        0x1100..=0x11FF | 0x3130..=0x318F | 0xAC00..=0xD7FF => Hangul,
        0x1200..=0x139F => Ethiopic,
        0x13A0..=0x13FF | 0xAB70..=0xABBF => Cherokee,
        0x3040..=0x30FF | 0x31F0..=0x31FF | 0xFF66..=0xFF9F => Kana,
        0x3005 | 0x3400..=0x4DBF | 0x4E00..=0x9FFF | 0xF900..=0xFAFF | 0x20000..=0x3FFFF => Han,
        _ => Unknown,
    })
}

fn reads_all(language: &str, text: &str) -> bool {
    let known = scripts(language);
    text.chars()
        .filter_map(script)
        .all(|script| known.contains(&script))
}

/// Whether `text` can be in the language of `voice`: it has a letter of one of its scripts, or no
/// letters at all. Japanese and Korean words can consist of Chinese characters only.
pub fn is_written_like(voice: &str, text: &str) -> bool {
    let known = scripts(language(voice));
    let has_characters = matches!(language(voice), "ja" | "ko");
    let mut letters = text.chars().filter_map(script).peekable();
    letters.peek().is_none()
        || letters
            .any(|script| known.contains(&script) || (has_characters && script == Script::Han))
}

/// Whether espeak-ng can speak `text` with `voice`: there is a letter it reads
/// (it leaves foreign words to other voices), and none it only names. Characters are such names
/// in every language but Chinese. A text without letters, a number, can be spoken.
pub fn speaks(voice: &str, text: &str) -> bool {
    let known = scripts(language(voice));
    let (mut has_letters, mut reads_some) = (false, false);
    for script in text.chars().filter_map(script) {
        has_letters = true;
        if known.contains(&script) {
            reads_some = true;
        } else if matches!(script, Script::Han | Script::Kana) {
            return false;
        }
    }
    reads_some || !has_letters
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Output of `espeak-ng --ipa --sep=z`, written with `_` between the sounds.
    fn separated(output: &str) -> String {
        output.replace('_', "\u{200C}")
    }

    #[test]
    fn stress_marks_move_to_the_beginning_of_the_syllable() {
        for (espeak, expected) in [
            // English.
            ("juːbˈɪkwɪtəs", "juːˈbɪkwɪtəs"),
            ("həlˈəʊ", "həˈləʊ"),
            ("ɛkstɹˈɔːdɪnəɹi", "ɛkˈstɹɔːdɪnəɹi"),
            ("əbstɹˈʌkt", "əbˈstɹʌkt"),
            ("ɛksplˈeɪn", "ɛkˈspleɪn"),
            ("kəmpjˈuːtə", "kəmˈpjuːtə"),
            ("ʌnhˈapi", "ʌnˈhapi"),
            ("wˈɔːɾɚ", "ˈwɔːɾɚ"),
            ("θˈʌɹə", "ˈθʌɹə"),
            ("skwˈɪɹəl", "ˈskwɪɹəl"),
            ("tˈeɪk ˈɒf", "ˈteɪk ˈɒf"),
            ("aʊtsˈaɪd", "aʊtˈsaɪd"),
            ("ɪtsˈɛlf", "ɪtˈsɛlf"),
            ("ɛntʃˈant", "ɛnˈtʃant"),
            ("ɛkstʃˈeɪndʒ", "ɛksˈtʃeɪndʒ"),
            ("sədʒˈɛst", "səˈdʒɛst"),
            ("bɪtwˈiːn", "bɪˈtwiːn"),
            ("ɐtlˈantɪk", "ɐtˈlantɪk"),
            ("aθlˈɛtɪk", "aθˈlɛtɪk"),
            ("maɡnˈɛtɪk", "maɡˈnɛtɪk"),
            ("dɪsɡˈʌstɪŋ", "dɪsˈɡʌstɪŋ"),
            ("dɪsmˈɪs", "dɪˈsmɪs"),
            ("dɪsɹˈʌpt", "dɪsˈɹʌpt"),
            ("lɪŋɡwˈɪstɪk", "lɪŋˈɡwɪstɪk"),
            ("aŋzˈaɪəti", "aŋˈzaɪəti"),
            ("əbskjˈʊə", "əbˈskjʊə"),
            ("ʌpfɹˈʌnt", "ʌpˈfɹʌnt"),
            // Two marks, a vowel right before the mark, and a mark that already stands right.
            ("jˌuːnɪvˈɜːsɪti", "ˌjuːnɪˈvɜːsɪti"),
            ("ˌɒnəmˌatəpˈəʊiə", "ˌɒnəˌmatəˈpəʊiə"),
            ("ˌɒntɹɪpɹənjˈʊə", "ˌɒntɹɪpɹəˈnjʊə"),
            ("ɪvˌaljuːˈeɪʃən", "ɪˌvaljuːˈeɪʃən"),
            ("juːˈbɪkwɪtəs", "juːˈbɪkwɪtəs"),
            // American, with a consonant that carries a syllable.
            ("bˈʌʔn̩", "ˈbʌʔn̩"),
            ("kɑːɹtˈuːn", "kɑːɹˈtuːn"),
            // German.
            ("ʃtɾˈɑːsə", "ˈʃtɾɑːsə"),
            ("ɡəʃpɾˈɛːç", "ɡəˈʃpɾɛːç"),
            ("fɛɾʃtˈeːən", "fɛɾˈʃteːən"),
            ("ɛntʃtˈeːən", "ɛntˈʃteːən"),
            ("ɛmpfˈeːlən", "ɛmˈpfeːlən"),
            ("bət͡sˈɑːlən", "bəˈt͡sɑːlən"),
            // Ukrainian, Russian and Polish.
            ("pofsjˈudnɪj", "pofˈsjudnɪj"),
            ("djˈakuju", "ˈdjakuju"),
            ("plˈoʃtʃa", "ˈploʃtʃa"),
            ("vʲiʑdʲisˈuɕij", "vʲiʑdʲiˈsuɕij"),
            ("vʌsstʌnʌvɭʲˈenʲijɪ", "vʌsstʌnʌˈvɭʲenʲijɪ"),
            ("xʌrʌʃˈo", "xʌrʌˈʃo"),
            ("ʃtʃˈɛɲɕtɕɛ", "ˈʃtʃɛɲɕtɕɛ"),
            ("vwaɕtɕˈivɨm", "vwaˈɕtɕivɨm"),
            // Czech and Slovak: marks below and above a letter, syllables without a vowel.
            ("pr̝̊ˈiːliʃ", "ˈpr̝̊iːliʃ"),
            ("tʃtvˈr̩tek", "ˈtʃtvr̩tek"),
            ("zmˈr̩zlina", "ˈzmr̩zlina"),
            // Portuguese, Italian, Greek, Hindi.
            ("kˌoɾasˈɐ̃ʊ̃", "ˌkoɾaˈsɐ̃ʊ̃"),
            ("ɲˈokːɪ", "ˈɲokːɪ"),
            ("kapːˈɛllo", "kaˈpːɛllo"),
            ("ˌefxaristˈo", "ˌefxariˈsto"),
            ("nəmˈʌsteː", "nəˈmʌsteː"),
            ("", ""),
        ] {
            let moved = stress_before_syllable(espeak);
            assert_eq!(moved, expected, "{espeak}");
            // Nothing but the place of the marks changes.
            assert_eq!(moved.replace(STRESS, ""), espeak.replace(STRESS, ""));
        }
    }

    #[test]
    fn separated_sounds_say_what_belongs_together() {
        for (espeak, expected) in [
            // One sound in "bezahlen", two in "outside"; "Entschuldigung" has no tʃ.
            ("b_ə_ts_ˈɑː_l_ə_n", "bəˈtsɑːlən"),
            ("aʊ_t_s_ˈaɪ_d", "aʊtˈsaɪd"),
            ("ɛ_n_t_ʃ_ˈʊ_l_d_ɪ_ɡ_ˌʊ_ŋ", "ɛntˈʃʊldɪˌɡʊŋ"),
            ("ɛ_n_tʃ_ˈa_n_t", "ɛnˈtʃant"),
            ("ʌ_tʲ_ˈe_ts", "ʌˈtʲets"),
        ] {
            let moved = stress_before_syllable(&separated(espeak));
            assert_eq!(moved.replace(BETWEEN_SOUNDS, ""), expected);
        }
    }

    #[test]
    fn the_language_decides_what_begins_a_syllable() {
        for (voice, text, espeak, expected) in [
            ("en-gb", "unable", "ʌ_n_ˈeɪ_b_əl", "ʌnˈeɪbəl"),
            ("en-gb", "unusual", "ʌ_n_j_ˈuː_ʒ_uː_əl", "ʌnˈjuːʒuːəl"),
            ("en-gb", "until", "ʌ_n_t_ˈɪ_l", "ʌnˈtɪl"),
            ("en-gb", "asleep", "ɐ_s_l_ˈiː_p", "əˈsliːp"),
            // Russian "она" begins with the same two sounds as "unable".
            ("ru", "она", "ʌ_n_ˈɑ", "ʌˈna"),
            ("es", "estar", "e_s_t_ˈa_ɾ", "esˈtaɾ"),
            ("es", "hablar", "a_β_l_ˈa_ɾ", "aˈβlaɾ"),
            ("pt", "estar", "ɨ_ʃ_t_ˈɐ_ɹ", "ɨʃˈtɐɹ"),
            ("tr", "istiyor", "ɪ_s_t_ˈi_j_ɔ_r", "ɪsˈtijɔr"),
            (
                "fi",
                "järjestelmä",
                "j_ˈæ_r_j_e_s_t_ˌe_l_m_æ",
                "ˈjærjesˌtelmæ",
            ),
        ] {
            assert_eq!(
                from_espeak(voice, text, &separated(espeak)).as_deref(),
                Some(expected),
                "{voice} {text}"
            );
        }
    }

    #[test]
    fn output_is_written_as_dictionaries_write_it() {
        for (voice, text, espeak, expected) in [
            (
                "en-gb",
                "ubiquitous",
                "j_uː_b_ˈɪ_k_w_ɪ_t_ə_s\n",
                "juːˈbɪkwɪtəs",
            ),
            ("en-gb", "take off", "t_ˈeɪ_k ˈɒ_f\n", "ˈteɪk ˈɒf"),
            // Older versions begin every line with a space.
            ("en-us", "water", " w_ˈɔː_ɾ_ɚ\n", "ˈwɔːɾɚ"),
            ("fr-fr", "oiseau", "w_a_z_ˈo", "wazo"),
            ("fr-fr", "accompagner", "a_k_ɔ̃_p_a_ɲ_ə-_m_ˈɑ̃", "akɔ̃paɲəmɑ̃"),
            ("ar", "كِتَاب", "k_i_t_ˈaː_b", "kiˈtaːb"),
            // The apostrophe is no letter, a number is no foreign script.
            ("fr-fr", "l'eau", "l_ˈo", "lo"),
            ("en-gb", "10", "t_ˈɛ_n", "ˈtɛn"),
            // IPA tie bars (double articulation / affricates) are preserved.
            (
                "de",
                "bezahlen",
                "b_ə_t\u{361}s_ˈɑː_l_ə_n",
                "bəˈt\u{361}saːlən",
            ),
            (
                "en-gb",
                "church",
                "t\u{35C}ʃ_ˈɜː_t\u{35C}ʃ",
                "ˈt\u{35C}ʃɜːt\u{35C}ʃ",
            ),
        ] {
            assert_eq!(
                from_espeak(voice, text, &separated(espeak)).as_deref(),
                Some(expected),
                "{voice} {text}"
            );
        }
    }

    #[test]
    fn letters_are_those_of_the_dictionaries() {
        for (voice, text, espeak, expected) in [
            ("en-gb", "about", "ɐ_b_ˈaʊ_t", "əˈbaʊt"),
            ("en-gb", "bird", "b_ˈɜː_d", "ˈbɜːd"),
            ("en-us", "bird", "b_ˈɜː_d", "ˈbɝːd"),
            ("en-us", "hurry", "h_ˈɜː_ɹ_i", "ˈhɝːi"),
            ("en_US", "curious", "k_j_ˈʊɹ_ɹ_iə_s", "ˈkjʊɹiəs"),
            ("en-us", "wanted", "w_ˈɔ_n_t_ᵻ_d", "ˈwɔntɪd"),
            ("de", "Wasser", "v_ˈa_s_ɜ", "ˈvasɐ"),
            ("de", "Straße", "ʃ_t_ɾ_ˈɑː_s_ə", "ˈʃtʁaːsə"),
            ("de", "Freund", "f_r_ˈɔø_n_t", "ˈfʁɔʏnt"),
            ("fr-fr", "nuit", "n_y_ˈi", "nɥi"),
            ("it", "scuola", "s_k_ʊ_ˈɔ_l_a", "ˈskwɔla"),
            ("it", "università", "ʊ_n_i_v_e__r_s_i_t_ˈa", "universiˈta"),
            ("es-419", "calle", "k_ˈa_j_j_e", "ˈkaʝe"),
            ("es", "calle", "k_ˈa_ʎ_e", "ˈkaʎe"),
            ("pt-br", "cidade", "s_ˌi_d_ˈa_dʒ_y", "ˌsiˈdadʒi"),
            ("pt-br", "casa", "k_ˈa_z_æ", "ˈkazɐ"),
            ("ro", "câine", "k_ˈyɪ_n_e", "ˈkɨjne"),
            ("hr", "voda", "v_ˈo_d_æ", "ˈvoda"),
            ("sr", "вода", "v_ˈo_d_ɐ", "ˈvoda"),
            ("sk", "rieka", "r_i__ˈe_k_a", "ˈrieka"),
            ("sk", "viem", "v_i__ˈe_m", "ˈviem"),
            ("tr", "gün", "ɟ_ˈø_n", "ˈɟyn"),
            ("tr", "göl", "ɟ_ˈœ_l", "ˈɟœl"),
            ("hu", "alma", "_ˈɑ_l_m_ɑ", "ˈɒlmɒ"),
            ("sv", "sjö", "sx_ˈøː", "ˈɧøː"),
            ("ja", "さんぽ", "s_ä_ˈũ_p_o̞", "sämpo̞"),
            ("ja", "せんせい", "s_ˌe̞_ũ_s_ˈe̞_i", "se̞ũse̞i"),
            ("ru", "открытие", "ʌ_t_k__r_ˈy_tʲ_i_j_ɪ", "ʌtˈkrɨtʲijɪ"),
            ("ru", "модулю", "m_ˈo_d_u_ɭʲ_u\"", "ˈmodulʲʉ"),
            ("ru", "друзья", "d__r_u_ʑ_j_ˈja", "druˈzʲja"),
        ] {
            assert_eq!(
                from_espeak(voice, text, &separated(espeak)).as_deref(),
                Some(expected),
                "{voice} {text}"
            );
        }
    }

    #[test]
    fn russian_consonants_keep_their_soft_sign() {
        for (text, espeak, expected) in [
            ("день", "dʲ_ˈe_n", "ˈdʲenʲ"),
            ("Соль", "s_ˈo_ɭ", "ˈsolʲ"),
            ("стол", "s_t_ˈo_ɭ", "ˈstoɫ"),
            ("царь", "ts_ˈɑ_r_ɪ^", "ˈtsarʲ"),
            ("голубь", "ɡ_ˈo_ɭ_u_p", "ˈɡoɫupʲ"),
            ("любовь", "ɭʲ_u\"_b_ˈo_f", "lʲʉˈbofʲ"),
            // Only the letter before the sign: one of two, and none that is soft already.
            ("нянька", "nʲ_ˈɑ_n_k_a", "ˈnʲanʲka"),
            ("большой", "b_ʌ_ɭ_ʃ_ˈo_j", "bʌlʲˈʃoj"),
            ("колокольчик", "k_ʌ_ɭ_ʌ_k_ˈo_ɭ_tʃʲ_i_k", "kʌɫʌˈkolʲtʃʲik"),
            ("семь", "sʲ_ˈe_mʲ", "ˈsʲemʲ"),
            ("семья", "sʲ_i_mʲ_j_ˈja", "sʲiˈmʲja"),
            ("платье", "p_ɭ_ˈɑ_tʲ_j_j_ɪ", "ˈpɫatʲjɪ"),
        ] {
            assert_eq!(
                from_espeak("ru", text, &separated(espeak)).as_deref(),
                Some(expected),
                "{text}"
            );
        }
        // Two words are compared by the same sounds.
        assert_eq!(
            sounds_of("ru", "соль", &separated("s_ˈo_ɭ")),
            ["s", "o", "lʲ"]
        );
        assert_eq!(sounds_of("ru", "день", &separated("dʲ_ˈe")), ["dʲ", "e"]);
    }

    #[test]
    fn there_is_no_transcription_where_the_output_cannot_be_trusted() {
        for (voice, text, espeak) in [
            // Another voice reads the word.
            ("ru", "hello", "(en)h_ə_l_ˈəʊ(ru)"),
            ("ja", "日本", "(en)tʃ_ˈaɪ_n_iː_z(ja)l_ˈe̞_t_ə"),
            // The letters are named, without a marker.
            ("en-gb", "привіт", "p_ˈɛː ˈɛ_ɹ ˈɪː v_ˈɛː s_ɪ_ɹ_ˈɪ_l_ɪ_k"),
            ("en-gb", "你好", "tʃ_ˈaɪ_n_iː_z_l_ˌɛ_t_ə"),
            // Tones as digits, and none by chance.
            ("cmn", "你好", "n_iɜ_χ_ˈɑu_2"),
            ("cmn", "你", "n_ˈi"),
            ("vi", "cảm", "k_ˈaː_4_m"),
            ("th", "สวัสดี", "s_ˈa5_w_m_s_aɜ_d_s"),
            // A soft sign that finds no sound of its letter.
            ("ru", "день", "dʲ_ˈe"),
            // Words without their vowels, and vowels that may be one or two.
            ("ar", "مرحبا", "m_r_ħ_b_ˈaː"),
            ("he", "ילד", "j_l_d"),
            ("ja", "がっこう", "ɡ_ä_k_k_ˈo̞_ɯᵝ"),
            // Signs that are not IPA.
            ("et", "postiteenus", "p_ˌo_s^_t_i_t_ˈeː_n_u_s"),
            ("fa", "مقصد", "m_ˈa_q_1_s_a_d"),
            ("en-gb", "…", "\n"),
        ] {
            assert_eq!(
                from_espeak(voice, text, &separated(espeak)),
                None,
                "{voice} {text}"
            );
        }
    }

    #[test]
    fn languages_with_uncertain_stress_have_no_transcription() {
        // Output that would pass every other check, with the stress on the wrong syllable.
        for (voice, text, espeak) in [
            ("uk", "вода", "β_ˈo_d_a"),
            ("be", "вада", "v_ˈa_d_a"),
            ("bg", "вода", "v_ˈɔ_d_ɐ"),
            ("sl", "voda", "ʋ_ˈoː_d_a"),
            ("lt", "vanduo", "ʋ_ˈa_n_d_u_o"),
            ("lv", "ūdens", "ˈuː_d_e_n_s"),
            ("da", "vand", "ʋ_ˈa_n"),
            ("is", "vatn", "ʋ_ˈa_h_d_n"),
            ("ko", "입니다", "ˈi_p_n_i_d_ˌɐ"),
            ("no", "skole", "s_k_ˈuː_l_a"),
            ("nb", "skole", "s_k_ˈuː_l_a"),
            ("nn", "skule", "s_k_ˈʉː_l_a"),
        ] {
            assert!(UNCERTAIN.contains(&voice), "{voice}");
            for tag in [
                voice.to_owned(),
                format!("{voice}-xx"),
                format!("{voice}_XX"),
            ] {
                assert!(is_uncertain(&tag), "{tag}");
                assert_eq!(from_espeak(&tag, text, &separated(espeak)), None, "{tag}");
                // The sounds are still there to compare two words by.
                assert!(
                    !sounds_of(&tag, text, &separated(espeak)).is_empty(),
                    "{tag}"
                );
            }
        }
        for (voice, text, espeak, expected) in [
            ("ru", "вода", "v_ʌ_d_ˈɑ", "vʌˈda"),
            ("ro", "apă", "ˈa_p_ə", "ˈapə"),
            ("hr", "voda", "v_ˈɔ_d_a", "ˈvɔda"),
            ("pl", "woda", "v_ˈɔ_d_a", "ˈvɔda"),
        ] {
            assert!(!is_uncertain(voice), "{voice}");
            assert_eq!(
                from_espeak(voice, text, &separated(espeak)).as_deref(),
                Some(expected),
                "{voice}"
            );
        }
        // Only the language counts, not a code that begins with the same letters.
        assert!(!is_uncertain("dar") && !is_uncertain("en-uk") && !is_uncertain(""));
    }

    #[test]
    fn a_voice_speaks_texts_in_its_script() {
        for (language, text, expected) in [
            ("en-gb", "ubiquitous", true),
            ("en", "2026", true),
            ("uk", "браузер Firefox", true),
            ("uk", "Firefox", false),
            ("en", "привіт", false),
            ("ja", "ひらがな", true),
            ("ja", "漢字かな", false),
            ("ko", "학교", true),
            ("cmn", "你好", true),
            ("sr", "hvala", true),
            ("sr", "хвала", true),
        ] {
            assert_eq!(speaks(language, text), expected, "{language} {text}");
        }
    }

    #[test]
    fn a_text_belongs_to_the_languages_of_its_script() {
        for (language, text, expected) in [
            ("uk", "ubiquitous", false),
            ("uk", "привіт", true),
            ("uk", "браузер Firefox", true),
            ("en-gb", "привіт", false),
            ("ja", "日本", true),
            ("ja", "nihon", false),
            ("de", "2026", true),
        ] {
            assert_eq!(
                is_written_like(language, text),
                expected,
                "{language} {text}"
            );
        }
    }

    #[test]
    fn sounds_are_counted_without_marks_and_separators() {
        assert_eq!(
            sounds_of("en-gb", "enchant off", &separated("ɛ_n_tʃ_ˈa_n_t ˈɒ_f\n")),
            ["ɛ", "n", "tʃ", "a", "n", "t", "ɒ", "f"]
        );
        assert_eq!(
            sounds_of("cmn", "你好", &separated("n_iɜ_χ_ˈɑu_2")),
            ["n", "iɜ", "χ", "ɑu", "2"]
        );
    }
}
