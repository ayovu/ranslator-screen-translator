//! Run user-installed commands in their own environment, including from Flatpak.
//! Prompts and arguments remain argv/stdin data; the fixed shell supervisor never
//! evaluates them as shell source.
use crate::process::{self, Cancellation};
use anyhow::{Context, Result, bail};
use std::{
    ffi::OsString,
    path::{Path, PathBuf},
    process::Command,
    time::Duration,
};

pub fn sandboxed() -> bool {
    cfg!(target_os = "linux") && Path::new("/.flatpak-info").exists()
}

// Which program a name means, for every host program looked up or run by name (CLI runtimes,
// Voxtype, whisper.cpp, ffmpeg); discovery and execution resolve names the same way:
//
// 1. An absolute path from the settings (a CLI runtime's executable, the custom dictation
//    command) is used as it is. Ranslator installs no programs of its own, so no location
//    managed by the application comes before the user's.
// 2. Otherwise the first match in the session's PATH, where the per-user and package-manager
//    directories below that the session's PATH lacks come first, in this order. A desktop
//    session's PATH often omits them, while the profile of the user's shell puts them in front
//    of the system directories (~/.local/bin in distribution profiles, ~/.cargo/bin, Bun, nvm,
//    Homebrew and Nix in their installers' snippets). A program the user installed for
//    themselves therefore wins over the distribution's copy, as it does in their terminal,
//    instead of /usr/bin always winning. A directory the PATH already lists keeps its place:
//    a PATH that puts /usr/bin before ~/.local/bin on purpose is respected.
//
// Never source shell startup files to learn the real order: those may be interactive or
// execute commands. Versions are not compared either: that would start every copy found, and
// the PATH order is the user's own choice.
const SEARCH_PATH: &str = r#"
prefix=
for directory in "$HOME/.local/bin" "$HOME/.npm-global/bin" "$HOME/.opencode/bin" \
    "$HOME/.bun/bin" "$HOME/.cargo/bin" "$HOME/.volta/bin" "$HOME/.asdf/shims" \
    "$HOME/.local/share/mise/shims" "$HOME/.nix-profile/bin" \
    "$HOME/.local/state/nix/profile/bin" /opt/homebrew/bin /usr/local/bin \
    /opt/local/bin /run/current-system/sw/bin /nix/var/nix/profiles/default/bin \
    "$HOME"/.nvm/versions/node/*/bin "$HOME"/.fnm/node-versions/*/installation/bin \
    "$HOME"/.local/share/fnm/node-versions/*/installation/bin; do
    case ":$PATH::$prefix" in
        *":$directory:"* | *":$directory/:"*) continue ;;
    esac
    if [ -d "$directory" ]; then prefix="$prefix$directory:"; fi
done
# Never an empty entry, which would search the working directory.
if [ -n "$prefix" ]; then PATH="${prefix%:}${PATH:+:$PATH}"; fi
export PATH
"#;

/// The shell that runs Ranslator's own helper scripts, such as the program lookup.
const HELPER_SHELL: &str = "/bin/sh";

// An absolute executable's own directory goes first, so a CLI finds the programs installed
// beside it (npm's node). The helper shell is not such a program: putting /bin first would make
// every lookup it runs find /bin/voxtype (/usr/bin on merged-/usr systems) before the user's.
const EXECUTABLE_PATH: &str = r#"
case "$1" in
    /bin/sh) ;;
    /*) PATH="${1%/*}:$PATH"; export PATH ;;
esac
"#;

// flatpak-spawn --watch-bus sends SIGINT, which CLIs and their children can
// ignore. This host process owns a fresh process group; its traps and normal
// completion kill that entire group with SIGKILL. The real command's exit code
// is recorded first, in a private directory visible in both namespaces.
const SUPERVISOR: &str = r#"
status_file=$1
working_directory=$2
shift 2
trap 'trap "" HUP INT TERM; kill -KILL -$$' HUP INT TERM
finish() {
    printf '%s\n' "$1" > "$status_file"
    kill -KILL -$$
}
if [ -n "$working_directory" ]; then
    cd "$working_directory" || finish 125
else
    cd "$HOME" || finish 125
fi
case "$1" in
    /bin/sh) ;;
    /*) PATH="${1%/*}:$PATH"; export PATH ;;
esac
exec 3<&0
"$@" <&3 3<&- &
runtime_pid=$!
exec 3<&-
wait "$runtime_pid"
finish "$?"
"#;

/// Flatpak's private cache has the same absolute path on the host. Its private
/// /tmp does not, so a normal tempfile directory cannot be a host CLI's cwd.
pub(crate) fn workspace() -> Result<tempfile::TempDir> {
    if !sandboxed() {
        return tempfile::tempdir().context("Could not create a runtime workspace");
    }
    let cache = std::env::var_os("XDG_CACHE_HOME")
        .map(PathBuf::from)
        .context("Flatpak did not provide its shared cache directory")?;
    if !cache.is_absolute() {
        bail!("Flatpak cache directory must be an absolute path");
    }
    let parent = cache.join("ranslator/runtime");
    std::fs::create_dir_all(&parent).context("Could not create a host runtime workspace")?;
    tempfile::Builder::new()
        .prefix("job-")
        .tempdir_in(parent)
        .context("Could not create a private host runtime workspace")
}

fn appimage_directory() -> Option<PathBuf> {
    std::env::var_os("APPDIR").map(PathBuf::from).or_else(|| {
        std::env::current_exe()
            .ok()
            .filter(|path| {
                std::env::var_os("APPIMAGE").is_some() && path.ends_with("usr/bin/ranslator")
            })
            .and_then(|path| path.parent()?.parent()?.parent().map(Path::to_owned))
    })
}

/// The bundle AppRun started from (portable archive, AUR -bin package or AppImage).
fn bundle_directory() -> Option<PathBuf> {
    std::env::var_os("RANSLATOR_BUNDLE")
        .filter(|directory| !directory.is_empty())
        .map(PathBuf::from)
        .or_else(appimage_directory)
}

/// Search paths packaging/appimage/AppRun points at the bundle.
const BUNDLE_PATHS: [&str; 4] = [
    "PATH",
    "LD_LIBRARY_PATH",
    "QT_PLUGIN_PATH",
    "QT_QPA_PLATFORM_PLUGIN_PATH",
];

/// What a host program's environment needs instead of ours inside a bundle: every variable
/// AppRun changed, with the original value it recorded as `RANSLATOR_HOST_<NAME>`, or `None`
/// to unset it. A host program must not load the bundle's libraries: its older libsystemd
/// breaks the system's libmount (native/desktop.cpp does the same for the UI's programs).
/// Without AppRun's records (another AppImage launcher) only bundle entries are dropped.
fn host_environment(
    var: impl Fn(&str) -> Option<OsString>,
    bundle: Option<&Path>,
) -> Vec<(String, Option<OsString>)> {
    let Some(bundle) = bundle else {
        return vec![];
    };
    let recorded = var("RANSLATOR_BUNDLE").is_some_and(|directory| !directory.is_empty());
    let mut changes = vec![];
    for name in BUNDLE_PATHS.into_iter().chain([
        "QT_QPA_PLATFORMTHEME",
        "QTWEBENGINEPROCESS_PATH",
        "QTWEBENGINE_RESOURCES_PATH",
        "QTWEBENGINE_LOCALES_PATH",
    ]) {
        let record = format!("RANSLATOR_HOST_{name}");
        if let Some(original) = var(&record) {
            changes.push((name.to_owned(), Some(original)));
        } else if recorded {
            changes.push((name.to_owned(), None));
        } else if let Some(value) = var(name).filter(|_| BUNDLE_PATHS.contains(&name)) {
            let kept: Vec<_> = std::env::split_paths(&value)
                .filter(|path| !path.as_os_str().is_empty() && !path.starts_with(bundle))
                .collect();
            let kept = std::env::join_paths(kept)
                .ok()
                .filter(|kept| !kept.is_empty());
            changes.push((name.to_owned(), kept));
        }
        changes.push((record, None));
    }
    changes.push(("RANSLATOR_BUNDLE".to_owned(), None));
    changes
}

fn native_path() -> OsString {
    let bundle = bundle_directory();
    let paths = std::env::var_os("PATH").unwrap_or_default();
    let paths = std::env::split_paths(&paths).filter(|path| {
        !bundle
            .as_ref()
            .is_some_and(|bundle| path.starts_with(bundle))
    });
    std::env::join_paths(paths).unwrap_or_default()
}

fn prepare_native(command: &mut Command) {
    // Bundled libraries and Qt plugins must not replace a host CLI's own. Values the caller
    // set on the command are kept.
    let bundle = bundle_directory();
    for (name, value) in host_environment(|name| std::env::var_os(name), bundle.as_deref()) {
        if command.get_envs().any(|(set, _)| set == name.as_str()) {
            continue;
        }
        match value {
            Some(value) => command.env(name, value),
            None => command.env_remove(name),
        };
    }
}

pub fn run(
    command: &mut Command,
    input: Vec<u8>,
    timeout: Duration,
    cancel: &Cancellation,
) -> Result<Vec<u8>> {
    if !sandboxed() {
        prepare_native(command);
        // Apply the same search-path extension as the Flatpak bridge. Argument
        // vectors are retained verbatim, even for custom executable paths.
        let mut wrapper = Command::new("/bin/sh");
        wrapper
            .arg("-c")
            .arg(format!("{SEARCH_PATH}\n{EXECUTABLE_PATH}\nexec \"$@\""))
            .arg("ranslator-runtime")
            .arg(command.get_program())
            .args(command.get_args())
            .env("PATH", native_path());
        for (name, value) in command.get_envs() {
            if let Some(value) = value {
                wrapper.env(name, value);
            } else {
                wrapper.env_remove(name);
            }
        }
        if let Some(directory) = command.get_current_dir() {
            wrapper.current_dir(directory);
        }
        return process::run(&mut wrapper, input, timeout, cancel);
    }
    run_flatpak(command, input, timeout, cancel)
}

#[cfg(unix)]
fn run_flatpak(
    command: &Command,
    input: Vec<u8>,
    timeout: Duration,
    cancel: &Cancellation,
) -> Result<Vec<u8>> {
    use std::os::unix::process::ExitStatusExt;
    let workspace = workspace()?;
    let status_file = workspace.path().join("exit-status");
    let mut proxy = Command::new("/usr/bin/flatpak-spawn");
    // This helper belongs to the Flatpak runtime, not our Qt bundle. Loading
    // /app/lib's GLib into it can mix incompatible GLib/GObject versions.
    // The host command still receives its original host environment below.
    proxy.env_remove("LD_LIBRARY_PATH");
    proxy.args(["--host", "--watch-bus", "--directory=/"]);
    // Only explicitly set values cross the sandbox boundary. In particular,
    // sandbox HOME, XDG_*, PATH and library paths must not replace host values.
    for (name, value) in command.get_envs() {
        let mut argument = OsString::from(if value.is_some() {
            "--env="
        } else {
            "--unset-env="
        });
        argument.push(name);
        if let Some(value) = value {
            argument.push("=");
            argument.push(value);
        }
        proxy.arg(argument);
    }
    proxy
        .args(["--", "/bin/sh", "-c"])
        .arg(format!("{SEARCH_PATH}\n{SUPERVISOR}"))
        .arg("ranslator-host-runtime")
        .arg(&status_file)
        .arg(command.get_current_dir().unwrap_or(Path::new("")))
        .arg(command.get_program())
        .args(command.get_args());
    let mut output = process::run_capture(&mut proxy, input, timeout, cancel)?;
    let status = std::fs::read_to_string(&status_file)
        .ok()
        .and_then(|value| value.trim().parse::<u8>().ok());
    if let Some(status) = status {
        output.status = std::process::ExitStatus::from_raw(i32::from(status) << 8);
    } else if output.status.success() {
        bail!("The host runtime supervisor did not report an exit status.");
    }
    process::check_output(output)
}

#[cfg(not(unix))]
fn run_flatpak(
    _command: &Command,
    _input: Vec<u8>,
    _timeout: Duration,
    _cancel: &Cancellation,
) -> Result<Vec<u8>> {
    bail!("Flatpak host commands are only available on Linux")
}

/// The absolute path each name runs as with [`run`] (see `SEARCH_PATH` for the order), or
/// `None` when it is not installed.
pub fn find_programs(names: &[&str]) -> Result<Vec<Option<PathBuf>>> {
    find_programs_with(names, &[])
}

/// [`find_programs`] with `environment` set for the lookup (tests use their own HOME and PATH).
fn find_programs_with(
    names: &[&str],
    environment: &[(&str, &std::ffi::OsStr)],
) -> Result<Vec<Option<PathBuf>>> {
    if names.is_empty() {
        return Ok(vec![]);
    }
    let cancel = std::sync::Arc::new(std::sync::atomic::AtomicBool::new(false));
    let mut command = Command::new(HELPER_SHELL);
    command
        .args(["-c", "for name do path=$(command -v \"$name\" 2>/dev/null) || path=; printf '%s\\0' \"$path\"; done", "ranslator-discovery"])
        .args(names)
        .envs(environment.iter().copied());
    let output = run(&mut command, vec![], Duration::from_secs(4), &cancel)?;
    let output = output
        .strip_suffix(&[0])
        .context("The runtime lookup returned an invalid result")?;
    let entries: Vec<_> = output.split(|byte| *byte == 0).collect();
    if entries.len() != names.len() {
        bail!("The runtime lookup returned an incomplete result");
    }
    entries
        .into_iter()
        .map(|entry| {
            if entry.is_empty() {
                Ok(None)
            } else {
                let path =
                    String::from_utf8(entry.to_vec()).context("Runtime path must be UTF-8")?;
                let path = PathBuf::from(path);
                Ok(path.is_absolute().then_some(path))
            }
        })
        .collect()
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::HashMap;

    fn lookup(values: &[(&str, &str)]) -> impl Fn(&str) -> Option<OsString> {
        let values: HashMap<String, OsString> = values
            .iter()
            .map(|(name, value)| (name.to_string(), OsString::from(value)))
            .collect();
        move |name| values.get(name).cloned()
    }

    fn change<'a>(
        changes: &'a [(String, Option<OsString>)],
        name: &str,
    ) -> Option<&'a Option<OsString>> {
        changes
            .iter()
            .find(|(changed, _)| changed == name)
            .map(|(_, value)| value)
    }

    #[test]
    fn apprun_records_are_restored_and_unset_variables_removed() {
        let changes = host_environment(
            lookup(&[
                ("RANSLATOR_BUNDLE", "/opt/ranslator"),
                ("RANSLATOR_HOST_PATH", "/usr/bin"),
                ("RANSLATOR_HOST_QT_QPA_PLATFORMTHEME", "kde"),
                ("PATH", "/opt/ranslator/usr/bin:/usr/bin"),
                ("LD_LIBRARY_PATH", "/opt/ranslator/usr/lib"),
                ("QT_PLUGIN_PATH", "/opt/ranslator/usr/plugins"),
            ]),
            Some(Path::new("/opt/ranslator")),
        );
        assert_eq!(change(&changes, "PATH"), Some(&Some("/usr/bin".into())));
        assert_eq!(
            change(&changes, "QT_QPA_PLATFORMTHEME"),
            Some(&Some("kde".into()))
        );
        assert_eq!(change(&changes, "LD_LIBRARY_PATH"), Some(&None));
        assert_eq!(change(&changes, "QT_PLUGIN_PATH"), Some(&None));
        assert_eq!(change(&changes, "RANSLATOR_HOST_PATH"), Some(&None));
        assert_eq!(change(&changes, "RANSLATOR_BUNDLE"), Some(&None));
    }

    #[test]
    fn a_users_library_path_is_restored_exactly() {
        let changes = host_environment(
            lookup(&[
                ("RANSLATOR_BUNDLE", "/opt/ranslator"),
                ("RANSLATOR_HOST_LD_LIBRARY_PATH", "/home/user/lib"),
                ("LD_LIBRARY_PATH", "/opt/ranslator/usr/lib:/home/user/lib"),
            ]),
            Some(Path::new("/opt/ranslator")),
        );
        assert_eq!(
            change(&changes, "LD_LIBRARY_PATH"),
            Some(&Some("/home/user/lib".into()))
        );
    }

    #[test]
    fn without_records_only_bundle_entries_are_dropped() {
        let changes = host_environment(
            lookup(&[
                ("APPDIR", "/tmp/.mount_r"),
                ("LD_LIBRARY_PATH", "/tmp/.mount_r/usr/lib:/home/user/lib"),
                ("QT_PLUGIN_PATH", "/tmp/.mount_r/usr/plugins"),
                ("QT_QPA_PLATFORMTHEME", "gtk3"),
            ]),
            Some(Path::new("/tmp/.mount_r")),
        );
        assert_eq!(
            change(&changes, "LD_LIBRARY_PATH"),
            Some(&Some("/home/user/lib".into()))
        );
        assert_eq!(change(&changes, "QT_PLUGIN_PATH"), Some(&None));
        assert_eq!(change(&changes, "QT_QPA_PLATFORMTHEME"), None);
    }

    /// A home and a system directory, each with an executable `name` that prints where it is.
    #[cfg(unix)]
    struct Installs {
        _root: tempfile::TempDir,
        home: PathBuf,
        user: PathBuf,
        system: PathBuf,
    }
    #[cfg(unix)]
    impl Installs {
        fn new(names: &[&str]) -> Self {
            use std::os::unix::fs::PermissionsExt;
            let root = tempfile::tempdir().unwrap();
            let home = root.path().join("home");
            let user = home.join(".local/bin");
            let system = root.path().join("usr/bin");
            for directory in [&user, &system] {
                std::fs::create_dir_all(directory).unwrap();
                for name in names {
                    let program = directory.join(name);
                    std::fs::write(
                        &program,
                        format!("#!/bin/sh\nprintf '%s' '{}'\n", program.display()),
                    )
                    .unwrap();
                    std::fs::set_permissions(&program, std::fs::Permissions::from_mode(0o755))
                        .unwrap();
                }
            }
            Self {
                _root: root,
                home,
                user,
                system,
            }
        }
        fn path(&self, directories: &[&Path]) -> OsString {
            std::env::join_paths(directories).unwrap()
        }
        fn find(&self, name: &str, path: &OsString) -> Option<PathBuf> {
            find_programs_with(
                &[name],
                &[("HOME", self.home.as_os_str()), ("PATH", path.as_os_str())],
            )
            .unwrap()
            .remove(0)
        }
        /// What running `name` through [`run`] starts.
        fn run(&self, name: &str, path: &OsString) -> String {
            let mut command = Command::new(name);
            command.env("HOME", &self.home).env("PATH", path);
            let output = run(
                &mut command,
                vec![],
                Duration::from_secs(5),
                &Default::default(),
            )
            .unwrap();
            String::from_utf8(output).unwrap()
        }
        /// The PATH a host program receives.
        fn effective_path(&self, path: &OsString) -> Vec<String> {
            let mut command = Command::new(HELPER_SHELL);
            command
                .args(["-c", "printf '%s' \"$PATH\""])
                .env("HOME", &self.home)
                .env("PATH", path);
            let output = run(
                &mut command,
                vec![],
                Duration::from_secs(5),
                &Default::default(),
            )
            .unwrap();
            String::from_utf8(output)
                .unwrap()
                .split(':')
                .map(str::to_owned)
                .collect()
        }
    }

    #[cfg(unix)]
    #[test]
    fn a_users_own_install_wins_over_the_systems_when_the_session_path_lacks_it() {
        let tool = "ranslator-fixture-voxtype";
        let installs = Installs::new(&[tool]);
        // A desktop session's PATH without ~/.local/bin, unlike the user's terminal.
        let path = installs.path(&[&installs.system]);
        let found = installs.find(tool, &path).unwrap();
        assert_eq!(found, installs.user.join(tool));
        // Running the name starts the program discovery reported.
        assert_eq!(installs.run(tool, &path), found.to_string_lossy());
        let order = installs.effective_path(&path);
        let position = |directory: &Path| {
            order
                .iter()
                .position(|entry| Path::new(entry) == directory)
                .unwrap()
        };
        assert!(position(&installs.user) < position(&installs.system));
    }

    #[cfg(unix)]
    #[test]
    fn the_session_path_order_is_kept_when_it_lists_both_directories() {
        let tool = "ranslator-fixture-voxtype";
        let installs = Installs::new(&[tool]);
        let user_first = installs.path(&[&installs.user, &installs.system]);
        assert_eq!(
            installs.find(tool, &user_first).unwrap(),
            installs.user.join(tool)
        );
        // Someone who put the system directory first on purpose keeps it first.
        let system_first = installs.path(&[&installs.system, &installs.user]);
        let found = installs.find(tool, &system_first).unwrap();
        assert_eq!(found, installs.system.join(tool));
        assert_eq!(installs.run(tool, &system_first), found.to_string_lossy());
        let order = installs.effective_path(&system_first);
        let user = installs.user.to_string_lossy();
        assert_eq!(
            order.iter().filter(|entry| **entry == user).count(),
            1,
            "{order:?}"
        );
    }

    #[cfg(unix)]
    #[test]
    fn the_lookup_shell_does_not_put_bin_before_the_users_path() {
        // /bin/sh runs the lookup; /bin must not come first because of that. A user's own `sh`
        // stands for any program that /bin (or /usr/bin, its target on merged-/usr systems)
        // also has.
        let installs = Installs::new(&["sh"]);
        let path = installs.path(&[&installs.user, &installs.system]);
        assert_eq!(
            installs.find("sh", &path).unwrap(),
            installs.user.join("sh")
        );
    }

    #[cfg(unix)]
    #[test]
    fn the_extended_path_never_has_an_empty_entry() {
        let installs = Installs::new(&[]);
        for path in [
            OsString::new(),
            installs.path(&[&installs.system]),
            installs.path(&[&installs.user, &installs.system]),
        ] {
            let order = installs.effective_path(&path);
            assert!(
                order.iter().all(|entry| !entry.is_empty()),
                "{path:?} became {order:?}"
            );
        }
        // Missing directories are not added.
        let empty_home = tempfile::tempdir().unwrap();
        let mut command = Command::new(HELPER_SHELL);
        command
            .args(["-c", "printf '%s' \"$PATH\""])
            .env("HOME", empty_home.path())
            .env("PATH", &installs.system);
        let output = run(
            &mut command,
            vec![],
            Duration::from_secs(5),
            &Default::default(),
        )
        .unwrap();
        let output = String::from_utf8(output).unwrap();
        assert!(!output.contains(&*empty_home.path().to_string_lossy()));
    }

    #[test]
    fn outside_a_bundle_nothing_changes() {
        let changes = host_environment(
            lookup(&[
                ("LD_LIBRARY_PATH", "/home/user/lib"),
                ("RANSLATOR_HOST_PATH", "/stale"),
            ]),
            None,
        );
        assert!(changes.is_empty());
    }
}
