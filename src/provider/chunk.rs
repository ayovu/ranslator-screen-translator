//! Splits long text for services with per-request limits. Chunks are contiguous slices of the
//! source, so concatenating them reproduces it exactly; splits never fall inside a UTF-8
//! sequence and prefer paragraph, then sentence, then whitespace boundaries.
use crate::process::Cancellation;
use anyhow::{Result, bail};
use std::sync::atomic::Ordering;

/// How a service counts its request limit.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Measure {
    Bytes,
    Chars,
}

fn size(text: &str, measure: Measure) -> usize {
    match measure {
        Measure::Bytes => text.len(),
        Measure::Chars => text.chars().count(),
    }
}

/// Largest byte index such that `text[..index]` fits within `max`, on a char boundary.
fn fitting_prefix(text: &str, max: usize, measure: Measure) -> usize {
    let mut used = 0;
    for (index, character) in text.char_indices() {
        used += match measure {
            Measure::Bytes => character.len_utf8(),
            Measure::Chars => 1,
        };
        if used > max {
            return index;
        }
    }
    text.len()
}

fn sentence_end(character: char) -> bool {
    matches!(character, '.' | '!' | '?' | '…' | ';')
}

/// Full-width punctuation ends a sentence without a following space (CJK).
fn wide_sentence_end(character: char) -> bool {
    matches!(character, '。' | '！' | '？' | '；' | '｡')
}

/// Best split position (byte index, > 0) within `prefix`, or the prefix length for a hard cut.
fn boundary(prefix: &str) -> usize {
    let half = prefix.len() / 2;
    // Paragraph or line break, keeping the newline with the first chunk.
    if let Some(index) = prefix.rfind('\n').map(|index| index + 1) {
        if index > half {
            return index;
        }
    }
    let characters: Vec<(usize, char)> = prefix.char_indices().collect();
    let mut sentence = None;
    for window in characters.windows(2) {
        let (index, character) = window[0];
        let (next_index, next) = window[1];
        if sentence_end(character) && next.is_whitespace() {
            sentence = Some(next_index + next.len_utf8());
        } else if wide_sentence_end(character) {
            sentence = Some(index + character.len_utf8());
        }
    }
    if let Some((index, character)) = characters.last() {
        if wide_sentence_end(*character) {
            sentence = Some(index + character.len_utf8());
        }
    }
    if let Some(index) = sentence.filter(|index| *index > half) {
        return index;
    }
    if let Some((index, character)) = characters
        .iter()
        .rev()
        .find(|(index, character)| *index > 0 && character.is_whitespace())
    {
        return index + character.len_utf8();
    }
    prefix.len()
}

/// Splits `text` into slices no larger than `max` (in the given measure). `max` must be > 0.
pub fn split(text: &str, max: usize, measure: Measure) -> Vec<&str> {
    let max = max.max(4);
    let mut chunks = Vec::new();
    let mut rest = text;
    while !rest.is_empty() {
        if size(rest, measure) <= max {
            chunks.push(rest);
            break;
        }
        let prefix = &rest[..fitting_prefix(rest, max, measure)];
        let mut end = boundary(prefix);
        if end == 0 {
            // A single character larger than the limit cannot happen for max >= 4; stay safe.
            end = rest.chars().next().map_or(rest.len(), char::len_utf8);
        }
        chunks.push(&rest[..end]);
        rest = &rest[end..];
    }
    chunks
}

/// Translates `text` piece by piece and joins the results, keeping each piece's surrounding
/// whitespace from the source so paragraph breaks survive. Stops between pieces on cancellation.
pub(crate) fn translate(
    text: &str,
    max: usize,
    measure: Measure,
    cancel: &Cancellation,
    mut translate_piece: impl FnMut(&str) -> Result<String>,
) -> Result<String> {
    let mut output = String::new();
    for piece in split(text, max, measure) {
        let core = piece.trim();
        let leading = &piece[..piece.len() - piece.trim_start().len()];
        let trailing = &piece[piece.trim_end().len()..];
        output.push_str(leading);
        if !core.is_empty() {
            if cancel.load(Ordering::Relaxed) {
                bail!("Operation cancelled.");
            }
            output.push_str(translate_piece(core)?.trim());
        }
        output.push_str(trailing);
    }
    Ok(output)
}
