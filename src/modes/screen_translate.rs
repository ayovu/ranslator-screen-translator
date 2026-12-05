//! Lens-style translation of everything on the screen, painted over the original.
use super::Context;
use anyhow::Result;
use serde::{Deserialize, Serialize};
use serde_json::Value;

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Options {
    pub enabled: bool,
}
impl Default for Options {
    fn default() -> Self {
        Self { enabled: true }
    }
}
impl Options {
    pub fn validate(&self) -> Result<()> {
        Ok(())
    }
}

/// Handles native messages whose type starts with `screen_translate_`.
pub fn handle(context: &Context, message: &Value) {
    let _ = (context, message);
}
