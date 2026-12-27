//! The check of a person's own pronunciation: a speech recogniser writes down what it
//! understood, and that is compared with the word, first as text and then as sounds.
//!
//! It is a recogniser's opinion. It corrects towards real words and does not judge an accent.
use super::{Failure, Options, Reason, engines, sound::Sound};
use crate::{host, modes::dictate, process::Cancellation};
use anyhow::anyhow;
use serde_json::{Value, json};
use std::path::Path;
use unicode_normalization::UnicodeNormalization;

/// Recognisers refuse or misread recordings much shorter than this, so silence is added.
const SHORTEST: f64 = 2.0;
/// The loudest moment of a recording in which nobody spoke, as a share of the full scale.
const SILENCE: f64 = 0.004;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Verdict {
    Match,
    Close,
    Different,
    Unheard,
}
impl Verdict {
    fn id(self) -> &'static str {
        match self {
            Self::Match => "match",
            Self::Close => "close",
            Self::Different => "different",
            Self::Unheard => "unheard",
        }
    }
}

/// A recording of the person saying `text`.
pub struct Attempt<'a> {
    pub options: &'a Options,
    pub recogniser: dictate::Options,
    pub recording: &'a Path,
    pub text: &'a str,
    /// The language of the word, as [`super::voices::language_of`] names it.
    pub language: &'a str,
}
impl Attempt<'_> {
    /// The fields of `pronounce_checked`.
    pub fn check(self, cancel: &Cancellation) -> Result<Value, Failure> {
        let installed = engines::installed(self.options);
        let ipa = installed
            .transcribe(self.text, self.language, cancel)
            .unwrap_or_default();
        let answer = |verdict: Verdict, heard: &str, heard_ipa: &str, parts: Vec<Value>| {
            json!({
                "verdict": verdict.id(), "heard": heard, "heard_ipa": heard_ipa, "ipa": ipa,
                "parts": parts,
            })
        };
        let Some(heard) = self.recognise(cancel)? else {
            return Ok(answer(Verdict::Unheard, "", "", vec![]));
        };
        let heard = heard.trim();
        if plain(heard) == plain(self.text) {
            let parts = vec![json!({"text": ipa, "ok": true})];
            let parts = if ipa.is_empty() { vec![] } else { parts };
            return Ok(answer(Verdict::Match, heard, &ipa, parts));
        }
        let wanted = installed.sounds(self.text, self.language, cancel);
        let said = installed.sounds(heard, self.language, cancel);
        // A reader never sees sounds that have no trustworthy transcription.
        let heard_ipa = if ipa.is_empty() {
            None
        } else {
            installed.transcribe(heard, self.language, cancel)
        };
        let (verdict, matched) = if wanted.is_empty() || said.is_empty() {
            // Without espeak-ng the letters have to do.
            let letters = |text: &str| plain(text).chars().map(String::from).collect::<Vec<_>>();
            (compare(&letters(self.text), &letters(heard)).0, vec![])
        } else {
            compare(&wanted, &said)
        };
        Ok(answer(
            verdict,
            heard,
            heard_ipa.as_deref().unwrap_or_default(),
            parts(&ipa, &wanted, &matched),
        ))
    }

    /// What the recogniser understood; `None` when it heard nothing.
    fn recognise(&self, cancel: &Cancellation) -> Result<Option<String>, Failure> {
        let unreadable = || {
            Failure::Because(
                Reason::Audio,
                anyhow!("The recording could not be read. Try again."),
            )
        };
        let recording = std::fs::read(self.recording).map_err(|_| unreadable())?;
        let recording = Sound::read(&recording).map_err(|_| unreadable())?;
        if recording.peak() < SILENCE {
            return Ok(None);
        }
        let workspace =
            host::workspace().map_err(|error| Failure::Because(Reason::Failed, error))?;
        let file = workspace.path().join("word.wav");
        std::fs::write(&file, with_room(recording).wav()).map_err(|_| unreadable())?;
        let options = dictate::Options {
            language: dictate::primary_language(self.language).to_owned(),
            ..self.recogniser.clone()
        };
        match dictate::transcribe(&options, &file, cancel, &|_| ()) {
            Ok((_, text)) => Ok(Some(text)),
            Err(error) => match dictate::failure_reason(&error.to_string()) {
                "no_speech" => Ok(None),
                "no_engine" | "no_model" => Err(Failure::Because(Reason::NoRecognizer, error)),
                "audio" => Err(Failure::Because(Reason::Audio, error)),
                _ => Err(Failure::Because(Reason::Failed, error)),
            },
        }
    }
}

/// The recording with silence on both sides, at least [`SHORTEST`] seconds long.
fn with_room(recording: Sound) -> Sound {
    let missing = (SHORTEST - recording.seconds()).max(0.5);
    let side = vec![0; (missing / 2.0 * f64::from(recording.rate)) as usize];
    Sound {
        rate: recording.rate,
        samples: [&side[..], &recording.samples, &side].concat(),
    }
}

/// A text without what cannot be heard: case, punctuation, and the ways to write the same
/// letter.
fn plain(text: &str) -> String {
    let text: String = text.nfkc().collect::<String>().to_lowercase();
    text.split(|c: char| c.is_whitespace() || matches!(c, '-' | '‐' | '–' | '—'))
        .map(|word| word.chars().filter(|c| c.is_alphanumeric()).collect())
        .filter(|word: &String| !word.is_empty())
        .collect::<Vec<_>>()
        .join(" ")
}

/// Compares sounds, and says for each wanted one whether it was heard.
fn compare(wanted: &[String], said: &[String]) -> (Verdict, Vec<bool>) {
    let same = |a: &str, b: &str| comparable(a) == comparable(b);
    // The number of changes that turn the beginning of one into the beginning of the other.
    let mut changes = vec![vec![0usize; said.len() + 1]; wanted.len() + 1];
    for (row, line) in changes.iter_mut().enumerate() {
        line[0] = row;
    }
    for (column, change) in changes[0].iter_mut().enumerate() {
        *change = column;
    }
    for row in 1..=wanted.len() {
        for column in 1..=said.len() {
            let differs = usize::from(!same(&wanted[row - 1], &said[column - 1]));
            changes[row][column] = (changes[row - 1][column - 1] + differs)
                .min(changes[row - 1][column] + 1)
                .min(changes[row][column - 1] + 1);
        }
    }
    let mut heard = vec![false; wanted.len()];
    let (mut row, mut column) = (wanted.len(), said.len());
    while row > 0 && column > 0 {
        let equal = same(&wanted[row - 1], &said[column - 1]);
        let here = changes[row][column];
        if here == changes[row - 1][column - 1] + usize::from(!equal) {
            heard[row - 1] = equal;
            row -= 1;
            column -= 1;
        } else if here == changes[row - 1][column] + 1 {
            row -= 1;
        } else {
            column -= 1;
        }
    }
    let different = changes[wanted.len()][said.len()];
    let length = wanted.len().max(said.len());
    let verdict = match different {
        0 => Verdict::Match,
        // About a third: "ship" and "sheep", "think" and "sink".
        _ if different * 3 <= length + 1 => Verdict::Close,
        _ => Verdict::Different,
    };
    (verdict, heard)
}

/// A sound without the difference nobody means: how long it is.
fn comparable(sound: &str) -> String {
    sound.replace(['ː', '\u{361}'], "")
}

/// The transcription in pieces, each with sounds that were all heard or all missed. A stress
/// mark or a space belongs to the sound behind it.
fn parts(ipa: &str, sounds: &[String], heard: &[bool]) -> Vec<Value> {
    let mut parts: Vec<(String, bool)> = Vec::new();
    let mut rest = ipa;
    for (sound, heard) in sounds.iter().zip(heard) {
        let Some(at) = rest.find(sound.as_str()) else {
            // The transcription is written differently here, so nothing can be marked in it.
            return vec![];
        };
        let between = &rest[..at];
        if !between.chars().all(|c| matches!(c, 'ˈ' | 'ˌ' | ' ')) {
            return vec![];
        }
        let end = at + sound.len();
        match parts.last_mut() {
            Some((text, ok)) if ok == heard => text.push_str(&rest[..end]),
            _ => parts.push((rest[..end].to_owned(), *heard)),
        }
        rest = &rest[end..];
    }
    if !rest.is_empty() {
        return vec![];
    }
    parts
        .into_iter()
        .map(|(text, ok)| json!({"text": text, "ok": ok}))
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sounds(text: &str) -> Vec<String> {
        text.split_whitespace().map(str::to_owned).collect()
    }

    #[test]
    fn texts_are_equal_when_they_sound_the_same_on_paper() {
        for (a, b) in [
            ("Hello", " hello. "),
            ("well-known", "Well known!"),
            ("it's", "its"),
            ("café", "cafe\u{301}"),
            ("м'яч", "м’яч"),
            ("fine", "ﬁne"),
            ("ＡＢＣ", "abc"),
        ] {
            assert_eq!(plain(a), plain(b), "{a} / {b}");
        }
        assert_ne!(plain("resume"), plain("résumé"));
        assert_eq!(plain("…"), "");
    }

    #[test]
    fn the_verdict_counts_the_sounds_that_differ() {
        for (wanted, said, verdict) in [
            // Homophones, and a long vowel that was only shorter.
            ("s iː", "s iː", Verdict::Match),
            ("s iː", "s i", Verdict::Match),
            ("ʃ ɪ p", "ʃ iː p", Verdict::Close),
            ("θ ɪ ŋ k", "s ɪ ŋ k", Verdict::Close),
            ("j uː b ɪ k w ɪ t ə s", "j uː b ɪ k ɪ t ə s", Verdict::Close),
            ("k a t", "d ɒ ɡ", Verdict::Different),
            ("h ə l əʊ", "j ɛ l əʊ", Verdict::Different),
            ("k a t", "k a t a l ɒ ɡ", Verdict::Different),
            ("eɪ", "əʊ", Verdict::Different),
        ] {
            let (found, heard) = compare(&sounds(wanted), &sounds(said));
            assert_eq!(found, verdict, "{wanted} / {said}");
            assert_eq!(heard.len(), sounds(wanted).len());
            assert!(verdict != Verdict::Match || heard.iter().all(|ok| *ok));
        }
    }

    #[test]
    fn missed_sounds_are_marked_in_the_transcription() {
        let mark = |ipa: &str, wanted: &str, said: &str| {
            let (_, heard) = compare(&sounds(wanted), &sounds(said));
            parts(ipa, &sounds(wanted), &heard)
        };
        let part = |text: &str, ok: bool| json!({"text": text, "ok": ok});
        assert_eq!(
            mark("ˈθɪŋk", "θ ɪ ŋ k", "s ɪ ŋ k"),
            [part("ˈθ", false), part("ɪŋk", true)]
        );
        // The sound that was left out is the one marked, not the ones behind it.
        assert_eq!(
            mark("juːˈbɪkwɪtəs", "j uː b ɪ k w ɪ t ə s", "j uː b ɪ k ɪ t ə s"),
            [part("juːˈbɪk", true), part("w", false), part("ɪtəs", true)]
        );
        assert_eq!(
            mark("ˈteɪk ˈɒf", "t eɪ k ɒ f", "t eɪ k ʌ p"),
            [part("ˈteɪk", true), part(" ˈɒf", false)]
        );
        assert_eq!(mark("", "t eɪ k", "t eɪ"), [] as [Value; 0]);
        // A transcription that does not fit its sounds is not marked wrongly.
        assert_eq!(mark("ˈwɔːtə", "t eɪ k", "t eɪ"), [] as [Value; 0]);
    }

    #[test]
    fn a_short_recording_gets_room_on_both_sides() {
        let recording = |seconds: usize| Sound {
            rate: 16_000,
            samples: vec![5; 16_000 * seconds / 10],
        };
        let short = with_room(recording(4));
        assert!((short.seconds() - 2.0).abs() < 0.01);
        assert_eq!(short.samples[0], 0);
        assert_eq!(short.samples[16_000], 5);
        assert_eq!(*short.samples.last().unwrap(), 0);
        // A long one still gets a little.
        assert!((with_room(recording(40)).seconds() - 4.5).abs() < 0.01);
    }
}
