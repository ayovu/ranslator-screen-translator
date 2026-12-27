//! The translation of one word: picked from a text, or saved before its translation was there. The
//! provider translates it as it does everything else; it is not recorded in the history, and only
//! remembered while Ranslator runs.
use crate::{config::Config, modes::Context, process::Cancellation, provider};
use anyhow::Result;
use serde_json::{Value, json};
use std::{
    collections::VecDeque,
    sync::{Arc, Mutex, atomic::Ordering},
    thread,
};

const REMEMBERED: usize = 64;

/// The word, its language and the language it is translated to. The languages may be empty or
/// `auto`.
type Question = [String; 3];
/// The translation, the language of the word and the language of the translation.
type Found = [String; 3];

struct Remembered {
    asked: Question,
    found: Found,
}
static MEMORY: Mutex<VecDeque<Remembered>> = Mutex::new(VecDeque::new());
/// The request that runs. Only the last word somebody chose is of interest.
static RUNNING: Mutex<Option<Cancellation>> = Mutex::new(None);

/// Forgets everything: the provider or the languages may have changed.
pub fn forget() {
    super::lock(&MEMORY).clear();
}

fn question(message: &Value) -> Question {
    ["term", "source", "target"].map(|name| message[name].as_str().unwrap_or("").trim().to_owned())
}

fn remembered(asked: &Question) -> Option<Found> {
    super::lock(&MEMORY)
        .iter()
        .find(|known| known.asked == *asked)
        .map(|known| known.found.clone())
}

fn translate(config: &Config, asked: &Question, cancel: &Cancellation) -> Result<Found> {
    let [term, source, target] = asked;
    let translation = provider::translate(config, term, Some(source), Some(target), cancel)?;
    let found = [
        translation.text.trim().to_owned(),
        translation.source,
        translation.target,
    ];
    let mut memory = super::lock(&MEMORY);
    memory.push_front(Remembered {
        asked: asked.clone(),
        found: found.clone(),
    });
    memory.truncate(REMEMBERED);
    Ok(found)
}

pub fn handle(context: &Context, message: &Value) {
    let asked = question(message);
    let id = message["id"].clone();
    let emit = context.emit.clone();
    let answer = {
        let (id, term) = (id.clone(), asked[0].clone());
        move |[translation, source, target]: &Found, problem: &str| {
            json!({"type": "vocab_translation", "id": id, "term": term, "translation": translation,
                "source": source, "target": target, "text": problem})
        }
    };
    if let Some(found) = remembered(&asked) {
        emit(answer(&found, ""));
        return;
    }
    let cancel = Cancellation::default();
    if let Some(before) = super::lock(&RUNNING).replace(cancel.clone()) {
        before.store(true, Ordering::Relaxed);
    }
    let config = context.resolved.clone();
    thread::spawn(move || {
        let nothing = [String::new(), asked[1].clone(), asked[2].clone()];
        emit(match translate(&config, &asked, &cancel) {
            Ok(found) => answer(&found, ""),
            // Another word was chosen in the meantime; nobody waits for an explanation.
            Err(_) if cancel.load(Ordering::Relaxed) => answer(&nothing, ""),
            Err(error) => answer(&nothing, &error.to_string()),
        });
        let mut running = super::lock(&RUNNING);
        if running
            .as_ref()
            .is_some_and(|last| Arc::ptr_eq(last, &cancel))
        {
            *running = None;
        }
    });
}

/// Finds the translation of a word that was saved before it arrived. `fill` gets what the word
/// lacks, as in `vocab_edit`. Nobody looks at the word any more, so a failure is not reported.
pub fn complete(context: &Context, message: &Value, fill: impl FnOnce(Value) + Send + 'static) {
    let asked = question(message);
    let config = context.resolved.clone();
    thread::spawn(move || {
        let found = remembered(&asked)
            .map_or_else(|| translate(&config, &asked, &Cancellation::default()), Ok);
        if let Ok([translation, source, target]) = found {
            fill(json!({"translation": translation, "source": source, "target": target}));
        }
    });
}
