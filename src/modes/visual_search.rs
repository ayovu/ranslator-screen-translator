//! Circle to Search-style: select an area of the screen and search it on the web.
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

/// Handles native messages whose type starts with `visual_search_`.
pub fn handle(context: &Context, message: &Value) {
    let _ = (context, message);
}
