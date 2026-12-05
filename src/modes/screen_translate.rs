//! Lens-style translation of everything on the screen, painted over the original.
//!
//! The native overlay sends `screen_translate_request` with a PNG of the frozen monitor. A worker
//! thread reads it with OCR, groups words into lines and blocks, detects each block's language,
//! and streams results back: `screen_translate_blocks` (geometry and source text), then one
//! `screen_translate_block` per finished block, then `screen_translate_done`. Failures before
//! any block exists produce `screen_translate_error`. `screen_translate_cancel` stops a session.
//! A request with `only` (block ids) retries those blocks of the same screen: it skips
//! `screen_translate_blocks` and streams just their results, then `screen_translate_done`.
use super::{Context, Emitter};
use crate::{config::Config, language, ocr, process::Cancellation, provider};
use anyhow::{Result, bail};
use serde::{Deserialize, Serialize};
use serde_json::{Value, json};
use std::{
    collections::{HashMap, VecDeque},
    path::PathBuf,
    sync::{
        Arc, Mutex,
        atomic::{AtomicBool, AtomicUsize, Ordering},
    },
};

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    pub enabled: bool,
    /// `"auto"` translates into the preferred language (the fallback language when the whole
    /// screen is already in it); any other value is a language code or name.
    pub target: String,
    /// Shows the original text in a bubble while the pointer rests on a block.
    pub show_original_on_hover: bool,
}
impl Default for Options {
    fn default() -> Self {
        Self {
            enabled: true,
            target: "auto".into(),
            show_original_on_hover: false,
        }
    }
}
impl Options {
    pub fn validate(&self) -> Result<()> {
        if self.target.trim().is_empty() || self.target.len() > 64 {
            bail!("Choose a target language for Translate screen.");
        }
        Ok(())
    }
}

/// A line of words in image pixels.
#[derive(Clone, Debug, PartialEq)]
pub struct Line {
    pub words: Vec<ocr::Word>,
    pub left: i32,
    pub top: i32,
    pub right: i32,
    pub bottom: i32,
}
impl Line {
    fn new(word: ocr::Word) -> Self {
        let mut line = Self {
            words: vec![],
            left: word.x,
            top: word.y,
            right: word.x + word.width,
            bottom: word.y + word.height,
        };
        line.words.push(word);
        line
    }
    fn push(&mut self, word: ocr::Word) {
        self.left = self.left.min(word.x);
        self.top = self.top.min(word.y);
        self.right = self.right.max(word.x + word.width);
        self.bottom = self.bottom.max(word.y + word.height);
        self.words.push(word);
    }
    /// Median word height: robust against tall brackets and short punctuation.
    pub fn height(&self) -> f64 {
        let mut heights: Vec<_> = self.words.iter().map(|w| w.height).collect();
        heights.sort_unstable();
        f64::from(heights[heights.len() / 2])
    }
    fn width(&self) -> f64 {
        f64::from(self.right - self.left)
    }
    pub fn text(&self) -> String {
        let words: Vec<_> = self.words.iter().map(|w| w.text.as_str()).collect();
        words.join(" ")
    }
    /// Estimated font size (em, in pixels) and baseline, from word boxes and the letters in
    /// them: a box spans cap/ascender (or x-height) to baseline, plus any descenders.
    pub fn metrics(&self) -> (f64, f64) {
        let mut sizes = vec![];
        let mut baselines = vec![];
        for word in &self.words {
            let letters: Vec<_> = word.text.chars().filter(|c| c.is_alphanumeric()).collect();
            if letters.is_empty() {
                continue;
            }
            let alphabetic = letters.iter().all(|c| {
                c.is_ascii_alphanumeric() || ('\u{00C0}'..='\u{04FF}').contains(c) // Latin, Greek, Cyrillic
            });
            let tall = letters
                .iter()
                .any(|c| c.is_uppercase() || c.is_numeric() || "bdfhkltбйё".contains(*c));
            let deep = letters.iter().any(|c| "gjpqyрудфцщ".contains(*c));
            let (top, bottom) = if alphabetic {
                (
                    if tall { 0.73 } else { 0.53 },
                    if deep { 0.22 } else { 0.0 },
                )
            } else {
                (0.88, 0.0)
            };
            let height = f64::from(word.height);
            let em = height / (top + bottom);
            sizes.push(em);
            baselines.push(f64::from(word.y) + height - bottom * em);
        }
        if sizes.is_empty() {
            let height = self.height();
            return (height, f64::from(self.bottom));
        }
        (median(sizes), median(baselines))
    }
}

fn median(mut values: Vec<f64>) -> f64 {
    values.sort_by(f64::total_cmp);
    values[values.len() / 2]
}

/// A paragraph-like group of lines translated as one unit.
#[derive(Clone, Debug)]
pub struct Block {
    pub lines: Vec<Line>,
}
impl Block {
    pub fn rect(&self) -> [i32; 4] {
        let left = self.lines.iter().map(|l| l.left).min().unwrap_or(0);
        let top = self.lines.iter().map(|l| l.top).min().unwrap_or(0);
        let right = self.lines.iter().map(|l| l.right).max().unwrap_or(0);
        let bottom = self.lines.iter().map(|l| l.bottom).max().unwrap_or(0);
        [left, top, right - left, bottom - top]
    }
    fn height(&self) -> f64 {
        let total: f64 = self.lines.iter().map(Line::height).sum();
        total / self.lines.len() as f64
    }
    /// Font size, first baseline and baseline-to-baseline distance (0 for one line), so the
    /// overlay can set the translation on the original's grid.
    pub fn typography(&self) -> (f64, f64, f64) {
        let metrics: Vec<_> = self.lines.iter().map(Line::metrics).collect();
        let size = median(metrics.iter().map(|m| m.0).collect());
        let pitch = if metrics.len() > 1 {
            median(metrics.windows(2).map(|w| w[1].1 - w[0].1).collect())
        } else {
            0.0
        };
        let round = |value: f64| (value * 10.0).round() / 10.0;
        (round(size), round(metrics[0].1), round(pitch.max(0.0)))
    }
    fn last(&self) -> &Line {
        self.lines.last().expect("a block has at least one line")
    }
    /// Ragged short lines (menus, lists, table cells) keep their breaks; prose is reflowed.
    pub fn list_like(&self) -> bool {
        let width = f64::from(self.rect()[2]);
        self.lines.len() > 1
            && (self.lines[..self.lines.len() - 1]
                .iter()
                .any(|line| line.width() < width * 0.7)
                || self.lines.iter().all(|line| line.words.len() <= 2))
    }
    pub fn text(&self) -> String {
        let list = self.list_like();
        let mut text = String::new();
        for line in &self.lines {
            let line = line.text();
            if text.is_empty() {
                text = line;
            } else if list {
                text.push('\n');
                text.push_str(&line);
            } else if text.ends_with('-')
                && !text.ends_with(" -")
                && line.chars().next().is_some_and(char::is_lowercase)
            {
                // A word hyphenated at the end of a printed line continues on the next.
                text.pop();
                text.push_str(&line);
            } else {
                text.push(' ');
                text.push_str(&line);
            }
        }
        text
    }
    pub fn align(&self) -> &'static str {
        if self.lines.len() < 2 {
            return "left";
        }
        let spread = |values: Vec<f64>| {
            let min = values.iter().copied().fold(f64::MAX, f64::min);
            let max = values.iter().copied().fold(f64::MIN, f64::max);
            max - min
        };
        let lefts = spread(self.lines.iter().map(|l| f64::from(l.left)).collect());
        let centers = spread(
            self.lines
                .iter()
                .map(|l| f64::from(l.left + l.right) / 2.0)
                .collect(),
        );
        if lefts > self.height() && centers < lefts / 3.0 {
            "center"
        } else {
            "left"
        }
    }
}

fn overlap(a: (i32, i32), b: (i32, i32)) -> i32 {
    (a.1.min(b.1) - a.0.max(b.0)).max(0)
}

/// Whether an OCR word is plausible text rather than noise from icons, photos or rules:
/// very low confidence anywhere, and short tokens that are either unsure or have jumbled case
/// ("gO", "Om" read from toolbar icons) are dropped. Short real words ("am", "OK") are read with
/// high confidence.
pub fn plausible(word: &ocr::Word, confidence: f32) -> bool {
    let letters: Vec<char> = word.text.chars().filter(|c| c.is_alphanumeric()).collect();
    let short = letters.len() <= 3;
    let jumbled = letters
        .windows(2)
        .any(|pair| pair[0].is_lowercase() && pair[1].is_uppercase());
    confidence >= 45.0 && !(short && (confidence < 75.0 || jumbled))
}

/// Groups OCR words into lines using geometry only: Tesseract's sparse-text mode splits one
/// visual line into several "lines", and merges unrelated columns less often than it splits.
pub fn group_lines(mut words: Vec<ocr::Word>) -> Vec<Line> {
    words.sort_by_key(|w| (w.x, w.y));
    let mut lines: Vec<Line> = vec![];
    for word in words {
        let height = f64::from(word.height);
        let mut best: Option<(usize, f64)> = None;
        for (index, line) in lines.iter().enumerate() {
            let last = line.words.last().expect("a line has words");
            let vertical = f64::from(overlap(
                (word.y, word.y + word.height),
                (last.y, last.y + last.height),
            ));
            let smaller = height.min(f64::from(last.height));
            let ratio = height.max(f64::from(last.height)) / smaller;
            let gap = f64::from(word.x - (last.x + last.width));
            let size = height.max(f64::from(last.height));
            // A word without ascenders or descenders ("am", "von") is about half as tall as
            // one with both ("Sprecher"), but lies entirely within its height.
            let similar = ratio <= 1.8 || (vertical >= smaller * 0.9 && ratio <= 2.6);
            if vertical >= smaller * 0.5 && similar && gap >= -size * 0.5 && gap <= size * 1.4 {
                let score = vertical / smaller - gap.max(0.0) / size;
                if best.is_none_or(|(_, s)| score > s) {
                    best = Some((index, score));
                }
            }
        }
        match best {
            Some((index, _)) => lines[index].push(word),
            None => lines.push(Line::new(word)),
        }
    }
    lines
}

/// Groups lines into paragraph-like blocks: close vertically, similar text height and sharing
/// horizontal extent (left-aligned, centred or overlapping).
pub fn group_blocks(mut lines: Vec<Line>) -> Vec<Block> {
    lines.sort_by_key(|l| (l.top, l.left));
    let mut blocks: Vec<Block> = vec![];
    for line in lines {
        let height = line.metrics().0;
        let mut best: Option<(usize, f64)> = None;
        for (index, block) in blocks.iter().enumerate() {
            let last = block.last();
            let last_height = last.metrics().0;
            let ratio = height.max(last_height) / height.min(last_height);
            let gap = f64::from(line.top - last.bottom);
            let size = height.max(last_height);
            let horizontal = f64::from(overlap((line.left, line.right), (last.left, last.right)));
            let aligned = f64::from((line.left - last.left).abs()) <= size * 1.5
                || f64::from(((line.left + line.right) - (last.left + last.right)).abs()) / 2.0
                    <= size * 1.5;
            // Headings are rarely less than 1.2x their body text; size estimates of one
            // paragraph's lines stay well within that.
            if ratio <= 1.17
                && gap >= -size * 0.4
                && gap <= size * 1.0
                && horizontal > 0.0
                && aligned
                // A line far wider than a single-line label is usually a separate element.
                && !(block.lines.len() == 1 && line.width() > last.width() * 4.0 && last.words.len() < 3)
            {
                let score = -gap.abs();
                if best.is_none_or(|(_, s)| score > s) {
                    best = Some((index, score));
                }
            }
        }
        match best {
            Some((index, _)) => blocks[index].lines.push(line),
            None => blocks.push(Block { lines: vec![line] }),
        }
    }
    blocks.retain(|block| block.text().chars().filter(|c| c.is_alphabetic()).count() >= 2);
    blocks.sort_by_key(|b| (b.rect()[1], b.rect()[0]));
    blocks
}

/// Detected language of a block, or `None` when the text is too short to tell.
pub fn detect(text: &str) -> Option<String> {
    let info = whatlang::detect(text)?;
    let letters = text.chars().filter(|c| c.is_alphabetic()).count();
    // Non-Latin scripts identify a language family well even in short text.
    let distinctive = !matches!(info.script(), whatlang::Script::Latin);
    (info.is_reliable() || letters >= 40 || (distinctive && letters >= 4))
        .then(|| language::normalize(info.lang().code()))
}

/// Whether a block needs a provider call. Short text without a reliable language is still
/// skipped when the best guess is the target: most such blocks are interface labels already in
/// the reader's language, and asking a provider to "translate" them only costs time and quota.
pub fn needs_translation(text: &str, source: Option<&str>, target: &str) -> bool {
    match source {
        Some(source) => source != target,
        // whatlang's confidence for short text is low anyway; below 0.15 its guess is noise
        // (it reads "Lieferinformationen" as Danish, "Settings" as Norwegian).
        None => whatlang::detect(text).is_none_or(|info| {
            language::normalize(info.lang().code()) != target || info.confidence() < 0.15
        }),
    }
}

/// The language the whole screen is translated into.
pub fn screen_target(
    option: &str,
    preferred: &str,
    fallback: &str,
    sources: &[Option<String>],
) -> String {
    if !option.trim().is_empty() && option != "auto" {
        return language::normalize(option);
    }
    let preferred = language::normalize(preferred);
    let known: Vec<_> = sources.iter().flatten().collect();
    if !known.is_empty() && known.iter().all(|source| **source == preferred) {
        language::normalize(fallback)
    } else {
        preferred
    }
}

/// Splits blocks into provider calls: same detected source, at most 12 blocks and 1800
/// characters. Blocks whose language is unknown go alone: a provider detects one language
/// per request, so a mixed batch of short Italian and Spanish labels comes back half
/// translated.
fn batches(items: &[(usize, String, Option<String>)]) -> Vec<Vec<usize>> {
    let mut groups: Vec<(Option<String>, Vec<usize>, usize)> = vec![];
    let mut done = vec![];
    for (position, (_, text, source)) in items.iter().enumerate() {
        if source.is_none() {
            done.push(vec![position]);
            continue;
        }
        let index = groups.iter().position(|(s, _, _)| s == source);
        let index = match index {
            Some(index) if groups[index].1.len() < 12 && groups[index].2 + text.len() <= 1800 => {
                index
            }
            Some(index) => {
                let (_, members, _) = groups.remove(index);
                done.push(members);
                groups.push((source.clone(), vec![], 0));
                groups.len() - 1
            }
            None => {
                groups.push((source.clone(), vec![], 0));
                groups.len() - 1
            }
        };
        groups[index].1.push(position);
        groups[index].2 += text.len();
    }
    done.extend(groups.into_iter().map(|(_, members, _)| members));
    done
}

/// Joins several blocks into one request with numbered markers.
pub fn pack(texts: &[&str]) -> String {
    texts
        .iter()
        .enumerate()
        .map(|(index, text)| format!("[{}] {}", index + 1, text))
        .collect::<Vec<_>>()
        .join("\n\n")
}

/// Recovers the blocks of [`pack`]; `None` when the provider lost or reordered a marker.
pub fn unpack(text: &str, count: usize) -> Option<Vec<String>> {
    let mut parts: Vec<String> = vec![];
    for line in text.lines() {
        let trimmed = line.trim_start();
        let marker = trimmed
            .strip_prefix('[')
            .and_then(|rest| rest.split_once(']'))
            .and_then(|(number, rest)| Some((number.trim().parse::<usize>().ok()?, rest)));
        match marker {
            Some((number, rest)) if number == parts.len() + 1 => parts.push(rest.trim().into()),
            Some(_) => return None,
            None if parts.is_empty() => {
                if !trimmed.is_empty() {
                    return None;
                }
            }
            None => {
                let part = parts.last_mut().expect("checked above");
                if !line.trim().is_empty() {
                    if !part.is_empty() {
                        part.push('\n');
                    }
                    part.push_str(line.trim());
                }
            }
        }
    }
    (parts.len() == count && parts.iter().all(|p| !p.is_empty())).then_some(parts)
}

fn same_text(a: &str, b: &str) -> bool {
    let normal = |s: &str| {
        s.chars()
            .filter(|c| c.is_alphanumeric())
            .flat_map(char::to_lowercase)
            .collect::<String>()
    };
    normal(a) == normal(b)
}

#[derive(Debug, Deserialize)]
struct Request {
    session: String,
    path: PathBuf,
    /// The same screen with its light-on-dark regions turned into dark text on white, read in
    /// a second OCR pass (Tesseract misses light text on dark backgrounds).
    #[serde(default)]
    dark_path: Option<PathBuf>,
    #[serde(default)]
    target: Option<String>,
    /// Retry: translate only these blocks of the same screen again. The overlay keeps the
    /// blocks it has, so their geometry is not sent again.
    #[serde(default)]
    only: Option<Vec<usize>>,
}

/// Whether block `id` goes to the provider: on a retry exactly the listed blocks, otherwise
/// those that `needs_translation`.
fn wanted(only: Option<&[usize]>, id: usize, needs: impl FnOnce() -> bool) -> bool {
    match only {
        Some(ids) => ids.contains(&id),
        None => needs(),
    }
}

#[derive(Default)]
struct Sessions {
    active: HashMap<String, Cancellation>,
    /// The last recognized screenshot, so changing the target language skips OCR.
    cache: Option<(PathBuf, Vec<Block>)>,
}

fn sessions() -> &'static Mutex<Sessions> {
    static SESSIONS: std::sync::OnceLock<Mutex<Sessions>> = std::sync::OnceLock::new();
    SESSIONS.get_or_init(Default::default)
}

/// Handles native messages whose type starts with `screen_translate_`.
pub fn handle(context: &Context, message: &Value) {
    match message["type"].as_str().unwrap_or("") {
        "screen_translate_request" => {
            let request: Request = match serde_json::from_value(message.clone()) {
                Ok(request) => request,
                Err(error) => {
                    (context.emit)(json!({"type":"screen_translate_error",
                        "session": message["session"], "text": error.to_string()}));
                    return;
                }
            };
            let cancel: Cancellation = Arc::new(AtomicBool::new(false));
            {
                let mut sessions = sessions().lock().expect("session lock");
                // One overlay at a time: a new screen replaces any earlier work.
                for (_, old) in sessions.active.drain() {
                    old.store(true, Ordering::Relaxed);
                }
                sessions
                    .active
                    .insert(request.session.clone(), cancel.clone());
            }
            let config = context.config.clone();
            let resolved = context.resolved.clone();
            let emit = context.emit.clone();
            std::thread::spawn(move || run(&config, &resolved, &request, &cancel, &emit));
        }
        "screen_translate_cancel" => {
            let session = message["session"].as_str().unwrap_or("");
            if let Some(cancel) = sessions()
                .lock()
                .expect("session lock")
                .active
                .remove(session)
            {
                cancel.store(true, Ordering::Relaxed);
            }
        }
        _ => (),
    }
}

fn run(
    config: &Config,
    resolved: &Config,
    request: &Request,
    cancel: &Cancellation,
    emit: &Emitter,
) {
    let send = |value: Value| {
        if !cancel.load(Ordering::Relaxed) {
            emit(value);
        }
    };
    match translate_screen(config, resolved, request, cancel, &send) {
        Ok(()) => {}
        Err(error) => send(
            json!({"type":"screen_translate_error", "session":request.session,
            "text":error.to_string()}),
        ),
    }
    let mut sessions = sessions().lock().expect("session lock");
    if sessions
        .active
        .get(&request.session)
        .is_some_and(|c| Arc::ptr_eq(c, cancel))
    {
        sessions.active.remove(&request.session);
    }
}

fn recognize(config: &Config, request: &Request, cancel: &Cancellation) -> Result<Vec<Block>> {
    let cached = sessions()
        .lock()
        .expect("session lock")
        .cache
        .as_ref()
        .filter(|(path, _)| *path == request.path)
        .map(|(_, blocks)| blocks.clone());
    if let Some(blocks) = cached {
        return Ok(blocks);
    }
    let mut images = vec![request.path.as_path()];
    images.extend(request.dark_path.as_deref().filter(|path| path.is_file()));
    let words = ocr::recognize_passes(config, &images, cancel)?
        .into_iter()
        .filter(|(word, confidence)| plausible(word, *confidence))
        .map(|(word, _)| word)
        .collect();
    let blocks = group_blocks(group_lines(words));
    if blocks.is_empty() {
        bail!("No readable text found. Try a closer screenshot or change the OCR language.");
    }
    sessions().lock().expect("session lock").cache = Some((request.path.clone(), blocks.clone()));
    Ok(blocks)
}

fn translate_screen(
    config: &Config,
    resolved: &Config,
    request: &Request,
    cancel: &Cancellation,
    send: &(dyn Fn(Value) + Sync),
) -> Result<()> {
    let started = std::time::Instant::now();
    let blocks = recognize(config, request, cancel)?;
    let ocr_ms = started.elapsed().as_millis();
    if cancel.load(Ordering::Relaxed) {
        bail!("Cancelled");
    }
    let texts: Vec<_> = blocks.iter().map(Block::text).collect();
    let sources: Vec<_> = texts.iter().map(|text| detect(text)).collect();
    let option = request
        .target
        .clone()
        .unwrap_or_else(|| config.modes.screen_translate.target.clone());
    let target = screen_target(
        &option,
        &config.preferred_language,
        &config.fallback_language,
        &sources,
    );
    let mut work = vec![];
    let mut described = vec![];
    let only = request.only.as_deref();
    for (id, block) in blocks.iter().enumerate() {
        let translate = wanted(only, id, || {
            needs_translation(&texts[id], sources[id].as_deref(), &target)
        });
        if translate {
            work.push((id, texts[id].clone(), sources[id].clone()));
        }
        let (size, baseline, pitch) = block.typography();
        described.push(json!({
            "id": id,
            "rect": block.rect(),
            "size": size,
            "baseline": baseline,
            "pitch": pitch,
            "lines": block.lines.iter().map(|l| [l.left, l.top, l.right - l.left, l.bottom - l.top]).collect::<Vec<_>>(),
            "text": texts[id],
            "source": sources[id].clone().unwrap_or_else(|| "auto".into()),
            "align": block.align(),
            "translate": translate,
        }));
    }
    if only.is_none() {
        send(
            json!({"type":"screen_translate_blocks", "session":request.session,
            "target":target, "blocks":described}),
        );
    }
    let unchanged = AtomicUsize::new(if only.is_some() {
        0
    } else {
        blocks.len() - work.len()
    });
    let translated = AtomicUsize::new(0);
    let failed = AtomicUsize::new(0);
    let queue = Mutex::new(batches(&work).into_iter().collect::<VecDeque<_>>());
    let finish = |id: usize, result: Result<provider::Translation>| match result {
        Ok(result) if same_text(&result.text, &texts[id]) => {
            unchanged.fetch_add(1, Ordering::Relaxed);
            send(
                json!({"type":"screen_translate_block", "session":request.session, "id":id,
                "unchanged":true, "source":result.source, "target":target}),
            );
        }
        Ok(result) => {
            translated.fetch_add(1, Ordering::Relaxed);
            send(
                json!({"type":"screen_translate_block", "session":request.session, "id":id,
                "text":result.text, "source":result.source, "target":target}),
            );
        }
        Err(error) => {
            failed.fetch_add(1, Ordering::Relaxed);
            send(
                json!({"type":"screen_translate_block", "session":request.session, "id":id,
                "error":error.to_string()}),
            );
        }
    };
    let first_error = Mutex::new(None::<String>);
    std::thread::scope(|scope| {
        for _ in 0..4 {
            scope.spawn(|| {
                loop {
                    if cancel.load(Ordering::Relaxed) {
                        return;
                    }
                    let Some(batch) = queue.lock().expect("queue lock").pop_front() else {
                        return;
                    };
                    let items: Vec<_> = batch.iter().map(|&i| &work[i]).collect();
                    let source = items[0].2.as_deref().unwrap_or("auto");
                    let call = |text: &str| {
                        provider::translate(resolved, text, Some(source), Some(&target), cancel)
                    };
                    if items.len() > 1 {
                        let packed =
                            pack(&items.iter().map(|(_, t, _)| t.as_str()).collect::<Vec<_>>());
                        if let Ok(result) = call(&packed)
                            && let Some(parts) = unpack(&result.text, items.len())
                        {
                            for ((id, _, _), part) in items.iter().zip(parts) {
                                let mut single = result.clone();
                                single.text = part;
                                finish(*id, Ok(single));
                            }
                            continue;
                        }
                    }
                    // A single block, or a batch whose markers the provider did not keep.
                    for (id, text, _) in items {
                        if cancel.load(Ordering::Relaxed) {
                            return;
                        }
                        let result = call(text);
                        if let Err(error) = &result {
                            first_error
                                .lock()
                                .expect("error lock")
                                .get_or_insert(error.to_string());
                        }
                        finish(*id, result);
                    }
                }
            });
        }
    });
    if cancel.load(Ordering::Relaxed) {
        bail!("Cancelled");
    }
    let failed = failed.into_inner();
    if failed > 0 && translated.load(Ordering::Relaxed) == 0 {
        bail!(
            first_error
                .into_inner()
                .expect("error lock")
                .unwrap_or_else(|| "Translation failed.".into())
        );
    }
    send(
        json!({"type":"screen_translate_done", "session":request.session,
        "translated":translated.into_inner(), "unchanged":unchanged.into_inner(), "failed":failed,
        "ocr_ms":ocr_ms, "translate_ms":started.elapsed().as_millis() - ocr_ms}),
    );
    Ok(())
}

#[cfg(test)]
mod tests {
    use super::*;

    fn word(text: &str, x: i32, y: i32, height: i32) -> ocr::Word {
        ocr::Word {
            text: text.into(),
            x,
            y,
            width: (text.chars().count() as i32) * height / 2,
            height,
            line: String::new(),
        }
    }

    /// Lays out a paragraph of words starting at (x, y) wrapped at `width`.
    fn paragraph(text: &str, x: i32, y: i32, width: i32, height: i32) -> Vec<ocr::Word> {
        let mut words = vec![];
        let (mut cx, mut cy) = (x, y);
        for token in text.split_whitespace() {
            let w = word(token, cx, cy, height);
            if cx > x && cx + w.width > x + width {
                cx = x;
                cy += height * 3 / 2;
            }
            let w = word(token, cx, cy, height);
            cx += w.width + height / 3;
            words.push(w);
        }
        words
    }

    #[test]
    fn words_group_into_lines_and_columns_stay_apart() {
        let mut words = paragraph("Hello there world", 10, 10, 1000, 20);
        words.extend(paragraph("Sidebar", 600, 12, 300, 20));
        let lines = group_lines(words);
        assert_eq!(lines.len(), 2);
        assert_eq!(lines[0].text(), "Hello there world");
        assert_eq!(lines[1].text(), "Sidebar");
    }

    #[test]
    fn short_lowercase_words_stay_on_the_line_of_taller_words() {
        // Tesseract boxes as read at 2x: "am" has neither ascender nor descender.
        let mut sprecher = word("Sprecher", 650, 708, 40);
        sprecher.width = 164;
        let mut am = word("am", 828, 716, 22);
        am.width = 54;
        let mut dienstag = word("Dienstag.", 900, 708, 40);
        dienstag.width = 170;
        let lines = group_lines(vec![sprecher, am, dienstag]);
        assert_eq!(lines.len(), 1);
        assert_eq!(lines[0].text(), "Sprecher am Dienstag.");
    }

    #[test]
    fn paragraphs_headings_and_columns_form_separate_blocks() {
        let mut words = paragraph("Welcome", 40, 20, 600, 40);
        words.extend(paragraph(
            "The quick brown fox jumps over the lazy dog and keeps running far away",
            40,
            90,
            400,
            18,
        ));
        words.extend(paragraph(
            "Der schnelle braune Fuchs springt über den faulen Hund",
            700,
            90,
            300,
            18,
        ));
        words.extend(paragraph("Second paragraph after a gap", 40, 260, 400, 18));
        let blocks = group_blocks(group_lines(words));
        let texts: Vec<_> = blocks.iter().map(Block::text).collect();
        assert_eq!(texts.len(), 4, "{texts:?}");
        assert_eq!(texts[0], "Welcome");
        assert!(texts[1].starts_with("The quick brown fox"));
        assert!(texts[1].ends_with("far away"));
        assert!(blocks[1].lines.len() > 1);
        assert!(texts[2].starts_with("Der schnelle"));
        assert_eq!(texts[3], "Second paragraph after a gap");
    }

    #[test]
    fn prose_is_reflowed_and_lists_keep_their_lines() {
        let mut words = paragraph("Breaking interna-", 0, 0, 1000, 20);
        words.extend(paragraph("tional news today", 0, 30, 1000, 20));
        let block = &group_blocks(group_lines(words))[0];
        assert_eq!(block.text(), "Breaking international news today");

        let mut menu = paragraph("Open file", 0, 0, 1000, 20);
        menu.extend(paragraph("Save everything you have", 0, 30, 1000, 20));
        menu.extend(paragraph("Quit", 0, 60, 1000, 20));
        let block = &group_blocks(group_lines(menu))[0];
        assert!(block.list_like());
        assert_eq!(block.text(), "Open file\nSave everything you have\nQuit");
    }

    #[test]
    fn centred_lines_are_reported_as_centred() {
        let mut words = paragraph("A centred title line here", 100, 0, 1000, 20);
        words.extend(paragraph("short", 200, 30, 1000, 20));
        let block = &group_blocks(group_lines(words))[0];
        assert_eq!(block.align(), "center");
    }

    #[test]
    fn typography_estimates_font_size_baseline_and_line_pitch() {
        // A 40 px font: "Hello" spans cap height (0.73 em), "gray" x-height plus descender.
        let words = vec![
            word("Hello", 0, 100, 29),
            word("gray", 100, 108, 30),
            word("Next", 0, 160, 29),
        ];
        let block = &group_blocks(group_lines(words))[0];
        let (size, baseline, pitch) = block.typography();
        assert!((size - 40.0).abs() < 1.5, "{size}");
        assert!((baseline - 129.0).abs() < 1.5, "{baseline}");
        assert!((pitch - 60.0).abs() < 1.5, "{pitch}");
    }

    #[test]
    fn noise_without_letters_is_dropped() {
        let words = vec![word("|", 0, 0, 20), word("—", 300, 300, 20)];
        assert!(group_blocks(group_lines(words)).is_empty());
    }

    #[test]
    fn languages_are_detected_per_block_and_short_text_stays_unknown() {
        assert_eq!(
            detect("Der schnelle braune Fuchs springt über den faulen Hund und läuft weg.")
                .as_deref(),
            Some("de")
        );
        assert_eq!(
            detect("Быстрая коричневая лиса прыгает через ленивую собаку.").as_deref(),
            Some("ru")
        );
        assert_eq!(detect("OK"), None);
    }

    #[test]
    fn blocks_in_the_target_language_are_not_sent() {
        assert!(!needs_translation("whatever", Some("en"), "en"));
        assert!(needs_translation("whatever", Some("de"), "en"));
        // Short labels: the unreliable best guess decides.
        assert!(!needs_translation("Weather and markets", None, "en"));
        assert!(needs_translation("Wetter und Märkte", None, "en"));
        // A long compound with a wild guess is sent; the provider decides.
        assert!(needs_translation("Lieferinformationen", None, "en"));
        assert!(needs_translation("Lieferinformationen", None, "da"));
    }

    #[test]
    fn icon_noise_is_dropped_but_short_real_words_stay() {
        let w = |text: &str| word(text, 0, 0, 20);
        assert!(!plausible(&w("Om"), 59.6));
        assert!(!plausible(&w("gO"), 93.0));
        assert!(!plausible(&w("S"), 24.3));
        assert!(!plausible(&w("Lieferung"), 30.0));
        assert!(plausible(&w("am"), 95.7));
        assert!(plausible(&w("OK"), 91.0));
        assert!(plausible(&w("Datenschutz"), 62.0));
    }

    #[test]
    fn a_heading_stays_apart_from_its_paragraph() {
        let mut words = paragraph("Notas del desarrollador", 40, 40, 1000, 24);
        words.extend(paragraph(
            "La nueva versión mejora el rendimiento y corrige varios errores.",
            40,
            80,
            1000,
            20,
        ));
        let blocks = group_blocks(group_lines(words));
        assert_eq!(
            blocks.len(),
            2,
            "{:?}",
            blocks.iter().map(Block::text).collect::<Vec<_>>()
        );
    }

    #[test]
    fn screen_target_follows_preferred_and_fallback_rule() {
        let de = Some("de".to_owned());
        let en = Some("en".to_owned());
        assert_eq!(
            screen_target("auto", "en", "es", &[de.clone(), en.clone()]),
            "en"
        );
        assert_eq!(screen_target("auto", "en", "es", &[en.clone(), None]), "es");
        assert_eq!(screen_target("auto", "en", "es", &[None]), "en");
        assert_eq!(screen_target("Russian", "en", "es", &[en]), "ru");
    }

    #[test]
    fn batches_respect_source_and_size_limits() {
        let mut items = vec![];
        for id in 0..15 {
            items.push((id, "short".to_owned(), Some("de".to_owned())));
        }
        items.push((15, "x".repeat(1700), Some("de".to_owned())));
        items.push((16, "kurz".to_owned(), None));
        items.push((17, "Oggi in evidenza".to_owned(), None));
        let batches = batches(&items);
        // Unknown languages are never packed together.
        for batch in &batches {
            assert!(batch.len() == 1 || batch.iter().all(|&i| items[i].2.is_some()));
        }
        assert!(batches.iter().all(|b| b.len() <= 12));
        for batch in &batches {
            let sources: Vec<_> = batch.iter().map(|&i| &items[i].2).collect();
            assert!(sources.windows(2).all(|w| w[0] == w[1]));
            let size: usize = batch.iter().map(|&i| items[i].1.len()).sum();
            assert!(size <= 1800 || batch.len() == 1);
        }
        let mut all: Vec<_> = batches.concat();
        all.sort_unstable();
        assert_eq!(all, (0..18).collect::<Vec<_>>());
    }

    #[test]
    fn packed_batches_round_trip_and_damage_is_detected() {
        let packed = pack(&["Hallo Welt", "Datei\nÖffnen"]);
        assert_eq!(packed, "[1] Hallo Welt\n\n[2] Datei\nÖffnen");
        assert_eq!(
            unpack("[1] Hello world\n\n[2] File\nOpen", 2).unwrap(),
            vec!["Hello world".to_owned(), "File\nOpen".to_owned()]
        );
        assert!(unpack("[1] Hello world [2] File", 2).is_none());
        assert!(unpack("Here is the translation:\n[1] a\n[2] b", 2).is_none());
        assert!(unpack("[2] a\n[1] b", 2).is_none());
    }

    #[test]
    fn cancelled_session_emits_nothing() {
        let cancel: Cancellation = Arc::new(AtomicBool::new(true));
        let sent = Arc::new(Mutex::new(vec![]));
        let record = sent.clone();
        let emit: Emitter = Arc::new(move |value| record.lock().unwrap().push(value));
        let request = Request {
            session: "s".into(),
            path: "/nonexistent.png".into(),
            dark_path: None,
            target: None,
            only: None,
        };
        run(
            &Config::default(),
            &Config::default(),
            &request,
            &cancel,
            &emit,
        );
        assert!(sent.lock().unwrap().is_empty());
    }

    /// Records a whole session against a synthetic image for the native replay probe:
    /// `RANSLATOR_SCREEN_TRANSLATE_IMAGE=in.png RANSLATOR_SCREEN_TRANSLATE_RECORD=out.json
    /// RANSLATOR_TEST_PROVIDER=ollama cargo test --lib records_a_session -- --ignored`
    /// (optional: RANSLATOR_TEST_MODEL, RANSLATOR_TEST_TESSDATA, RANSLATOR_TEST_TARGET).
    #[test]
    #[ignore = "needs Tesseract models, a translation provider and a synthetic image"]
    fn records_a_session_for_the_native_replay_probe() {
        let variable = |name: &str| std::env::var(name).unwrap_or_default();
        let mut config = Config {
            provider: variable("RANSLATOR_TEST_PROVIDER"),
            model: variable("RANSLATOR_TEST_MODEL"),
            cli_program: variable("RANSLATOR_TEST_CLI"),
            tessdata_dir: variable("RANSLATOR_TEST_TESSDATA"),
            ocr_languages: Some(variable("RANSLATOR_TEST_OCR"))
                .filter(|l| !l.is_empty())
                .unwrap_or_else(|| "eng+deu+rus".into()),
            timeout_seconds: 120,
            ..Config::default()
        };
        if !variable("RANSLATOR_TEST_PREFERRED").is_empty() {
            config.preferred_language = variable("RANSLATOR_TEST_PREFERRED");
        }
        let sent = Arc::new(Mutex::new(vec![]));
        let record = sent.clone();
        let emit: Emitter = Arc::new(move |value| record.lock().unwrap().push(value));
        let request = Request {
            session: "recorded".into(),
            path: variable("RANSLATOR_SCREEN_TRANSLATE_IMAGE").into(),
            dark_path: Some(variable("RANSLATOR_SCREEN_TRANSLATE_DARK_IMAGE"))
                .filter(|path| !path.is_empty())
                .map(Into::into),
            target: Some(variable("RANSLATOR_TEST_TARGET")).filter(|t| !t.is_empty()),
            only: None,
        };
        let started = std::time::Instant::now();
        run(&config, &config, &request, &Arc::default(), &emit);
        eprintln!("session took {:?}", started.elapsed());
        let messages = sent.lock().unwrap().clone();
        std::fs::write(
            variable("RANSLATOR_SCREEN_TRANSLATE_RECORD"),
            serde_json::to_string_pretty(&messages).unwrap(),
        )
        .unwrap();
        assert!(
            messages
                .iter()
                .any(|m| m["type"] == "screen_translate_done"),
            "{messages:#?}"
        );
    }

    #[test]
    fn options_default_to_automatic_target() {
        let options: Options = serde_json::from_value(json!({"enabled": false})).unwrap();
        assert!(!options.enabled);
        assert_eq!(options.target, "auto");
        assert!(options.validate().is_ok());
    }

    #[test]
    fn a_retry_translates_only_the_listed_blocks() {
        let request: Request = serde_json::from_value(json!({
            "session": "s", "path": "/tmp/screen.png", "target": "es", "only": [3, 5]
        }))
        .unwrap();
        let only = request.only.as_deref();
        // Listed blocks go even when they look translated already; the rest stay as they are.
        assert!(wanted(only, 3, || false));
        assert!(!wanted(only, 4, || true));
        let first: Request =
            serde_json::from_value(json!({"session": "s", "path": "/tmp/screen.png"})).unwrap();
        assert!(first.only.is_none());
        assert!(wanted(None, 4, || true));
        assert!(!wanted(None, 4, || false));
    }
}
