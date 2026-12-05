use crate::{
    config::Config,
    process::{self, Cancellation},
};
use anyhow::{Context, Result, bail};
use serde::{Deserialize, Serialize};
use std::{
    collections::BTreeMap,
    path::{Path, PathBuf},
    process::Command,
    sync::atomic::{AtomicBool, Ordering},
    time::Duration,
};

#[derive(Clone, Debug, Serialize, Deserialize, PartialEq)]
pub struct Word {
    pub text: String,
    pub x: i32,
    pub y: i32,
    pub width: i32,
    pub height: i32,
    pub line: String,
}
pub fn parse_tsv(tsv: &str) -> Vec<Word> {
    parse_tsv_scored(tsv)
        .into_iter()
        .map(|(word, _)| word)
        .collect()
}
/// [`parse_tsv`] with each word's confidence (0–100), for merging several passes.
pub fn parse_tsv_scored(tsv: &str) -> Vec<(Word, f32)> {
    tsv.lines()
        .skip(1)
        .filter_map(|row| {
            let fields: Vec<_> = row.splitn(12, '\t').collect();
            if fields.len() != 12 || fields[0] != "5" || fields[11].trim().is_empty() {
                return None;
            }
            let confidence: f32 = fields[10].parse().ok()?;
            if confidence < 20.0 {
                return None;
            }
            let word = Word {
                text: fields[11].trim().into(),
                x: fields[6].parse().ok()?,
                y: fields[7].parse().ok()?,
                width: fields[8].parse().ok()?,
                height: fields[9].parse().ok()?,
                line: fields[1..5].join(":"),
            };
            (word.width > 0 && word.height > 0).then_some((word, confidence))
        })
        .collect()
}
pub fn data_dir(config: &Config) -> PathBuf {
    if !config.tessdata_dir.is_empty() {
        return config.tessdata_dir.clone().into();
    }
    bundled_data_dir()
}
fn bundled_data_dir() -> PathBuf {
    if let Some(path) = std::env::var_os("RANSLATOR_TESSDATA") {
        return path.into();
    }
    let exe = std::env::current_exe().unwrap_or_default();
    let prefix = exe
        .parent()
        .and_then(Path::parent)
        .unwrap_or(Path::new("/usr"));
    for candidate in [
        prefix.join("Resources/tessdata"),
        prefix.join("share/ranslator/tessdata"),
        PathBuf::from(env!("CARGO_MANIFEST_DIR")).join("assets/tessdata"),
        PathBuf::from("/usr/share/tessdata"),
    ] {
        if candidate.join("eng.traineddata").exists() {
            return candidate;
        }
    }
    prefix.join("share/ranslator/tessdata")
}

pub fn executable() -> PathBuf {
    let bundled = std::env::current_exe().ok().and_then(|exe| {
        exe.parent()?
            .parent()
            .map(|contents| contents.join("Helpers/tesseract"))
    });
    bundled
        .filter(|path| path.is_file())
        .unwrap_or_else(|| PathBuf::from("tesseract"))
}
/// Internal option: `ranslator --vision-ocr IMAGE LANGUAGES` prints Apple Vision results as TSV.
pub const VISION_OPTION: &str = "--vision-ocr";
/// With [`VISION_OPTION`], prepares Vision's recognition models without an image.
pub const WARM_UP_OPTION: &str = "--warm-up";

/// The engine Snapshot uses. Apple Vision exists only in macOS builds with the native layer;
/// other platforms keep Tesseract whatever a copied configuration requests.
pub fn engine(config: &Config) -> &'static str {
    if cfg!(all(target_os = "macos", not(core_only))) && config.ocr_engine != "tesseract" {
        "vision"
    } else {
        "tesseract"
    }
}

pub fn recognize(config: &Config, image: &Path, cancel: &Cancellation) -> Result<Vec<Word>> {
    Ok(recognize_scored(config, image, cancel)?
        .into_iter()
        .map(|(word, _)| word)
        .collect())
}

/// [`recognize`] with each word's confidence (0–100).
pub fn recognize_scored(
    config: &Config,
    image: &Path,
    cancel: &Cancellation,
) -> Result<Vec<(Word, f32)>> {
    let words = if engine(config) == "vision" {
        recognize_vision(config, image, cancel).map_err(|error| {
            if cancel.load(Ordering::Relaxed) {
                error
            } else {
                error.context(
                    "Apple Vision could not read this image. To use the bundled engine instead, \
                     choose Tesseract in Settings → Text recognition.",
                )
            }
        })?
    } else {
        recognize_tesseract_scored(config, image, cancel)?
    };
    if words.is_empty() {
        bail!("No readable text found. Try a closer screenshot or change the OCR language.");
    }
    Ok(words)
}

// A child process keeps the shared timeout and cancellation: Vision itself cannot be interrupted.
fn recognize_vision(
    config: &Config,
    image: &Path,
    cancel: &Cancellation,
) -> Result<Vec<(Word, f32)>> {
    let mut command = Command::new(std::env::current_exe()?);
    command
        .arg(VISION_OPTION)
        .arg(image)
        .arg(&config.ocr_languages);
    let output = process::run(
        &mut command,
        vec![],
        Duration::from_secs(config.timeout_seconds),
        cancel,
    )?;
    Ok(parse_tsv_scored(
        &String::from_utf8(output).context("OCR returned invalid UTF-8")?,
    ))
}

/// Vision compiles its accurate recognizer on first use for each app and macOS build, which
/// takes about a minute. Doing that in the background keeps the first Snapshot responsive.
/// Later warm-ups find the cache and finish in a fraction of a second.
pub fn warm_up(config: &Config) {
    static RUNNING: AtomicBool = AtomicBool::new(false);
    if engine(config) != "vision" || RUNNING.swap(true, Ordering::AcqRel) {
        return;
    }
    let languages = config.ocr_languages.clone();
    std::thread::spawn(move || {
        if let Ok(exe) = std::env::current_exe() {
            let mut command = Command::new(exe);
            command.args([VISION_OPTION, WARM_UP_OPTION]).arg(languages);
            let _ = process::run(
                &mut command,
                vec![],
                Duration::from_secs(300),
                &Default::default(),
            );
        }
        RUNNING.store(false, Ordering::Release);
    });
}

/// Reads several renderings of one image with the same size (Translate screen sends the screen
/// and a copy whose light-on-dark regions are turned into dark-on-light text) in parallel, and
/// keeps one word per place. The first image decides errors; extra passes are best effort.
/// Apple Vision reads light text by itself, so it only reads the first image.
pub fn recognize_passes(
    config: &Config,
    images: &[&Path],
    cancel: &Cancellation,
) -> Result<Vec<(Word, f32)>> {
    let Some(first) = images.first() else {
        bail!("No image to read.");
    };
    if images.len() == 1 || engine(config) == "vision" {
        return recognize_scored(config, first, cancel);
    }
    let results: Vec<_> = std::thread::scope(|scope| {
        let readers: Vec<_> = images
            .iter()
            .map(|image| scope.spawn(move || recognize_tesseract_scored(config, image, cancel)))
            .collect();
        readers
            .into_iter()
            .map(|reader| {
                reader
                    .join()
                    .unwrap_or_else(|_| Err(anyhow::anyhow!("OCR stopped unexpectedly.")))
            })
            .collect()
    });
    let mut passes = vec![];
    for (index, result) in results.into_iter().enumerate() {
        match result {
            Ok(words) => passes.push(words),
            Err(error) if index == 0 => return Err(error),
            Err(_) => passes.push(vec![]),
        }
    }
    let words = merge_passes(passes);
    if words.is_empty() {
        bail!("No readable text found. Try a closer screenshot or change the OCR language.");
    }
    Ok(words)
}

/// Whether two word boxes read the same place: they overlap by IoU, or one mostly contains
/// the other (a fragment of the same word).
fn same_place(a: &Word, b: &Word) -> bool {
    let width = (a.x + a.width).min(b.x + b.width) - a.x.max(b.x);
    let height = (a.y + a.height).min(b.y + b.height) - a.y.max(b.y);
    if width <= 0 || height <= 0 {
        return false;
    }
    let area = |w: &Word| f64::from(w.width) * f64::from(w.height);
    let common = f64::from(width) * f64::from(height);
    common / (area(a) + area(b) - common) >= 0.3 || common / area(a).min(area(b)) >= 0.6
}

/// Merges the words of several passes over one image without duplicates: across passes,
/// overlapping words keep the most credible reading (confidence, then length, since partial
/// reads of light-on-dark text are short fragments). Words within one pass are never dropped.
/// Words of later passes mark their pass in the page part of `line` (`"2:…"`).
pub fn merge_passes(passes: Vec<Vec<(Word, f32)>>) -> Vec<(Word, f32)> {
    let mut all = vec![];
    for (pass, words) in passes.into_iter().enumerate() {
        for (mut word, confidence) in words {
            let letters = word.text.chars().filter(|c| c.is_alphanumeric()).count();
            let score = confidence + 2.0 * letters.min(12) as f32;
            if pass > 0 {
                let rest = word.line.split_once(':').map_or("", |(_, rest)| rest);
                word.line = format!("{}:{rest}", pass + 1);
            }
            all.push((pass, word, confidence, score));
        }
    }
    let mut order: Vec<usize> = (0..all.len()).collect();
    order.sort_by(|&a, &b| all[b].3.total_cmp(&all[a].3).then(a.cmp(&b)));
    let mut kept = vec![false; all.len()];
    for index in order {
        let (pass, word, _, _) = &all[index];
        kept[index] = !all
            .iter()
            .zip(&kept)
            .any(|((other_pass, other, _, _), &k)| {
                k && other_pass != pass && same_place(word, other)
            });
    }
    all.into_iter()
        .zip(kept)
        .filter_map(|((_, word, confidence, _), keep)| keep.then_some((word, confidence)))
        .collect()
}

fn recognize_tesseract_scored(
    config: &Config,
    image: &Path,
    cancel: &Cancellation,
) -> Result<Vec<(Word, f32)>> {
    // A temporary view lets bundled, downloaded and system models work together.
    let data = tempfile::tempdir()?;
    for language in config.ocr_languages.split('+') {
        let source = model_path(config, language).with_context(|| {
            format!(
                "OCR model '{language}' is missing. Open Settings → Text recognition → Language packs."
            )
        })?;
        let target = data.path().join(format!("{language}.traineddata"));
        #[cfg(unix)]
        std::os::unix::fs::symlink(std::fs::canonicalize(source)?, target)?;
        #[cfg(not(unix))]
        std::fs::copy(source, target)?;
    }
    let mut command = Command::new(executable());
    command
        .arg(image)
        .arg("stdout")
        .arg("--tessdata-dir")
        .arg(data.path())
        .arg("-l")
        .arg(&config.ocr_languages)
        .args(["--psm", "11", "-c", "tessedit_create_tsv=1"])
        .env("OMP_THREAD_LIMIT", "2");
    let output = process::run(
        &mut command,
        vec![],
        Duration::from_secs(config.timeout_seconds),
        cancel,
    )?;
    let text = String::from_utf8(output).context("OCR returned invalid UTF-8")?;
    Ok(parse_tsv_scored(&text))
}

pub fn model_path(config: &Config, language: &str) -> Option<PathBuf> {
    if !model_code(language) {
        return None;
    }
    let name = format!("{language}.traineddata");
    model_directories(config)
        .into_iter()
        .map(|dir| dir.join(&name))
        .find(|path| path.is_file())
}

fn model_code(language: &str) -> bool {
    !language.is_empty()
        && language
            .chars()
            .all(|c| c.is_ascii_alphanumeric() || c == '_')
}

// Discovery and recognition must use exactly the same directories and precedence.
fn model_directories(config: &Config) -> Vec<PathBuf> {
    let mut directories = vec![];
    if !config.tessdata_dir.is_empty() {
        directories.push(PathBuf::from(&config.tessdata_dir));
    }
    directories.extend([crate::packs::directory(), bundled_data_dir()]);
    if let Some(prefix) = std::env::var_os("TESSDATA_PREFIX").filter(|p| !p.is_empty()) {
        directories.push(prefix.into());
    }
    directories.extend(
        [
            "/usr/share/tessdata",
            "/usr/share/tesseract-ocr/5/tessdata",
            "/usr/share/tesseract-ocr/4.00/tessdata",
            "/usr/local/share/tessdata",
            "/opt/homebrew/share/tessdata",
        ]
        .map(PathBuf::from),
    );
    let mut unique = Vec::new();
    for directory in directories {
        if !unique.contains(&directory) {
            unique.push(directory);
        }
    }
    unique
}

pub fn installed_models(config: &Config) -> BTreeMap<String, PathBuf> {
    let mut models = BTreeMap::new();
    for directory in model_directories(config) {
        let Ok(entries) = std::fs::read_dir(directory) else {
            continue;
        };
        for entry in entries.flatten() {
            let path = entry.path();
            if path
                .extension()
                .is_none_or(|extension| extension != "traineddata")
                || !path.is_file()
            {
                continue;
            }
            let Some(code) = path.file_stem().and_then(|name| name.to_str()) else {
                continue;
            };
            // Orientation/script detection is not a language recognizer.
            if model_code(code) && code != "osd" {
                models.entry(code.to_owned()).or_insert(path);
            }
        }
    }
    models
}

#[cfg(test)]
mod tests {
    use super::*;

    fn word(text: &str, x: i32, y: i32, width: i32, height: i32) -> Word {
        Word {
            text: text.into(),
            x,
            y,
            width,
            height,
            line: "1:1:1:1".into(),
        }
    }

    #[test]
    fn passes_merge_without_duplicates_and_fragments_lose_to_whole_words() {
        let screen = vec![
            (word("Wetter", 80, 120, 120, 30), 96.0),
            // Light-on-dark text read in pieces by the first pass.
            (word("Im", 80, 996, 17, 12), 96.0),
            (word("m", 153, 999, 11, 9), 95.0),
            // Overlapping words of one pass are both kept.
            (word("a", 400, 400, 20, 20), 90.0),
            (word("b", 405, 400, 20, 20), 90.0),
        ];
        let inverted = vec![
            (word("Wetter", 81, 121, 119, 29), 93.0),
            (word("Impressum", 80, 996, 86, 12), 94.0),
            (word("Tagesübersicht", 32, 20, 200, 30), 91.0),
        ];
        let merged = merge_passes(vec![screen, inverted]);
        let texts: Vec<_> = merged.iter().map(|(w, _)| w.text.as_str()).collect();
        assert_eq!(texts, ["Wetter", "a", "b", "Impressum", "Tagesübersicht"]);
        assert_eq!(merged[0].0.line, "1:1:1:1");
        assert_eq!(merged[3].0.line, "2:1:1:1");
        assert_eq!(merged[3].1, 94.0);
    }

    #[test]
    fn scored_tsv_keeps_confidence() {
        let tsv = "level\tpage_num\tblock_num\tpar_num\tline_num\tword_num\tleft\ttop\twidth\t\
                   height\tconf\ttext\n5\t1\t2\t1\t1\t1\t10\t20\t30\t12\t87.5\tHallo\n";
        let words = parse_tsv_scored(tsv);
        assert_eq!(words.len(), 1);
        assert_eq!(words[0].0.text, "Hallo");
        assert!((words[0].1 - 87.5).abs() < 0.01);
        assert_eq!(parse_tsv(tsv), vec![words[0].0.clone()]);
    }
}
