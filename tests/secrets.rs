use ranslator::{
    config::{Config, ProviderProfile},
    provider,
    secrets::{
        MemoryBackend, SaveOutcome, SecretStorage, SecretStore, SecretUpdate, api_key_account,
        apply_and_save, migrate_legacy_secrets, resolve_api_key,
    },
};
use std::{collections::BTreeMap, fs, sync::Arc};

fn memory_store() -> (Arc<MemoryBackend>, SecretStore) {
    let backend = Arc::new(MemoryBackend::new());
    let store = SecretStore::new(backend.clone());
    (backend, store)
}

#[test]
fn secret_store_caches_reads_and_recovers_after_unlock() {
    let (backend, store) = memory_store();
    let slot = api_key_account("deepl");
    store.set(&slot, "deepl-secret-123:fx").unwrap();
    assert_eq!(
        store.get(&slot).unwrap().as_deref().map(String::as_str),
        Some("deepl-secret-123:fx")
    );

    // Locked lookup after cache clear must fail and must NOT cache a missing entry.
    store.clear_cache();
    backend.set_locked(true);
    assert!(store.get(&slot).is_err());

    backend.set_locked(false);
    assert_eq!(
        store.get(&slot).unwrap().as_deref().map(String::as_str),
        Some("deepl-secret-123:fx")
    );

    store.delete(&slot).unwrap();
    assert_eq!(store.get(&slot).unwrap(), None);
}

#[test]
fn save_stores_keys_in_keyring_and_never_writes_or_emits_secrets() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("config.json");
    let (backend, store) = memory_store();

    let mut candidate = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        ..Config::default()
    };
    candidate
        .provider_profiles
        .insert("deepl".into(), ProviderProfile::default());
    candidate.provider_profiles.insert(
        "compatible".into(),
        ProviderProfile {
            endpoint: "https://api.example.com/v1".into(),
            model: "gpt-test".into(),
            api_key_env: String::new(),
            ..ProviderProfile::default()
        },
    );

    let mut updates = BTreeMap::new();
    updates.insert(
        api_key_account("deepl"),
        SecretUpdate::Set {
            value: "secret-deepl-key:fx".into(),
        },
    );
    updates.insert(
        api_key_account("compatible"),
        SecretUpdate::Set {
            value: "secret-compat-token".into(),
        },
    );

    let saved = match apply_and_save(
        &Config::default(),
        candidate,
        &updates,
        false,
        &store,
        &path,
    ) {
        SaveOutcome::Saved(config) => *config,
        other => panic!("expected Saved, got {other:?}"),
    };

    assert!(saved.api_key.is_empty());
    assert_eq!(saved.api_key_storage, SecretStorage::Keyring);
    assert_eq!(
        saved.provider_profiles["deepl"].api_key_storage,
        SecretStorage::Keyring
    );
    assert_eq!(
        saved.provider_profiles["compatible"].api_key_storage,
        SecretStorage::Keyring
    );

    // Neither secret may appear on disk, in UI JSON, or in Debug output.
    let on_disk = fs::read_to_string(&path).unwrap();
    assert!(!on_disk.contains("secret-deepl-key:fx"), "{on_disk}");
    assert!(!on_disk.contains("secret-compat-token"), "{on_disk}");

    let ui = saved.for_ui(&store).unwrap().to_string();
    assert!(!ui.contains("secret-deepl-key:fx"), "{ui}");
    assert!(!ui.contains("secret-compat-token"), "{ui}");
    assert!(ui.contains("\"keyring_available\":true"), "{ui}");
    assert!(ui.contains("\"api_key_storage\":\"keyring\""), "{ui}");

    // Resolving reads back the stored key from the keyring.
    assert_eq!(
        resolve_api_key(&saved, &store).unwrap().as_str(),
        "secret-deepl-key:fx"
    );
    let snapshot = backend.snapshot();
    assert_eq!(
        snapshot.get(&api_key_account("deepl")).map(String::as_str),
        Some("secret-deepl-key:fx")
    );
    assert_eq!(
        snapshot
            .get(&api_key_account("compatible"))
            .map(String::as_str),
        Some("secret-compat-token")
    );
}

#[test]
fn locked_keyring_fails_cleanly_without_plaintext_fallback() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("config.json");
    let (backend, store) = memory_store();
    backend.set_locked(true);

    let candidate = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        ..Config::default()
    };
    let mut updates = BTreeMap::new();
    updates.insert(
        api_key_account("deepl"),
        SecretUpdate::Set {
            value: "locked-secret:fx".into(),
        },
    );

    match apply_and_save(
        &Config::default(),
        candidate,
        &updates,
        false,
        &store,
        &path,
    ) {
        SaveOutcome::Error(err) => {
            let text = err.to_string();
            assert!(text.contains("locked"), "{text}");
            assert!(!text.contains("locked-secret"), "{text}");
        }
        other => panic!("expected locked Error, got {other:?}"),
    }
    assert!(
        !path.exists(),
        "must not write config when keyring is locked"
    );

    // Reading a keyring-backed key while locked returns a clear error without secret leakage.
    let cfg = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        api_key_storage: SecretStorage::Keyring,
        ..Config::default()
    };
    let err = resolve_api_key(&cfg, &store).unwrap_err().to_string();
    assert!(err.contains("locked"), "{err}");
}

#[test]
fn unavailable_keyring_requires_explicit_consent_before_writing_plaintext() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("config.json");
    let store = SecretStore::new(Arc::new(MemoryBackend::unavailable()));

    let candidate = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        ..Config::default()
    };
    let mut updates = BTreeMap::new();
    updates.insert(
        api_key_account("deepl"),
        SecretUpdate::Set {
            value: "plaintext-consent-key:fx".into(),
        },
    );

    // Without explicit consent, saving refuses to write plaintext.
    match apply_and_save(
        &Config::default(),
        candidate.clone(),
        &updates,
        false,
        &store,
        &path,
    ) {
        SaveOutcome::NeedsPlaintextConsent(msg) => {
            assert!(msg.contains("keyring"), "{msg}");
            assert!(!msg.contains("plaintext-consent-key"), "{msg}");
        }
        other => panic!("expected NeedsPlaintextConsent, got {other:?}"),
    }
    assert!(!path.exists());

    // With explicit consent, saving stores plaintext with 0600 permissions and marks storage.
    let saved = match apply_and_save(&Config::default(), candidate, &updates, true, &store, &path) {
        SaveOutcome::Saved(config) => *config,
        other => panic!("expected Saved with consent, got {other:?}"),
    };
    assert_eq!(saved.api_key_storage, SecretStorage::Plaintext);
    assert_eq!(
        resolve_api_key(&saved, &store).unwrap().as_str(),
        "plaintext-consent-key:fx"
    );

    // Even when saved in plaintext, the UI JSON and Debug output never expose the key.
    let ui = saved.for_ui(&store).unwrap().to_string();
    assert!(!ui.contains("plaintext-consent-key:fx"), "{ui}");
    assert!(ui.contains("\"api_key_storage\":\"plaintext\""), "{ui}");
    let debug = format!("{saved:?}");
    assert!(!debug.contains("plaintext-consent-key:fx"), "{debug}");
    assert!(debug.contains("<redacted>"), "{debug}");

    #[cfg(unix)]
    {
        use std::os::unix::fs::PermissionsExt;
        let mode = fs::metadata(&path).unwrap().permissions().mode() & 0o777;
        assert_eq!(mode, 0o600);
    }
}

#[test]
fn legacy_migration_moves_top_level_and_profile_keys_safely() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("config.json");

    // Simulate a v0.3.0-beta.1 config file with plaintext keys and no api_key_storage fields.
    let legacy = serde_json::json!({
        "provider": "deepl",
        "api_key": "legacy-deepl:fx",
        "api_key_env": "",
        "provider_profiles": {
            "deepl": {
                "api_key": "legacy-deepl:fx",
                "api_key_env": ""
            },
            "compatible": {
                "endpoint": "https://api.example.com/v1",
                "model": "gpt-test",
                "api_key": "legacy-compat-key",
                "api_key_env": ""
            }
        }
    });
    fs::write(&path, serde_json::to_vec_pretty(&legacy).unwrap()).unwrap();

    let (backend, store) = memory_store();
    // When locked, migration does nothing and preserves the file intact.
    backend.set_locked(true);
    let mut config = Config::load_from(&path).unwrap();
    assert!(!migrate_legacy_secrets(&mut config, &path, &store));
    assert_eq!(config.api_key, "legacy-deepl:fx");

    // When unavailable, migration does nothing and preserves the file intact.
    backend.set_locked(false);
    backend.set_available(false);
    assert!(!migrate_legacy_secrets(&mut config, &path, &store));
    assert_eq!(config.api_key, "legacy-deepl:fx");

    // When available and unlocked, all legacy keys migrate to keyring and leave config.json.
    backend.set_available(true);
    assert!(migrate_legacy_secrets(&mut config, &path, &store));
    assert!(config.api_key.is_empty());
    assert_eq!(config.api_key_storage, SecretStorage::Keyring);
    assert!(config.provider_profiles["deepl"].api_key.is_empty());
    assert_eq!(
        config.provider_profiles["deepl"].api_key_storage,
        SecretStorage::Keyring
    );
    assert!(config.provider_profiles["compatible"].api_key.is_empty());
    assert_eq!(
        config.provider_profiles["compatible"].api_key_storage,
        SecretStorage::Keyring
    );

    let on_disk = fs::read_to_string(&path).unwrap();
    assert!(!on_disk.contains("legacy-deepl:fx"), "{on_disk}");
    assert!(!on_disk.contains("legacy-compat-key"), "{on_disk}");
    assert_eq!(
        resolve_api_key(&config, &store).unwrap().as_str(),
        "legacy-deepl:fx"
    );
    assert_eq!(
        backend
            .snapshot()
            .get(&api_key_account("compatible"))
            .map(String::as_str),
        Some("legacy-compat-key")
    );
}

#[test]
fn switching_providers_preserves_saved_keys_and_clear_removes_them() {
    let dir = tempfile::tempdir().unwrap();
    let path = dir.path().join("config.json");
    let (backend, store) = memory_store();

    let mut candidate = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        ..Config::default()
    };
    candidate
        .provider_profiles
        .insert("deepl".into(), ProviderProfile::default());
    let mut updates = BTreeMap::new();
    updates.insert(
        api_key_account("deepl"),
        SecretUpdate::Set {
            value: "keep-me:fx".into(),
        },
    );
    let saved = match apply_and_save(
        &Config::default(),
        candidate,
        &updates,
        false,
        &store,
        &path,
    ) {
        SaveOutcome::Saved(c) => *c,
        other => panic!("expected Saved, got {other:?}"),
    };

    // Switch to Google and save without secret updates; DeepL's keyring marker stays intact.
    let mut switched = saved.clone();
    switched.provider = "google".into();
    switched.api_key.clear();
    switched.api_key_storage = SecretStorage::None;
    let saved_google =
        match apply_and_save(&saved, switched, &BTreeMap::new(), false, &store, &path) {
            SaveOutcome::Saved(c) => *c,
            other => panic!("expected Saved, got {other:?}"),
        };
    assert_eq!(
        saved_google.provider_profiles["deepl"].api_key_storage,
        SecretStorage::Keyring
    );

    // Switch back to DeepL with no secret changes: key resolves again.
    let mut back = saved_google.clone();
    back.provider = "deepl".into();
    let saved_back =
        match apply_and_save(&saved_google, back, &BTreeMap::new(), false, &store, &path) {
            SaveOutcome::Saved(c) => *c,
            other => panic!("expected Saved, got {other:?}"),
        };
    assert_eq!(saved_back.api_key_storage, SecretStorage::Keyring);
    assert_eq!(
        resolve_api_key(&saved_back, &store).unwrap().as_str(),
        "keep-me:fx"
    );

    // Clear removes the secret from the keyring and resets storage to None.
    let mut clear = BTreeMap::new();
    clear.insert(api_key_account("deepl"), SecretUpdate::Clear);
    let cleared = match apply_and_save(
        &saved_back,
        saved_back.clone(),
        &clear,
        false,
        &store,
        &path,
    ) {
        SaveOutcome::Saved(c) => *c,
        other => panic!("expected Saved, got {other:?}"),
    };
    assert_eq!(cleared.api_key_storage, SecretStorage::None);
    assert!(backend.snapshot().is_empty());
}

#[test]
fn missing_keyring_entry_and_automatic_mode_isolation() {
    let (_backend, store) = memory_store();
    // Config copied from another computer: storage says keyring, but keyring has no entry.
    let cfg = Config {
        provider: "deepl".into(),
        api_key_env: String::new(),
        api_key_storage: SecretStorage::Keyring,
        ..Config::default()
    };
    let err = resolve_api_key(&cfg, &store).unwrap_err().to_string();
    assert!(err.contains("DeepL") && err.contains("keyring"), "{err}");

    // Automatic mode must clear api_key_storage so it never accesses another provider's secret.
    let auto_cfg = Config {
        provider: "auto".into(),
        api_key_storage: SecretStorage::Keyring,
        ..Config::default()
    };
    let resolved = provider::resolve_auto(&auto_cfg);
    assert_eq!(resolved.api_key_storage, SecretStorage::None);
}
