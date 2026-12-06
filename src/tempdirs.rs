//! Removes screenshot directories an earlier Ranslator left in the temporary directory.
//!
//! The translator keeps its screenshots in a private `ranslator-snapshot-XXXXXX` directory
//! (`Capture::temporaryDirectoryTemplate` in native/capture.cpp) and deletes it when it quits.
//! A process that was killed (SIGKILL, a crash, or a signal before Ranslator handled signals)
//! leaves the directory behind. At startup, when no other Ranslator of this user runs, such
//! directories are removed, conservatively: only directories of this user with the exact name
//! pattern that are empty, or that hold nothing but this user's regular files and have not
//! changed for a day. Nothing else in the temporary directory is touched.
use std::{
    fs,
    path::Path,
    time::{Duration, SystemTime},
};

/// The name prefix of the translator's screenshot directories; QTemporaryDir adds six
/// characters.
pub const PREFIX: &str = "ranslator-snapshot-";
/// A directory with files is removed only when it has not changed for this long.
pub const STALE_AFTER: Duration = Duration::from_secs(24 * 60 * 60);

/// Whether another process of this user is running Ranslator (Linux: `/proc/<pid>/comm`). When
/// that cannot be determined, another instance is assumed, so nothing is removed.
pub fn other_instance_running() -> bool {
    #[cfg(target_os = "linux")]
    {
        use std::os::unix::fs::MetadataExt;
        let Ok(processes) = fs::read_dir("/proc") else {
            return true;
        };
        let own = std::process::id();
        // SAFETY: getuid has no preconditions.
        let uid = unsafe { libc::getuid() };
        for process in processes.flatten() {
            let Some(pid) = process
                .file_name()
                .to_str()
                .and_then(|name| name.parse::<u32>().ok())
            else {
                continue;
            };
            if pid == own || process.metadata().map_or(true, |meta| meta.uid() != uid) {
                continue;
            }
            if fs::read_to_string(process.path().join("comm"))
                .is_ok_and(|name| name.trim_end() == "ranslator")
            {
                return true;
            }
        }
        false
    }
    #[cfg(not(target_os = "linux"))]
    {
        true
    }
}

/// Removes the stale screenshot directories in `temp`; returns how many were removed.
/// `now` is the current time (a parameter for tests).
#[cfg(unix)]
pub fn remove_stale(temp: &Path, now: SystemTime) -> usize {
    use std::os::unix::fs::MetadataExt;
    // SAFETY: getuid has no preconditions.
    let uid = unsafe { libc::getuid() };
    let Ok(entries) = fs::read_dir(temp) else {
        return 0;
    };
    let mut removed = 0;
    for entry in entries.flatten() {
        let name = entry.file_name();
        let Some(suffix) = name.to_str().and_then(|name| name.strip_prefix(PREFIX)) else {
            continue;
        };
        if suffix.len() != 6 || !suffix.chars().all(|c| c.is_ascii_alphanumeric()) {
            continue;
        }
        let path = entry.path();
        // Not followed: a link is never a directory here.
        let Ok(meta) = fs::symlink_metadata(&path) else {
            continue;
        };
        if !meta.is_dir() || meta.uid() != uid {
            continue;
        }
        let stale = meta
            .modified()
            .ok()
            .and_then(|changed| now.duration_since(changed).ok())
            .is_some_and(|age| age >= STALE_AFTER);
        let Ok(children) = fs::read_dir(&path) else {
            continue;
        };
        let mut files = Vec::new();
        let mut only_files = true;
        for child in children {
            match child.and_then(|child| Ok((child.path(), fs::symlink_metadata(child.path())?))) {
                Ok((file, meta)) if meta.is_file() && meta.uid() == uid => files.push(file),
                _ => {
                    only_files = false;
                    break;
                }
            }
        }
        if !only_files || (!files.is_empty() && !stale) {
            continue;
        }
        if files.iter().all(|file| fs::remove_file(file).is_ok()) && fs::remove_dir(&path).is_ok() {
            removed += 1;
        }
    }
    removed
}

/// Startup cleanup of the user's temporary directory, unless another Ranslator runs. Flatpak
/// keeps screenshots in its own cache directory, so the sandbox's temporary directory is left
/// alone.
pub fn clean_up_at_startup() {
    #[cfg(unix)]
    if !Path::new("/.flatpak-info").exists() && !other_instance_running() {
        let removed = remove_stale(&std::env::temp_dir(), SystemTime::now());
        if removed > 0 {
            eprintln!("Ranslator: removed {removed} leftover screenshot folder(s).");
        }
    }
}

#[cfg(all(test, unix))]
mod tests {
    use super::*;
    use std::os::unix::fs::symlink;

    fn age(path: &Path, seconds: u64) {
        let time = SystemTime::now() - Duration::from_secs(seconds);
        fs::File::open(path).unwrap().set_modified(time).unwrap();
    }

    #[test]
    fn removes_only_empty_or_day_old_screenshot_folders() {
        let temp = tempfile::tempdir().unwrap();
        let root = temp.path();
        let make = |name: &str| {
            let path = root.join(name);
            fs::create_dir(&path).unwrap();
            path
        };
        let empty = make("ranslator-snapshot-AbC123");
        let old = make("ranslator-snapshot-old111");
        fs::write(old.join("shot.png"), b"png").unwrap();
        age(&old, 2 * 24 * 60 * 60);
        // In use: a recent screenshot.
        let recent = make("ranslator-snapshot-new111");
        fs::write(recent.join("shot.png"), b"png").unwrap();
        // A day old, but with a subfolder: not what Ranslator writes.
        let nested = make("ranslator-snapshot-nest11");
        fs::create_dir(nested.join("inner")).unwrap();
        age(&nested, 2 * 24 * 60 * 60);
        // Other names and other kinds of entries are never touched.
        let other = make("ranslator-snapshot-toolong");
        let unrelated = make("other-snapshot-AbC123");
        let kwin = make("ranslator-kwin-AbC123");
        fs::write(root.join("ranslator-snapshot-file11"), b"x").unwrap();
        let target = make("target");
        symlink(&target, root.join("ranslator-snapshot-link11")).unwrap();
        // A link inside a stale folder keeps the folder and the link's target.
        let linked = make("ranslator-snapshot-lnk111");
        fs::write(target.join("keep.txt"), b"keep").unwrap();
        symlink(target.join("keep.txt"), linked.join("shot.png")).unwrap();
        age(&linked, 2 * 24 * 60 * 60);

        assert_eq!(remove_stale(root, SystemTime::now()), 2);
        assert!(!empty.exists() && !old.exists());
        for kept in [
            &recent, &nested, &other, &unrelated, &kwin, &target, &linked,
        ] {
            assert!(kept.exists(), "{}", kept.display());
        }
        assert!(recent.join("shot.png").exists());
        assert!(target.join("keep.txt").exists());
        assert!(root.join("ranslator-snapshot-file11").is_file());
        assert!(fs::symlink_metadata(root.join("ranslator-snapshot-link11")).is_ok());
        // A day later the recent folder is stale too.
        let later = SystemTime::now() + STALE_AFTER + Duration::from_secs(60);
        assert_eq!(remove_stale(root, later), 1);
        assert!(!recent.exists());
    }

    #[test]
    fn a_missing_temporary_directory_is_not_an_error() {
        let temp = tempfile::tempdir().unwrap();
        assert_eq!(
            remove_stale(&temp.path().join("missing"), SystemTime::now()),
            0
        );
    }
}
