//! Settings → Restart now with real processes. The new process is started the way the old one
//! starts it (`RANSLATOR_RESTART_AFTER` names the old process): it must not hand its launch to
//! the running instance and exit, as a second `ranslator` normally does, but wait until that
//! process has exited and then run as the only instance.
//!
//! Every process gets its own home, configuration, data, cache, runtime and temporary
//! directories, so the single-instance lock and socket are private to the test; no display
//! (offscreen Qt) and no session bus. Only processes this test started are ever stopped.
#![cfg(all(target_os = "linux", not(core_only)))]

use std::{
    fs,
    os::unix::fs::PermissionsExt,
    path::PathBuf,
    process::{Child, Command, Stdio},
    time::{Duration, Instant},
};

struct Session {
    root: tempfile::TempDir,
    children: Vec<Child>,
}

impl Session {
    fn new() -> Self {
        let root = tempfile::tempdir().unwrap();
        for directory in [
            "home",
            "config/ranslator",
            "data",
            "cache",
            "runtime",
            "tmp",
        ] {
            fs::create_dir_all(root.path().join(directory)).unwrap();
        }
        let runtime = root.path().join("runtime");
        fs::set_permissions(&runtime, fs::Permissions::from_mode(0o700)).unwrap();
        // An online engine that is only contacted to translate, which never happens here.
        fs::write(
            root.path().join("config/ranslator/config.json"),
            r#"{"provider": "google", "welcome_shown": true}"#,
        )
        .unwrap();
        Self {
            root,
            children: vec![],
        }
    }
    fn path(&self, name: &str) -> PathBuf {
        self.root.path().join(name)
    }
    fn command(&self, args: &[&str], log: &str) -> Command {
        let mut command = Command::new(env!("CARGO_BIN_EXE_ranslator"));
        command
            .args(args)
            .env_clear()
            .env("PATH", std::env::var_os("PATH").unwrap_or_default())
            .env("LANG", "C.UTF-8")
            .env("HOME", self.path("home"))
            .env("TMPDIR", self.path("tmp"))
            .env("XDG_CONFIG_HOME", self.path("config"))
            .env("XDG_DATA_HOME", self.path("data"))
            .env("XDG_CACHE_HOME", self.path("cache"))
            .env("XDG_RUNTIME_DIR", self.path("runtime"))
            .env("QT_QPA_PLATFORM", "offscreen")
            .env(
                "DBUS_SESSION_BUS_ADDRESS",
                format!("unix:path={}", self.path("runtime/no-bus").display()),
            )
            .env("NO_AT_BRIDGE", "1")
            .stdin(Stdio::null())
            .stdout(Stdio::null())
            .stderr(fs::File::create(self.path(log)).unwrap());
        // Builds against a Qt outside the default library path (the portable builder's
        // /opt/ranslator/lib) find it only through the caller's LD_LIBRARY_PATH.
        if let Some(libraries) = std::env::var_os("LD_LIBRARY_PATH") {
            command.env("LD_LIBRARY_PATH", libraries);
        }
        command
    }
    /// Starts a process that keeps running; it is stopped when the session ends, if needed.
    fn start(&mut self, mut command: Command) -> u32 {
        let child = command.spawn().unwrap();
        let pid = child.id();
        self.children.push(child);
        pid
    }
    fn child(&mut self, pid: u32) -> &mut Child {
        self.children
            .iter_mut()
            .find(|child| child.id() == pid)
            .unwrap()
    }
    fn running(&mut self, pid: u32) -> bool {
        self.child(pid).try_wait().unwrap().is_none()
    }
    /// Waits for a process this test started to exit, and returns whether it succeeded.
    fn exited(&mut self, pid: u32) -> bool {
        let deadline = Instant::now() + Duration::from_secs(30);
        while Instant::now() < deadline {
            if let Some(status) = self.child(pid).try_wait().unwrap() {
                return status.success();
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        panic!("Process {pid} did not exit:\n{}", self.logs());
    }
    /// The process that holds the single-instance lock (QLockFile names it on the first line).
    fn instance(&self) -> Option<u32> {
        fs::read_to_string(self.path("runtime/ranslator.lock"))
            .ok()?
            .lines()
            .next()?
            .trim()
            .parse()
            .ok()
    }
    fn wait_for_instance(&self, pid: u32) {
        let deadline = Instant::now() + Duration::from_secs(30);
        while Instant::now() < deadline {
            if self.instance() == Some(pid) && self.path("runtime/ranslator.socket").exists() {
                return;
            }
            std::thread::sleep(Duration::from_millis(50));
        }
        panic!(
            "Process {pid} did not become the instance ({:?}):\n{}",
            self.instance(),
            self.logs()
        );
    }
    /// `ranslator --quit`: handed to the running instance, which quits.
    fn quit_instance(&self) {
        let status = self
            .command(&["--quit"], "quit.log")
            .status()
            .expect("ranslator --quit");
        assert!(
            status.success(),
            "--quit was not handed over:\n{}",
            self.logs()
        );
    }
    fn logs(&self) -> String {
        ["old.log", "new.log", "quit.log"]
            .iter()
            .map(|name| {
                format!(
                    "--- {name}\n{}",
                    fs::read_to_string(self.path(name)).unwrap_or_default()
                )
            })
            .collect()
    }
}

impl Drop for Session {
    fn drop(&mut self) {
        // Only this test's own children, after a failure.
        for child in &mut self.children {
            if child.try_wait().ok().flatten().is_none() {
                let _ = child.kill();
                let _ = child.wait();
            }
        }
    }
}

#[test]
fn restarted_process_waits_for_the_old_instance_then_takes_over() {
    let mut session = Session::new();
    let old = session.start(session.command(&["--background"], "old.log"));
    session.wait_for_instance(old);

    // What Settings → Restart now starts (native/desktop.cpp, native/ui.cpp).
    let mut restart = session.command(&["--settings", "--background"], "new.log");
    restart.env("RANSLATOR_RESTART_AFTER", old.to_string());
    let new = session.start(restart);
    // It reports to the old instance, which did not ask for a restart here and keeps running.
    // A plain second launch would hand --settings over and exit at once; this one waits.
    std::thread::sleep(Duration::from_secs(2));
    assert!(session.running(new), "{}", session.logs());
    assert!(session.running(old), "{}", session.logs());
    assert_eq!(session.instance(), Some(old));

    // Once the old process has exited, the new one is the instance and keeps running.
    session.quit_instance();
    assert!(session.exited(old), "{}", session.logs());
    session.wait_for_instance(new);
    std::thread::sleep(Duration::from_millis(500));
    assert!(session.running(new), "{}", session.logs());

    // It answers on the single-instance socket like any instance.
    session.quit_instance();
    assert!(session.exited(new), "{}", session.logs());
}

#[test]
fn a_second_launch_still_hands_over_to_the_running_instance() {
    let mut session = Session::new();
    let old = session.start(session.command(&["--background"], "old.log"));
    session.wait_for_instance(old);
    let second = session.start(session.command(&["--settings"], "new.log"));
    assert!(session.exited(second), "{}", session.logs());
    assert!(session.running(old));
    assert_eq!(session.instance(), Some(old));
    session.quit_instance();
    assert!(session.exited(old), "{}", session.logs());
}
