//! Secure credential storage backed by the operating system's keyring.
//!
//! API keys (one slot per provider profile) and the proxy password are stored in the platform
//! credential store (`org.freedesktop.secrets` Secret Service on Linux — KDE KWallet/`ksecretd`,
//! GNOME Keyring, KeePassXC; Keychain on macOS; Credential Manager on Windows).
//!
//! Secrets are read lazily when a request actually needs them, cached in memory for the rest of
//! the session, and zeroed on drop. They are never sent back to the native UI, never logged, and
//! never written to `config.json` without the user's explicit consent when no keyring exists.
use crate::config::Config;
use anyhow::{Result, bail};
use serde::{Deserialize, Serialize};
use std::{
    collections::{BTreeMap, HashMap},
    path::Path,
    sync::{Arc, LazyLock, Mutex, RwLock},
};
use zeroize::Zeroizing;

/// Keyring service identifier matching the application's desktop ID.
pub const SERVICE: &str = "io.github.ranslator.Ranslator";
/// Account slot for the manual proxy password.
pub const PROXY_PASSWORD_ACCOUNT: &str = "network/proxy_password";

/// Account slot for a provider profile's API key (e.g. `api_key/deepl`, `api_key/compatible`).
pub fn api_key_account(profile: &str) -> String {
    format!("api_key/{profile}")
}

/// Where a secret is stored. Recorded as non-sensitive metadata in `config.json` so the UI and
/// `--doctor` know a secret exists without unlocking the keyring at startup or when opening
/// Settings.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(rename_all = "snake_case")]
pub enum SecretStorage {
    #[default]
    None,
    Keyring,
    Plaintext,
}

impl SecretStorage {
    pub fn as_str(self) -> &'static str {
        match self {
            Self::None => "none",
            Self::Keyring => "keyring",
            Self::Plaintext => "plaintext",
        }
    }
}

/// A secret update requested by the Settings dialog (`save_config`).
#[derive(Clone, Debug, Default, PartialEq, Eq, Serialize, Deserialize)]
#[serde(tag = "action", rename_all = "snake_case")]
pub enum SecretUpdate {
    #[default]
    Keep,
    Set {
        value: String,
    },
    Clear,
}

/// Failure accessing the credential store. Never carries secret values.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum StoreError {
    /// No OS keyring daemon is available (e.g. a minimal Wayland session without Secret Service).
    Unavailable(String),
    /// The keyring exists, but is locked or the user dismissed the unlock prompt.
    Locked(String),
    /// Another keyring I/O failure.
    Other(String),
}

impl std::fmt::Display for StoreError {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        match self {
            Self::Unavailable(_) => write!(
                f,
                "The system keyring is not available on this desktop session."
            ),
            Self::Locked(_) => write!(f, "The system keyring is locked. Unlock it and retry."),
            Self::Other(_) => write!(f, "Could not access the system keyring."),
        }
    }
}

impl std::error::Error for StoreError {}

/// Low-level credential storage backend (OS keyring in production, in-memory in tests).
pub trait Backend: Send + Sync {
    /// Human-readable backend name for status hints.
    fn name(&self) -> &'static str;
    /// Non-interactive check whether a keyring service is reachable on this session.
    /// Must never trigger an unlock dialog.
    fn available(&self) -> bool;
    /// Non-interactive check whether the default keyring collection is currently locked.
    /// Used only to avoid surprising unlock prompts during silent startup migration.
    fn is_locked(&self) -> bool {
        false
    }
    fn get(&self, account: &str) -> std::result::Result<Option<Zeroizing<String>>, StoreError>;
    fn set(&self, account: &str, secret: &str) -> std::result::Result<(), StoreError>;
    fn delete(&self, account: &str) -> std::result::Result<(), StoreError>;
}

/// Session-cached secret store over a [`Backend`].
pub struct SecretStore {
    backend: RwLock<Arc<dyn Backend>>,
    cache: Mutex<HashMap<String, Option<Zeroizing<String>>>>,
}

impl SecretStore {
    pub fn new(backend: Arc<dyn Backend>) -> Self {
        Self {
            backend: RwLock::new(backend),
            cache: Mutex::new(HashMap::new()),
        }
    }

    fn backend(&self) -> Arc<dyn Backend> {
        self.backend
            .read()
            .unwrap_or_else(|poison| poison.into_inner())
            .clone()
    }

    pub fn backend_name(&self) -> &'static str {
        self.backend().name()
    }

    pub fn available(&self) -> bool {
        self.backend().available()
    }

    pub fn is_locked(&self) -> bool {
        self.backend().is_locked()
    }

    /// Reads a secret lazily, caching successful lookups for the session.
    /// Locked or transient failures are never cached as missing, so retrying after unlocking works.
    pub fn get(&self, account: &str) -> std::result::Result<Option<Zeroizing<String>>, StoreError> {
        {
            let cache = self
                .cache
                .lock()
                .unwrap_or_else(|poison| poison.into_inner());
            if let Some(hit) = cache.get(account) {
                return Ok(hit.clone());
            }
        }
        let value = self.backend().get(account)?;
        let mut cache = self
            .cache
            .lock()
            .unwrap_or_else(|poison| poison.into_inner());
        cache.insert(account.to_owned(), value.clone());
        Ok(value)
    }

    /// Reads directly from the backend, bypassing the session cache (used to verify writes).
    pub fn get_uncached(
        &self,
        account: &str,
    ) -> std::result::Result<Option<Zeroizing<String>>, StoreError> {
        self.backend().get(account)
    }

    /// Writes `secret` to the backend and updates the session cache.
    pub fn set(&self, account: &str, secret: &str) -> std::result::Result<(), StoreError> {
        self.backend().set(account, secret)?;
        let mut cache = self
            .cache
            .lock()
            .unwrap_or_else(|poison| poison.into_inner());
        cache.insert(account.to_owned(), Some(Zeroizing::new(secret.to_owned())));
        Ok(())
    }

    /// Deletes `account` from the backend (ignoring missing entries) and updates the session cache.
    pub fn delete(&self, account: &str) -> std::result::Result<(), StoreError> {
        let result = self.backend().delete(account);
        let mut cache = self
            .cache
            .lock()
            .unwrap_or_else(|poison| poison.into_inner());
        cache.insert(account.to_owned(), None);
        result
    }

    /// Clears the in-memory session cache (e.g. after switching backends in tests).
    pub fn clear_cache(&self) {
        self.cache
            .lock()
            .unwrap_or_else(|poison| poison.into_inner())
            .clear();
    }

    /// Replaces the underlying backend and clears cached entries (intended for tests).
    pub fn set_backend(&self, backend: Arc<dyn Backend>) {
        *self
            .backend
            .write()
            .unwrap_or_else(|poison| poison.into_inner()) = backend;
        self.clear_cache();
    }
}

/// Process-wide secret store backed by the platform OS keyring.
pub fn store() -> &'static SecretStore {
    static STORE: LazyLock<SecretStore> =
        LazyLock::new(|| SecretStore::new(Arc::new(OsKeyringBackend)));
    &STORE
}

/// Platform OS keyring backend (`org.freedesktop.secrets` on Linux, Keychain on macOS,
/// Credential Manager on Windows).
pub struct OsKeyringBackend;

impl OsKeyringBackend {
    #[cfg(any(target_os = "linux", target_os = "macos", target_os = "windows"))]
    fn map_error(&self, error: keyring::Error) -> StoreError {
        match error {
            keyring::Error::NoStorageAccess(inner) => {
                let text = inner.to_string().to_ascii_lowercase();
                if text.contains("locked")
                    || text.contains("prompt")
                    || text.contains("dismiss")
                    || text.contains("cancel")
                    || text.contains("denied")
                    || text.contains("no result")
                {
                    StoreError::Locked("keyring locked or access denied".into())
                } else if !self.available() {
                    StoreError::Unavailable("keyring service unavailable".into())
                } else {
                    StoreError::Locked("keyring access unavailable".into())
                }
            }
            keyring::Error::PlatformFailure(inner) => {
                let text = inner.to_string().to_ascii_lowercase();
                if text.contains("serviceunknown")
                    || text.contains("namehasnoowner")
                    || text.contains("not provided by any .service")
                    || text.contains("no such file or directory")
                    || text.contains("dbus")
                    || text.contains("zbus")
                    || !self.available()
                {
                    StoreError::Unavailable("keyring service unavailable".into())
                } else if text.contains("locked")
                    || text.contains("prompt")
                    || text.contains("dismiss")
                    || text.contains("cancel")
                {
                    StoreError::Locked("keyring locked".into())
                } else {
                    StoreError::Other("keyring platform error".into())
                }
            }
            _ => StoreError::Other("keyring error".into()),
        }
    }
}

#[cfg(target_os = "linux")]
fn probe_secret_service() -> (bool, bool) {
    let Ok(connection) = zbus::blocking::Connection::session() else {
        return (false, false);
    };
    let Ok(dbus) = zbus::blocking::fdo::DBusProxy::new(&connection) else {
        return (false, false);
    };
    let Ok(bus_name) = zbus::names::BusName::try_from("org.freedesktop.secrets") else {
        return (false, false);
    };
    let owned = dbus.name_has_owner(bus_name).unwrap_or(false);
    let activatable = if owned {
        true
    } else {
        dbus.list_activatable_names()
            .map(|names| {
                names
                    .iter()
                    .any(|n| n.as_str() == "org.freedesktop.secrets")
            })
            .unwrap_or(false)
    };
    if !activatable {
        return (false, false);
    }
    if !owned {
        // Service is activatable but not started yet; do not activate it during a passive probe.
        return (true, false);
    }
    // Check whether the default collection is currently locked without triggering an unlock prompt.
    let locked = zbus::blocking::Proxy::new(
        &connection,
        "org.freedesktop.secrets",
        "/org/freedesktop/secrets/aliases/default",
        "org.freedesktop.Secret.Collection",
    )
    .and_then(|proxy| proxy.get_property::<bool>("Locked"))
    .unwrap_or(false);
    (true, locked)
}

impl Backend for OsKeyringBackend {
    fn name(&self) -> &'static str {
        if cfg!(target_os = "macos") {
            "macOS Keychain"
        } else if cfg!(target_os = "windows") {
            "Windows Credential Manager"
        } else {
            "System keyring"
        }
    }

    fn available(&self) -> bool {
        #[cfg(target_os = "linux")]
        {
            probe_secret_service().0
        }
        #[cfg(any(target_os = "macos", target_os = "windows"))]
        {
            true
        }
        #[cfg(not(any(target_os = "linux", target_os = "macos", target_os = "windows")))]
        {
            false
        }
    }

    fn is_locked(&self) -> bool {
        #[cfg(target_os = "linux")]
        {
            let (available, locked) = probe_secret_service();
            available && locked
        }
        #[cfg(not(target_os = "linux"))]
        {
            false
        }
    }

    fn get(&self, account: &str) -> std::result::Result<Option<Zeroizing<String>>, StoreError> {
        #[cfg(any(target_os = "linux", target_os = "macos", target_os = "windows"))]
        {
            if cfg!(target_os = "linux") && !self.available() {
                return Err(StoreError::Unavailable("no secret service".into()));
            }
            let entry = keyring::Entry::new(SERVICE, account).map_err(|e| self.map_error(e))?;
            match entry.get_password() {
                Ok(secret) => Ok(Some(Zeroizing::new(secret))),
                Err(keyring::Error::NoEntry) => Ok(None),
                Err(error) => Err(self.map_error(error)),
            }
        }
        #[cfg(not(any(target_os = "linux", target_os = "macos", target_os = "windows")))]
        {
            let _ = account;
            Err(StoreError::Unavailable("unsupported platform".into()))
        }
    }

    fn set(&self, account: &str, secret: &str) -> std::result::Result<(), StoreError> {
        #[cfg(any(target_os = "linux", target_os = "macos", target_os = "windows"))]
        {
            if cfg!(target_os = "linux") && !self.available() {
                return Err(StoreError::Unavailable("no secret service".into()));
            }
            let entry = keyring::Entry::new(SERVICE, account).map_err(|e| self.map_error(e))?;
            entry.set_password(secret).map_err(|e| self.map_error(e))
        }
        #[cfg(not(any(target_os = "linux", target_os = "macos", target_os = "windows")))]
        {
            let _ = (account, secret);
            Err(StoreError::Unavailable("unsupported platform".into()))
        }
    }

    fn delete(&self, account: &str) -> std::result::Result<(), StoreError> {
        #[cfg(any(target_os = "linux", target_os = "macos", target_os = "windows"))]
        {
            if cfg!(target_os = "linux") && !self.available() {
                return Err(StoreError::Unavailable("no secret service".into()));
            }
            let entry = keyring::Entry::new(SERVICE, account).map_err(|e| self.map_error(e))?;
            match entry.delete_credential() {
                Ok(()) | Err(keyring::Error::NoEntry) => Ok(()),
                Err(error) => Err(self.map_error(error)),
            }
        }
        #[cfg(not(any(target_os = "linux", target_os = "macos", target_os = "windows")))]
        {
            let _ = account;
            Err(StoreError::Unavailable("unsupported platform".into()))
        }
    }
}

/// In-memory backend for unit and integration tests. Supports simulating unavailable and locked
/// keyrings without touching the real desktop wallet.
#[derive(Default)]
pub struct MemoryBackend {
    state: Mutex<MemoryState>,
}

#[derive(Default)]
struct MemoryState {
    available: bool,
    locked: bool,
    items: BTreeMap<String, Zeroizing<String>>,
}

impl MemoryBackend {
    pub fn new() -> Self {
        Self {
            state: Mutex::new(MemoryState {
                available: true,
                locked: false,
                items: BTreeMap::new(),
            }),
        }
    }

    pub fn unavailable() -> Self {
        Self {
            state: Mutex::new(MemoryState {
                available: false,
                locked: false,
                items: BTreeMap::new(),
            }),
        }
    }

    pub fn set_available(&self, available: bool) {
        self.state
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .available = available;
    }

    pub fn set_locked(&self, locked: bool) {
        self.state.lock().unwrap_or_else(|p| p.into_inner()).locked = locked;
    }

    pub fn insert(&self, account: &str, secret: &str) {
        self.state
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .items
            .insert(account.to_owned(), Zeroizing::new(secret.to_owned()));
    }

    pub fn snapshot(&self) -> BTreeMap<String, String> {
        self.state
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .items
            .iter()
            .map(|(k, v)| (k.clone(), (**v).clone()))
            .collect()
    }
}

impl Backend for MemoryBackend {
    fn name(&self) -> &'static str {
        "System keyring"
    }

    fn available(&self) -> bool {
        self.state
            .lock()
            .unwrap_or_else(|p| p.into_inner())
            .available
    }

    fn is_locked(&self) -> bool {
        let state = self.state.lock().unwrap_or_else(|p| p.into_inner());
        state.available && state.locked
    }

    fn get(&self, account: &str) -> std::result::Result<Option<Zeroizing<String>>, StoreError> {
        let state = self.state.lock().unwrap_or_else(|p| p.into_inner());
        if !state.available {
            return Err(StoreError::Unavailable("memory backend unavailable".into()));
        }
        if state.locked {
            return Err(StoreError::Locked("memory backend locked".into()));
        }
        Ok(state.items.get(account).cloned())
    }

    fn set(&self, account: &str, secret: &str) -> std::result::Result<(), StoreError> {
        let mut state = self.state.lock().unwrap_or_else(|p| p.into_inner());
        if !state.available {
            return Err(StoreError::Unavailable("memory backend unavailable".into()));
        }
        if state.locked {
            return Err(StoreError::Locked("memory backend locked".into()));
        }
        state
            .items
            .insert(account.to_owned(), Zeroizing::new(secret.to_owned()));
        Ok(())
    }

    fn delete(&self, account: &str) -> std::result::Result<(), StoreError> {
        let mut state = self.state.lock().unwrap_or_else(|p| p.into_inner());
        if !state.available {
            return Err(StoreError::Unavailable("memory backend unavailable".into()));
        }
        if state.locked {
            return Err(StoreError::Locked("memory backend locked".into()));
        }
        state.items.remove(account);
        Ok(())
    }
}

/// Resolves the active provider's API key from (1) the configured environment variable,
/// (2) an inline plaintext key (tests or explicit opt-in), or (3) the system keyring.
pub fn resolve_api_key(config: &Config, store: &SecretStore) -> Result<Zeroizing<String>> {
    if !config.api_key_env.is_empty()
        && let Ok(value) = std::env::var(&config.api_key_env)
        && !value.is_empty()
    {
        return Ok(Zeroizing::new(value));
    }
    if !config.api_key.is_empty() {
        return Ok(Zeroizing::new(config.api_key.clone()));
    }
    if config.api_key_storage == SecretStorage::Keyring {
        let account = api_key_account(&config.active_profile_key());
        match store.get(&account) {
            Ok(Some(secret)) => return Ok(secret),
            Ok(None) => bail!(
                "The saved API key for {} was not found in the system keyring. Re-enter it in Settings → Translation.",
                crate::provider::display_name(&config.provider)
            ),
            Err(StoreError::Locked(_)) => {
                bail!("The system keyring is locked. Unlock it and retry.")
            }
            Err(StoreError::Unavailable(_)) => bail!(
                "The system keyring is not available. Start a keyring service, set an environment variable, or re-enter the key in Settings → Translation."
            ),
            Err(StoreError::Other(_)) => {
                bail!("Could not read the saved API key from the system keyring.")
            }
        }
    }
    Ok(Zeroizing::new(String::new()))
}

/// Outcome of attempting to save settings with secret updates.
#[derive(Debug)]
pub enum SaveOutcome {
    Saved(Box<Config>),
    /// Keyring is unavailable and the user has not explicitly consented to plaintext storage yet.
    NeedsPlaintextConsent(String),
    /// Validation, keyring lock, or disk I/O error.
    Error(anyhow::Error),
}

/// Applies secret updates (`api_key/<profile>` and `network/proxy_password`) onto `candidate`,
/// preserving untouched secrets from `existing`, writing new secrets to `store` by default, and
/// refusing silent plaintext fallback unless `allow_plaintext` is true.
pub fn apply_and_save(
    existing: &Config,
    mut candidate: Config,
    updates: &BTreeMap<String, SecretUpdate>,
    allow_plaintext: bool,
    store: &SecretStore,
    path: &Path,
) -> SaveOutcome {
    // Merge legacy direct api_key fields sent without an explicit `secret_updates` entry
    // (backwards compatibility for external callers and tests).
    let mut effective_updates = updates.clone();
    let active_profile = candidate.active_profile_key();
    let active_account = api_key_account(&active_profile);
    if !effective_updates.contains_key(&active_account) && !candidate.api_key.is_empty() {
        effective_updates.insert(
            active_account.clone(),
            SecretUpdate::Set {
                value: candidate.api_key.clone(),
            },
        );
    }
    for (profile_key, profile) in &candidate.provider_profiles {
        let account = api_key_account(profile_key);
        if !effective_updates.contains_key(&account) && !profile.api_key.is_empty() {
            effective_updates.insert(
                account,
                SecretUpdate::Set {
                    value: profile.api_key.clone(),
                },
            );
        }
    }
    if !effective_updates.contains_key(PROXY_PASSWORD_ACCOUNT)
        && !candidate.network.proxy_password.is_empty()
    {
        effective_updates.insert(
            PROXY_PASSWORD_ACCOUNT.to_owned(),
            SecretUpdate::Set {
                value: candidate.network.proxy_password.clone(),
            },
        );
    }

    // Preserve existing secret storage & plaintext values for untouched accounts first,
    // clearing any transient input copied from the UI so it cannot leak into config.json.
    preserve_secret_slot(existing, &mut candidate, &active_profile);
    let profile_keys: Vec<String> = candidate.provider_profiles.keys().cloned().collect();
    for profile_key in &profile_keys {
        preserve_profile_slot(existing, &mut candidate, profile_key);
    }
    candidate.network.proxy_password = existing.network.proxy_password.clone();
    candidate.network.proxy_password_storage = existing.network.effective_password_storage();

    // Validate new proxy password characters before touching the keyring.
    if let Some(SecretUpdate::Set { value }) = effective_updates.get(PROXY_PASSWORD_ACCOUNT)
        && !value.is_empty()
        && let Err(error) = crate::network::validate_credential_part(value, "password")
    {
        return SaveOutcome::Error(error);
    }

    // Validate non-secret config fields before modifying the keyring.
    if let Err(error) = candidate.validate() {
        return SaveOutcome::Error(error);
    }

    // Check if any update wants to store a new secret.
    let has_sets = effective_updates
        .values()
        .any(|u| matches!(u, SecretUpdate::Set { value } if !value.is_empty()));
    let mut use_plaintext = false;
    if has_sets && !store.available() {
        if !allow_plaintext {
            return SaveOutcome::NeedsPlaintextConsent(
                "No system keyring was found on this system. Save secrets in the settings file without encryption instead? You can also use environment variables.".into(),
            );
        }
        use_plaintext = true;
    }

    // Apply every update.
    for (account, update) in &effective_updates {
        let is_proxy_pw = account == PROXY_PASSWORD_ACCOUNT;
        let profile_key = account.strip_prefix("api_key/");
        if !is_proxy_pw && profile_key.is_none() {
            continue;
        }
        let apply_slot = |cfg: &mut Config, value: String, storage: SecretStorage| {
            if is_proxy_pw {
                cfg.network.proxy_password = value;
                cfg.network.proxy_password_storage = storage;
            } else if let Some(pk) = profile_key {
                set_config_api_key(cfg, pk, value, storage);
            }
        };
        match update {
            SecretUpdate::Keep => {}
            SecretUpdate::Clear => {
                // Deleting a missing entry or when no keyring exists is non-fatal.
                if let Err(StoreError::Locked(_)) = store.delete(account) {
                    return SaveOutcome::Error(anyhow::anyhow!(
                        "The system keyring is locked. Unlock it and try saving again."
                    ));
                }
                apply_slot(&mut candidate, String::new(), SecretStorage::None);
            }
            SecretUpdate::Set { value } if value.is_empty() => {
                if let Err(StoreError::Locked(_)) = store.delete(account) {
                    return SaveOutcome::Error(anyhow::anyhow!(
                        "The system keyring is locked. Unlock it and try saving again."
                    ));
                }
                apply_slot(&mut candidate, String::new(), SecretStorage::None);
            }
            SecretUpdate::Set { value } => {
                if use_plaintext {
                    apply_slot(&mut candidate, value.clone(), SecretStorage::Plaintext);
                } else {
                    match store.set(account, value) {
                        Ok(()) => {
                            apply_slot(&mut candidate, String::new(), SecretStorage::Keyring);
                        }
                        Err(StoreError::Locked(_)) => {
                            return SaveOutcome::Error(anyhow::anyhow!(
                                "The system keyring is locked. Unlock it and try saving again."
                            ));
                        }
                        Err(StoreError::Unavailable(_)) => {
                            if !allow_plaintext {
                                return SaveOutcome::NeedsPlaintextConsent(
                                    "No system keyring was found on this system. Save secrets in the settings file without encryption instead? You can also use environment variables.".into(),
                                );
                            }
                            use_plaintext = true;
                            apply_slot(&mut candidate, value.clone(), SecretStorage::Plaintext);
                        }
                        Err(StoreError::Other(_)) => {
                            return SaveOutcome::Error(anyhow::anyhow!(
                                "Could not save the secret in the system keyring."
                            ));
                        }
                    }
                }
            }
        }
    }

    // Keep top-level api_key/api_key_storage in sync with the active provider's profile entry.
    if let Some(profile) = candidate.provider_profiles.get(&active_profile).cloned() {
        candidate.api_key = profile.api_key;
        candidate.api_key_storage = profile.api_key_storage;
    }

    match candidate.save_to(path) {
        Ok(()) => SaveOutcome::Saved(Box::new(candidate)),
        Err(error) => SaveOutcome::Error(error),
    }
}

fn preserve_secret_slot(existing: &Config, candidate: &mut Config, active_profile: &str) {
    if existing.active_profile_key() == active_profile {
        candidate.api_key = existing.api_key.clone();
        candidate.api_key_storage = existing.effective_api_key_storage();
    } else if let Some(saved) = existing.provider_profiles.get(active_profile) {
        candidate.api_key = saved.api_key.clone();
        candidate.api_key_storage = saved.effective_api_key_storage();
    } else {
        candidate.api_key.clear();
        candidate.api_key_storage = SecretStorage::None;
    }
}

fn preserve_profile_slot(existing: &Config, candidate: &mut Config, profile_key: &str) {
    let (saved_key, saved_storage) =
        if let Some(saved) = existing.provider_profiles.get(profile_key) {
            (saved.api_key.clone(), saved.effective_api_key_storage())
        } else if existing.active_profile_key() == profile_key {
            (
                existing.api_key.clone(),
                existing.effective_api_key_storage(),
            )
        } else {
            (String::new(), SecretStorage::None)
        };
    if let Some(target) = candidate.provider_profiles.get_mut(profile_key) {
        target.api_key = saved_key;
        target.api_key_storage = saved_storage;
    }
}

fn set_config_api_key(
    config: &mut Config,
    profile_key: &str,
    value: String,
    storage: SecretStorage,
) {
    if config.active_profile_key() == profile_key {
        config.api_key = value.clone();
        config.api_key_storage = storage;
    }
    if let Some(profile) = config.provider_profiles.get_mut(profile_key) {
        profile.api_key = value;
        profile.api_key_storage = storage;
    }
}

/// Migrates legacy plaintext API keys (from configs saved before keyring support existed, where
/// `api_key` is non-empty and `api_key_storage` is `None`) into the system keyring.
///
/// Keys are only removed from `config.json` after each write is verified by reading it back.
/// If the keyring is unavailable or currently locked, `config.json` is left untouched so startup
/// never fails or triggers an unexpected login unlock prompt.
pub fn migrate_legacy_secrets(config: &mut Config, path: &Path, store: &SecretStore) -> bool {
    let mut to_migrate: BTreeMap<String, String> = BTreeMap::new();
    let active_profile = config.active_profile_key();
    if !config.api_key.is_empty() && config.api_key_storage == SecretStorage::None {
        to_migrate.insert(active_profile.clone(), config.api_key.clone());
    }
    for (profile_key, profile) in &config.provider_profiles {
        if !profile.api_key.is_empty() && profile.api_key_storage == SecretStorage::None {
            to_migrate
                .entry(profile_key.clone())
                .or_insert_with(|| profile.api_key.clone());
        }
    }
    if to_migrate.is_empty() {
        return false;
    }
    if !store.available() || store.is_locked() {
        return false;
    }

    let mut migrated_accounts = Vec::new();
    for (profile_key, secret) in &to_migrate {
        let account = api_key_account(profile_key);
        if store.set(&account, secret).is_err() {
            return false;
        }
        // Verify the secret actually persisted before erasing it from config.json.
        match store.get_uncached(&account) {
            Ok(Some(read_back)) if *read_back == *secret => {
                migrated_accounts.push(profile_key.clone());
            }
            _ => return false,
        }
    }

    let mut updated = config.clone();
    for profile_key in &migrated_accounts {
        set_config_api_key(
            &mut updated,
            profile_key,
            String::new(),
            SecretStorage::Keyring,
        );
    }
    if updated.save_to(path).is_ok() {
        *config = updated;
        true
    } else {
        false
    }
}
