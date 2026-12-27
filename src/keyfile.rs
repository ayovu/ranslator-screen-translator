//! A secret in a file of its own that only its owner can read (mode 0600).
//!
//! For keys of one optional feature that a background task needs while nobody is there to unlock
//! a keyring: the connection to the vocabulary server ([`crate::vocab`]) and the key of a speech
//! server ([`crate::pronounce`]). The file lies beside `config.json`, so the settings file, its
//! copies in bug reports, the interface and `--doctor` never contain the secret.
//!
//! Errors name the file and the problem, never what the file holds.
use crate::config::Config;
use anyhow::{Context, Result, bail};
use std::{
    fs,
    io::{Read, Write},
    path::{Path, PathBuf},
};
use zeroize::Zeroizing;

/// Longer contents are not a key.
const MAX_BYTES: u64 = 8 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct KeyFile {
    path: PathBuf,
}
impl KeyFile {
    /// `name` in the settings directory, beside `config.json`.
    pub fn beside_settings(name: &str) -> Self {
        Self::at(Config::path().with_file_name(name))
    }
    pub fn at(path: impl Into<PathBuf>) -> Self {
        Self { path: path.into() }
    }
    pub fn path(&self) -> &Path {
        &self.path
    }
    pub fn exists(&self) -> bool {
        self.path.is_file()
    }
    /// The contents without surrounding white space, or `None` without a file. A file that
    /// other people may read (a restored backup, an editor's copy) is closed to them first, and
    /// is not used when that fails.
    pub fn read(&self) -> Result<Option<Zeroizing<String>>> {
        let file = match fs::File::open(&self.path) {
            Ok(file) => file,
            Err(error) if error.kind() == std::io::ErrorKind::NotFound => return Ok(None),
            Err(error) => {
                return Err(error)
                    .with_context(|| format!("Could not read {}", self.path.display()));
            }
        };
        make_private(&file)
            .with_context(|| format!("Could not make {} private", self.path.display()))?;
        let mut text = Zeroizing::new(String::new());
        file.take(MAX_BYTES + 1)
            .read_to_string(&mut text)
            .with_context(|| format!("Could not read {}", self.path.display()))?;
        if text.len() as u64 > MAX_BYTES {
            bail!("{} is too long to be a key.", self.path.display());
        }
        let text = Zeroizing::new(text.trim().to_owned());
        Ok((!text.is_empty()).then_some(text))
    }
    /// Replaces the file. The new one is created with mode 0600 and moved into place, so its
    /// contents are never readable by others, not even for a moment.
    pub fn write(&self, text: &str) -> Result<()> {
        let parent = self
            .path
            .parent()
            .context("The key file has no directory")?;
        create_private_directory(parent)
            .with_context(|| format!("Could not create {}", parent.display()))?;
        let mut file = tempfile::NamedTempFile::new_in(parent)
            .with_context(|| format!("Could not write to {}", parent.display()))?;
        make_private(file.as_file())?;
        file.write_all(text.trim().as_bytes())?;
        file.write_all(b"\n")?;
        file.as_file().sync_all()?;
        file.persist(&self.path)
            .map_err(|error| error.error)
            .with_context(|| format!("Could not write {}", self.path.display()))?;
        Ok(())
    }
    /// Deletes the file; a missing one is fine.
    pub fn remove(&self) -> Result<()> {
        match fs::remove_file(&self.path) {
            Err(error) if error.kind() != std::io::ErrorKind::NotFound => {
                Err(error).with_context(|| format!("Could not delete {}", self.path.display()))
            }
            _ => Ok(()),
        }
    }
}

/// Mode 0600 for an open file. Working on the open file leaves no moment in which another one
/// could take its place.
#[cfg(unix)]
fn make_private(file: &fs::File) -> Result<()> {
    use std::os::unix::fs::PermissionsExt;
    let metadata = file.metadata()?;
    if !metadata.is_file() {
        bail!("Not a regular file");
    }
    if metadata.permissions().mode() & 0o077 != 0 {
        file.set_permissions(fs::Permissions::from_mode(0o600))?;
    }
    Ok(())
}
#[cfg(not(unix))]
fn make_private(_file: &fs::File) -> Result<()> {
    Ok(())
}

/// Creates a missing directory with mode 0700. An existing one keeps its mode.
pub(crate) fn create_private_directory(path: &Path) -> std::io::Result<()> {
    if path.is_dir() {
        return Ok(());
    }
    let mut builder = fs::DirBuilder::new();
    builder.recursive(true);
    #[cfg(unix)]
    std::os::unix::fs::DirBuilderExt::mode(&mut builder, 0o700);
    builder.create(path)
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::os::unix::fs::PermissionsExt;

    fn mode(path: &Path) -> u32 {
        fs::metadata(path).unwrap().permissions().mode() & 0o777
    }

    #[test]
    fn a_key_is_written_for_its_owner_only_and_can_be_removed() {
        let directory = tempfile::tempdir().unwrap();
        let key = KeyFile::at(directory.path().join("new/key"));
        assert!(!key.exists());
        assert!(key.read().unwrap().is_none());
        key.remove().unwrap();
        key.write("  secret-value \n").unwrap();
        assert_eq!(mode(key.path()), 0o600);
        assert_eq!(mode(key.path().parent().unwrap()), 0o700);
        assert_eq!(key.read().unwrap().unwrap().as_str(), "secret-value");
        // Replacing leaves no temporary copy behind.
        key.write("other").unwrap();
        assert_eq!(key.read().unwrap().unwrap().as_str(), "other");
        assert_eq!(
            fs::read_dir(key.path().parent().unwrap()).unwrap().count(),
            1
        );
        key.remove().unwrap();
        assert!(!key.exists());
    }

    #[test]
    fn a_file_others_can_read_is_closed_before_it_is_used() {
        let directory = tempfile::tempdir().unwrap();
        let path = directory.path().join("key");
        fs::write(&path, "secret-value").unwrap();
        fs::set_permissions(&path, fs::Permissions::from_mode(0o644)).unwrap();
        let key = KeyFile::at(&path);
        assert_eq!(key.read().unwrap().unwrap().as_str(), "secret-value");
        assert_eq!(mode(&path), 0o600);
    }

    #[test]
    fn unusable_files_are_refused_without_quoting_them() {
        let directory = tempfile::tempdir().unwrap();
        let path = directory.path().join("key");
        fs::write(&path, " \n").unwrap();
        assert!(KeyFile::at(&path).read().unwrap().is_none());
        fs::write(&path, "x".repeat(MAX_BYTES as usize + 1)).unwrap();
        let error = format!("{:#}", KeyFile::at(&path).read().unwrap_err());
        assert!(!error.contains("xxx"), "{error}");
        // A directory in the file's place is an error, not a key.
        assert!(KeyFile::at(directory.path()).read().is_err());
    }
}
