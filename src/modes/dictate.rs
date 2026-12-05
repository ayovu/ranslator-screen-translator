//! Speech-to-text input for the translator.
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

/// Handles native messages whose type starts with `dictate_`.
pub fn handle(context: &Context, message: &Value) {
    let _ = (context, message);
}
