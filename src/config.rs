use crate::secrets::{SecretStorage, SecretStore};
use anyhow::{Context, Result, bail};
use serde::{Deserialize, Serialize};
use std::{
    collections::BTreeMap,
    fmt, fs,
    io::Write,
    path::{Path, PathBuf},
};
use zeroize::Zeroizing;

fn redacted(secret: &str) -> &'static str {
    if secret.is_empty() { "" } else { "<redacted>" }
}

/// Remember engine-specific settings without changing the active fields used by providers.
#[derive(Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct ProviderProfile {
    pub endpoint: String,
    pub model: String,
    pub api_key: String,
    pub api_key_storage: SecretStorage,
    pub api_key_env: String,
    pub cli_program: String,
    pub cli_args: Vec<String>,
    pub cli_free_only: bool,
    pub timeout_seconds: u64,
    /// DeepL formality preference: empty (default), `prefer_more` or `prefer_less`.
    pub formality: String,
    /// Optional contact address MyMemory accepts (`de=`) to raise its free daily quota.
    pub email: String,
}
impl fmt::Debug for ProviderProfile {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("ProviderProfile")
            .field("endpoint", &self.endpoint)
            .field("model", &self.model)
            .field("api_key", &redacted(&self.api_key))
            .field("api_key_storage", &self.api_key_storage)
            .field("api_key_env", &self.api_key_env)
            .field("cli_program", &self.cli_program)
            .field("cli_args", &self.cli_args)
            .field("cli_free_only", &self.cli_free_only)
            .field("timeout_seconds", &self.timeout_seconds)
            .field("formality", &self.formality)
            .field("email", &self.email)
            .finish()
    }
}
impl ProviderProfile {
    pub fn effective_api_key_storage(&self) -> SecretStorage {
        if !self.api_key.is_empty() {
            SecretStorage::Plaintext
        } else {
            self.api_key_storage
        }
    }
}
impl Default for ProviderProfile {
    fn default() -> Self {
        Self {
            endpoint: String::new(),
            model: String::new(),
            api_key: String::new(),
            api_key_storage: SecretStorage::None,
            api_key_env: "RANSLATOR_API_KEY".into(),
            cli_program: String::new(),
            cli_args: vec![],
            cli_free_only: true,
            timeout_seconds: 90,
            formality: String::new(),
            email: String::new(),
        }
    }
}

#[derive(Clone, Debug, Serialize, Deserialize)]
#[serde(default)]
pub struct Binding {
    pub sequence: String,
    pub taps: u8,
}
impl Default for Binding {
    fn default() -> Self {
        Self {
            sequence: "Ctrl+Alt+R".into(),
            taps: 1,
        }
    }
}
/// Number of shortcut actions returned by [`Config::bindings`].
pub const BINDING_COUNT: usize = 11;
/// How many recent target languages the translator offers as one-click chips.
pub const RECENT_TARGETS: usize = 3;
/// The longest wait of Translate next selection that Settings offers; 0 means no limit.
pub const MAX_SELECT_TIMEOUT_SECONDS: u64 = 60;
fn already_welcomed() -> bool {
    true
}

#[derive(Clone, Serialize, Deserialize)]
#[serde(default)]
pub struct Config {
    pub provider_profiles: BTreeMap<String, ProviderProfile>,
    pub preferred_language: String,
    pub fallback_language: String,
    pub provider: String,
    pub endpoint: String,
    pub model: String,
    pub api_key: String,
    pub api_key_storage: SecretStorage,
    pub api_key_env: String,
    pub cli_program: String,
    pub cli_args: Vec<String>,
    pub cli_runtime: String,
    pub cli_free_only: bool,
    pub popup_mode: bool,
    /// Translates the full translator's text shortly after typing stops.
    pub translate_as_you_type: bool,
    pub snapshot_copy_text: bool,
    pub timeout_seconds: u64,
    /// Translates the text that is already selected. An empty sequence disables it.
    pub translate_selection: Binding,
    pub once: Binding,
    pub continuous: Binding,
    pub snapshot: Binding,
    /// Translates everything on the screen in place (Lens-style). Empty disables the shortcut.
    pub screen_translate: Binding,
    /// Selects an area and searches it on the web (Circle to Search-style). Empty disables it.
    pub visual_search: Binding,
    /// Starts or stops dictation into the translator. Empty disables the shortcut.
    pub dictate: Binding,
    /// Shows or hides the full translator, like a click on the tray icon. Unbound by default.
    pub show_window: Binding,
    /// Translates the clipboard in the full translator. Unbound by default.
    pub translate_clipboard: Binding,
    /// Opens a field to type a word in: how it sounds, its transcription and its translation.
    pub look_up_word: Binding,
    /// Finds the QR codes on the screen; part of `visual_search`. Empty disables the shortcut.
    pub scan_qr: Binding,
    /// Which optional modes are offered, and their mode-specific settings.
    pub modes: crate::modes::Modes,
    /// Translation history kept on this computer; see [`crate::history`].
    pub history: crate::history::Options,
    /// Dictionary card for single words; see [`crate::dictionary`].
    pub dictionary: crate::dictionary::Options,
    /// Listening to words, transcriptions and the pronunciation check; see [`crate::pronounce`].
    pub pronunciation: crate::pronounce::Options,
    /// Saved words; see [`crate::vocab`]. The connection to a server is kept apart from this file.
    pub vocabulary: crate::vocab::Options,
    /// Proxy and network routing settings; see [`crate::network`].
    pub network: crate::network::NetworkConfig,
    /// Quietly check GitHub Releases at most once a day for newer versions.
    pub check_updates: bool,
    pub tap_window_ms: u64,
    pub selection_delay_ms: u64,
    /// How long Translate next selection waits for a selection before it stops; 0 waits until
    /// it is turned off.
    pub select_timeout_seconds: u64,
    pub watch_clipboard: bool,
    pub ocr_languages: String,
    /// `auto` uses Apple Vision on macOS and Tesseract elsewhere.
    pub ocr_engine: String,
    pub tessdata_dir: String,
    pub capture_mode: String,
    pub appearance: String,
    /// Interface language: `system`, or a locale code such as `ru`. Applied at startup.
    pub ui_language: String,
    pub reduce_transparency: bool,
    pub reduce_motion: bool,
    /// DeepL formality preference: empty (default), `prefer_more` or `prefer_less`.
    pub formality: String,
    /// Optional contact address sent to MyMemory (`de=`) to raise its free daily quota.
    /// Empty by default; only the MyMemory provider sends it.
    pub email: String,
    /// How long Ollama keeps the translation model loaded after a request: `5m`, `30m`
    /// (default), `2h`, or `quit` (until Ranslator quits). See `provider::KEEP_ALIVE`.
    pub ollama_keep_alive: String,
    /// The first-run welcome card was dismissed. A new installation (no settings file) starts
    /// with `false`; a settings file written before this field existed belongs to someone who
    /// already uses the app, so a missing field reads as `true`.
    #[serde(default = "already_welcomed")]
    pub welcome_shown: bool,
    /// The target language last chosen by hand (`auto` when Auto was chosen). New selections
    /// translate into it instead of resetting to Auto.
    pub last_target: String,
    /// Up to [`RECENT_TARGETS`] hand-chosen target languages for the one-click chips.
    pub recent_targets: Vec<String>,
    /// Replaces built-in service URLs (`ollama`, `google`, `yandex`, `mymemory`) for tests. Never read
    /// from or written to settings, so stale saved URLs cannot redirect these services.
    #[serde(skip)]
    pub service_endpoints: BTreeMap<String, String>,
    /// Set by `provider::resolve_auto`: the provider was chosen by Automatic mode, which may
    /// fall back to the next engine in its chain. Never saved.
    #[serde(skip)]
    pub automatic: bool,
}
impl fmt::Debug for Config {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        f.debug_struct("Config")
            .field("provider", &self.provider)
            .field("endpoint", &self.endpoint)
            .field("model", &self.model)
            .field("api_key", &redacted(&self.api_key))
            .field("api_key_storage", &self.api_key_storage)
            .field("api_key_env", &self.api_key_env)
            .field("provider_profiles", &self.provider_profiles)
            .field("network", &self.network)
            .field("preferred_language", &self.preferred_language)
            .field("fallback_language", &self.fallback_language)
            .finish_non_exhaustive()
    }
}
impl Default for Config {
    fn default() -> Self {
        Self {
            provider_profiles: BTreeMap::new(),
            preferred_language: "en".into(),
            fallback_language: "es".into(),
            provider: "auto".into(),
            endpoint: String::new(),
            model: String::new(),
            api_key: String::new(),
            api_key_storage: SecretStorage::None,
            api_key_env: "RANSLATOR_API_KEY".into(),
            cli_program: String::new(),
            cli_args: vec![],
            cli_runtime: "custom".into(),
            cli_free_only: true,
            popup_mode: true,
            translate_as_you_type: true,
            snapshot_copy_text: false,
            timeout_seconds: 90,
            translate_selection: Binding {
                sequence: "Alt+Shift+C".into(),
                taps: 1,
            },
            once: Binding::default(),
            continuous: Binding {
                sequence: "Ctrl+Alt+Y".into(),
                taps: 1,
            },
            snapshot: Binding {
                sequence: "Ctrl+Alt+O".into(),
                taps: 1,
            },
            screen_translate: Binding {
                sequence: "Ctrl+Alt+E".into(),
                taps: 1,
            },
            visual_search: Binding {
                sequence: "Ctrl+Alt+F".into(),
                taps: 1,
            },
            dictate: Binding {
                sequence: String::new(),
                taps: 1,
            },
            show_window: Binding {
                sequence: String::new(),
                taps: 1,
            },
            translate_clipboard: Binding {
                sequence: String::new(),
                taps: 1,
            },
            look_up_word: Binding {
                sequence: "Ctrl+Alt+W".into(),
                taps: 1,
            },
            scan_qr: Binding {
                sequence: "Ctrl+Alt+Q".into(),
                taps: 1,
            },
            modes: crate::modes::Modes::default(),
            history: crate::history::Options::default(),
            dictionary: crate::dictionary::Options::default(),
            pronunciation: crate::pronounce::Options::default(),
            vocabulary: crate::vocab::Options::default(),
            network: crate::network::NetworkConfig::default(),
            check_updates: true,
            tap_window_ms: 450,
            selection_delay_ms: 500,
            select_timeout_seconds: 5,
            watch_clipboard: false,
            ocr_languages: "eng".into(),
            ocr_engine: "auto".into(),
            tessdata_dir: String::new(),
            capture_mode: "auto".into(),
            appearance: "system".into(),
            ui_language: "system".into(),
            reduce_transparency: false,
            reduce_motion: false,
            formality: String::new(),
            email: String::new(),
            ollama_keep_alive: "30m".into(),
            welcome_shown: false,
            last_target: "auto".into(),
            recent_targets: vec![],
            service_endpoints: BTreeMap::new(),
            automatic: false,
        }
    }
}
impl Config {
    pub fn path() -> PathBuf {
        if let Some(path) = std::env::var_os("RANSLATOR_CONFIG") {
            return path.into();
        }
        let base = std::env::var_os("XDG_CONFIG_HOME")
            .map(PathBuf::from)
            .unwrap_or_else(|| {
                let home = PathBuf::from(std::env::var_os("HOME").unwrap_or_default());
                if cfg!(target_os = "macos") {
                    home.join("Library/Application Support")
                } else {
                    home.join(".config")
                }
            });
        base.join("ranslator/config.json")
    }
    pub fn load() -> Result<Self> {
        Self::load_from(&Self::path())
    }
    /// Loads the settings file at `path`; a missing file gives the defaults.
    pub fn load_from(path: &Path) -> Result<Self> {
        if !path.exists() {
            return Ok(Self::default());
        }
        let mut config: Self = serde_json::from_slice(&fs::read(path)?)
            .context("Invalid settings JSON; original file was preserved")?;
        config.adopt_new_bindings();
        config.sanitize_ui_state();
        config.validate()?;
        Ok(config)
    }
    /// Remembered interface state is advisory: drop anything that is not a short language tag
    /// instead of refusing to start.
    pub fn sanitize_ui_state(&mut self) {
        let tag = |code: &str| {
            !code.is_empty()
                && code.len() <= 32
                && code
                    .chars()
                    .all(|c| c.is_ascii_alphanumeric() || c == '-' || c == '_')
        };
        if !tag(&self.last_target) {
            self.last_target = "auto".into();
        }
        let mut seen = std::collections::HashSet::new();
        self.recent_targets
            .retain(|code| code != "auto" && tag(code) && seen.insert(code.to_lowercase()));
        self.recent_targets.truncate(RECENT_TARGETS);
    }
    /// Applies remembered interface state sent by the native UI (`ui_state` message): the
    /// welcome card, the target languages and the Search area toolbar's image search engine
    /// (see [`crate::modes::Modes::apply_ui_state`]). Only these fields change, so running work
    /// and shortcuts are left alone.
    pub fn apply_ui_state(&mut self, state: &serde_json::Value) {
        if let Some(shown) = state["welcome_shown"].as_bool() {
            self.welcome_shown = shown;
        }
        self.modes.apply_ui_state(&state["modes"]);
        if let Some(target) = state["last_target"].as_str() {
            self.last_target = target.into();
        }
        if let Some(recent) = state["recent_targets"].as_array() {
            self.recent_targets = recent
                .iter()
                .filter_map(|code| code.as_str().map(String::from))
                .collect();
        }
        self.sanitize_ui_state();
    }
    /// Settings saved before an optional action existed receive its default chord. When another
    /// action already uses that chord, the newer action is disabled rather than failing to load.
    pub fn adopt_new_bindings(&mut self) {
        let chord = |binding: &Binding| {
            crate::state::canonical_modifier(&binding.sequence)
                .unwrap_or_else(|| binding.sequence.to_lowercase().replace(' ', ""))
        };
        // Older actions win; each optional action is checked against everything before it.
        let ids: Vec<&'static str> = self.bindings().iter().map(|(id, _)| *id).collect();
        for (index, id) in ids.iter().enumerate() {
            if !Self::added_later(id) {
                continue;
            }
            let bindings = self.bindings();
            let current = chord(bindings[index].1);
            let taken = !bindings[index].1.sequence.trim().is_empty()
                && bindings
                    .iter()
                    .enumerate()
                    .any(|(other, (other_id, binding))| {
                        other != index
                            && (!Self::added_later(other_id) || other < index)
                            && !binding.sequence.trim().is_empty()
                            && chord(binding) == current
                    });
            if taken {
                self.binding_mut(id).sequence.clear();
            }
        }
    }
    /// Every action may have an empty sequence, which leaves it unbound.
    pub fn optional_binding(id: &str) -> bool {
        matches!(
            id,
            "once"
                | "continuous"
                | "snapshot"
                | "translate_selection"
                | "screen_translate"
                | "visual_search"
                | "dictate"
                | "show_window"
                | "translate_clipboard"
                | "look_up_word"
                | "scan_qr"
        )
    }
    /// Actions added after the first release; older settings files may lack them.
    fn added_later(id: &str) -> bool {
        !matches!(id, "once" | "continuous" | "snapshot")
    }
    /// Whether an action's shortcut is in use: it has a sequence, and it is not an optional mode
    /// that is turned off. Shortcut backends skip inactive actions, so a turned-off mode's chord
    /// stays free for other applications and may be reused by another action.
    pub fn binding_active(&self, id: &str) -> bool {
        // The QR scan belongs to Search area and is on and off with it.
        let mode = if id == "scan_qr" { "visual_search" } else { id };
        self.bindings().iter().any(|(other, binding)| {
            *other == id
                && !binding.sequence.trim().is_empty()
                && (!crate::modes::IDS.contains(&mode) || self.modes.enabled(mode))
        })
    }
    fn binding_mut(&mut self, id: &str) -> &mut Binding {
        match id {
            "once" => &mut self.once,
            "continuous" => &mut self.continuous,
            "snapshot" => &mut self.snapshot,
            "translate_selection" => &mut self.translate_selection,
            "screen_translate" => &mut self.screen_translate,
            "visual_search" => &mut self.visual_search,
            "show_window" => &mut self.show_window,
            "translate_clipboard" => &mut self.translate_clipboard,
            "look_up_word" => &mut self.look_up_word,
            "scan_qr" => &mut self.scan_qr,
            _ => &mut self.dictate,
        }
    }
    /// Shortcut actions with the IDs every shortcut backend uses. The position indexes the
    /// controller's tap counters; the settings dialog orders its rows separately. New actions are
    /// appended so existing positions stay stable.
    pub fn bindings(&self) -> [(&'static str, &Binding); BINDING_COUNT] {
        [
            ("once", &self.once),
            ("continuous", &self.continuous),
            ("snapshot", &self.snapshot),
            ("translate_selection", &self.translate_selection),
            ("screen_translate", &self.screen_translate),
            ("visual_search", &self.visual_search),
            ("dictate", &self.dictate),
            ("show_window", &self.show_window),
            ("translate_clipboard", &self.translate_clipboard),
            ("look_up_word", &self.look_up_word),
            ("scan_qr", &self.scan_qr),
        ]
    }
    pub fn validate(&self) -> Result<()> {
        if !["custom", "codex", "claude", "opencode", "antigravity"]
            .contains(&self.cli_runtime.as_str())
        {
            bail!("Choose a supported CLI runtime or Custom command.");
        }
        if self.ui_language != "system"
            && (self.ui_language.is_empty()
                || self.ui_language.len() > 16
                || !self
                    .ui_language
                    .chars()
                    .all(|c| c.is_ascii_alphanumeric() || c == '_' || c == '-'))
        {
            bail!("Choose System or an installed interface language.");
        }
        if !["system", "light", "dark"].contains(&self.appearance.as_str()) {
            bail!("Choose System, Light, or Dark appearance.");
        }
        if !["auto", "desktop", "region", "picker"].contains(&self.capture_mode.as_str()) {
            bail!("Choose a supported screenshot mode.");
        }
        if !["auto", "vision", "tesseract"].contains(&self.ocr_engine.as_str()) {
            bail!("Choose Apple Vision or Tesseract for screen text recognition.");
        }
        for lang in [&self.preferred_language, &self.fallback_language] {
            if lang.trim().is_empty() || lang.len() > 64 {
                bail!("Enter a language name or ISO language code (up to 64 bytes).");
            }
        }
        if crate::language::normalize(&self.preferred_language)
            == crate::language::normalize(&self.fallback_language)
        {
            bail!("Preferred and fallback languages must be different.");
        }
        if !(5..=300).contains(&self.timeout_seconds) {
            bail!("Timeout must be between 5 and 300 seconds.");
        }
        if !(150..=2000).contains(&self.tap_window_ms)
            || !(100..=3000).contains(&self.selection_delay_ms)
        {
            bail!("Tap interval must be 150–2000 ms; selection delay must be 100–3000 ms.");
        }
        if self.select_timeout_seconds > MAX_SELECT_TIMEOUT_SECONDS {
            bail!("Translate next selection can wait at most 60 seconds, or 0 for no limit.");
        }
        let mut seen = std::collections::HashSet::new();
        for (id, binding) in self.bindings() {
            if Self::optional_binding(id) && binding.sequence.trim().is_empty() {
                continue;
            }
            if !(1..=3).contains(&binding.taps) || binding.sequence.trim().is_empty() {
                bail!("Each shortcut needs a key sequence and 1–3 presses.");
            }
            // A turned-off mode keeps its chord without claiming it.
            if !self.binding_active(id) {
                continue;
            }
            if !seen.insert(
                crate::state::canonical_modifier(&binding.sequence)
                    .unwrap_or_else(|| binding.sequence.to_lowercase().replace(' ', "")),
            ) {
                bail!(
                    "Use a different key sequence for each action; repeated-tap prefixes are ambiguous."
                );
            }
        }
        if !crate::provider::PROVIDERS.contains(&self.provider.as_str()) {
            bail!("Unknown translation provider.");
        }
        if !crate::provider::KEEP_ALIVE.contains(&self.ollama_keep_alive.as_str()) {
            bail!("Choose how long Ollama keeps the model loaded.");
        }
        if !["", "prefer_more", "prefer_less"].contains(&self.formality.as_str()) {
            bail!("Choose default, more formal, or less formal wording.");
        }
        let email = self.email.trim();
        if !email.is_empty()
            && (email.len() > 254
                || email.contains(char::is_whitespace)
                || !email
                    .split_once('@')
                    .is_some_and(|(user, domain)| !user.is_empty() && domain.contains('.')))
        {
            bail!("Enter a valid email address for MyMemory, or leave it empty.");
        }
        if self.provider == "cli" && self.cli_program.trim().is_empty() {
            bail!("Choose the CLI executable.");
        }
        if ["compatible", "libretranslate"].contains(&self.provider.as_str())
            && self.endpoint.trim().is_empty()
        {
            bail!("Enter the provider endpoint URL.");
        }
        if !self.endpoint.is_empty() {
            crate::provider::validate_endpoint(&self.endpoint)?;
        }
        if self.provider == "compatible" && self.model.trim().is_empty() {
            bail!("Enter the model identifier.");
        }
        self.modes.validate()?;
        self.pronunciation.validate()?;
        self.vocabulary.validate()?;
        self.network.validate()?;
        let languages: Vec<_> = self.ocr_languages.split('+').collect();
        if languages
            .iter()
            .collect::<std::collections::HashSet<_>>()
            .len()
            != languages.len()
            || languages.iter().any(|language| {
                language.is_empty()
                    || !language
                        .chars()
                        .all(|c| c.is_ascii_alphanumeric() || c == '_')
            })
        {
            bail!("Choose one or more distinct OCR languages, such as eng or eng+deu.");
        }
        Ok(())
    }
    pub fn save(&self) -> Result<()> {
        self.save_to(&Self::path())
    }
    /// Validates and atomically replaces the settings file at `path`.
    pub fn save_to(&self, path: &Path) -> Result<()> {
        self.validate()?;
        let parent = path.parent().context("Settings path has no parent")?;
        fs::create_dir_all(parent)?;
        let mut file = tempfile::NamedTempFile::new_in(parent)?;
        // NamedTempFile uses 0600 on Unix; the atomic replacement preserves these permissions.
        file.write_all(&serde_json::to_vec_pretty(self)?)?;
        file.as_file().sync_all()?;
        file.persist(path).map_err(|e| e.error)?;
        Ok(())
    }
    pub fn active_profile_key(&self) -> String {
        if self.provider == "cli" {
            format!("cli/{}", self.cli_runtime)
        } else {
            self.provider.clone()
        }
    }
    pub fn effective_api_key_storage(&self) -> SecretStorage {
        if !self.api_key.is_empty() {
            SecretStorage::Plaintext
        } else {
            self.api_key_storage
        }
    }
    pub fn resolve_key_in(&self, store: &SecretStore) -> Result<Zeroizing<String>> {
        crate::secrets::resolve_api_key(self, store)
    }
    pub fn resolve_key(&self) -> Result<Zeroizing<String>> {
        self.resolve_key_in(crate::secrets::store())
    }
    pub fn key(&self) -> String {
        self.resolve_key()
            .map(|secret| (*secret).clone())
            .unwrap_or_default()
    }
    /// Serializes settings for the native UI with all stored secrets stripped and non-sensitive
    /// secret storage metadata attached.
    pub fn for_ui(&self, store: &SecretStore) -> Result<serde_json::Value> {
        let mut sanitized = self.clone();
        sanitized.api_key_storage = self.effective_api_key_storage();
        sanitized.api_key.clear();
        sanitized.network.proxy_password_storage = self.network.effective_password_storage();
        sanitized.network.proxy_password.clear();
        for profile in sanitized.provider_profiles.values_mut() {
            profile.api_key_storage = profile.effective_api_key_storage();
            profile.api_key.clear();
        }
        let mut value = serde_json::to_value(&sanitized)?;
        let env_set =
            |var: &str| !var.is_empty() && std::env::var(var).is_ok_and(|v| !v.is_empty());
        let mut env_present = serde_json::Map::new();
        env_present.insert(
            self.active_profile_key(),
            serde_json::json!(env_set(&self.api_key_env)),
        );
        for (profile_key, profile) in &self.provider_profiles {
            env_present.insert(
                profile_key.clone(),
                serde_json::json!(env_set(&profile.api_key_env)),
            );
        }
        env_present.insert(
            "proxy_password".into(),
            serde_json::json!(env_set(&self.network.proxy_password_env)),
        );
        value["_secrets"] = serde_json::json!({
            "keyring_available": store.available(),
            "keyring_name": store.backend_name(),
            "env_present": env_present,
        });
        value["_app_version"] = serde_json::json!(env!("CARGO_PKG_VERSION"));
        value["_install_kind"] = serde_json::json!(crate::updates::install_kind());
        Ok(value)
    }
}
