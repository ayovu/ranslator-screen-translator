//! Optional interaction modes beyond selection and Snapshot.
//!
//! Each mode owns one submodule: its settings (`Options`, stored under `"modes"` in the config)
//! and its handler for native messages whose `type` starts with the mode's id plus `_`, for
//! example `screen_translate_request`. Handlers run on the controller thread, so long work must
//! move to a worker thread and report back through the emitter.
use crate::config::Config;
use anyhow::Result;
use serde::{Deserialize, Serialize};
use serde_json::Value;
use std::sync::Arc;

pub mod dictate;
pub mod qr;
pub mod screen_translate;
pub mod visual_search;

/// Sends a JSON message to the native interface.
pub type Emitter = Arc<dyn Fn(Value) + Send + Sync>;

/// Mode ids as used by actions, shortcuts, CLI options and native messages.
pub const IDS: [&str; 3] = ["screen_translate", "visual_search", "dictate"];

#[derive(Clone, Debug, Default, Serialize, Deserialize)]
#[serde(default)]
pub struct Modes {
    pub screen_translate: screen_translate::Options,
    pub visual_search: visual_search::Options,
    pub dictate: dictate::Options,
}
impl Modes {
    pub fn enabled(&self, id: &str) -> bool {
        match id {
            "screen_translate" => self.screen_translate.enabled,
            "visual_search" => self.visual_search.enabled,
            "dictate" => self.dictate.enabled,
            _ => false,
        }
    }
    pub fn validate(&self) -> Result<()> {
        self.screen_translate.validate()?;
        self.visual_search.validate()?;
        self.dictate.validate()
    }
    /// Applies options a mode's own interface remembers outside Settings (`ui_state`
    /// {"modes": {<id>: {…}}}). Only the Search area toolbar's image search engine qualifies;
    /// other fields are ignored.
    pub fn apply_ui_state(&mut self, state: &Value) {
        self.visual_search.apply_ui_state(&state["visual_search"]);
    }
}

/// Context a mode handler receives with each native message.
pub struct Context<'a> {
    /// Saved settings, for OCR and mode options.
    pub config: &'a Config,
    /// Settings with the translation provider resolved for this session.
    pub resolved: &'a Config,
    pub emit: Emitter,
}

/// Routes a native message to its mode. Returns false when no mode claims the message type.
pub fn handle(context: &Context, message: &Value) -> bool {
    let kind = message["type"].as_str().unwrap_or("");
    if kind.starts_with("screen_translate_") {
        screen_translate::handle(context, message);
    } else if kind.starts_with("visual_search_") {
        visual_search::handle(context, message);
    } else if kind.starts_with("dictate_") {
        dictate::handle(context, message);
    } else {
        return false;
    }
    true
}
