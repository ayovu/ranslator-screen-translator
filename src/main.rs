mod controller;
use anyhow::{Context, Result};
use ranslator::{config::Config, network, ocr, pronounce, provider, secrets, vocab};
use serde_json::{Value, json};
#[cfg(not(core_only))]
use std::ffi::{CStr, c_char};
use std::{
    ffi::CString,
    io::Read,
    sync::{Arc, OnceLock, atomic::AtomicBool},
};

static EVENTS: OnceLock<std::sync::mpsc::Sender<controller::Event>> = OnceLock::new();
const RESTART_VARIABLE: &str = "RANSLATOR_RESTART_AFTER";
#[cfg(all(target_os = "macos", not(core_only)))]
unsafe extern "C" {
    fn ranslator_vision_ocr(image: *const c_char, languages: *const c_char) -> i32;
    fn ranslator_vision_warm_up(languages: *const c_char) -> i32;
}
#[cfg(not(core_only))]
unsafe extern "C" {
    fn ranslator_ui_set_proxy_credentials(
        cb: extern "C" fn(*mut c_char, usize, *mut c_char, usize) -> bool,
    );
    fn ranslator_ui_run(
        config: *const c_char,
        callback: extern "C" fn(*const c_char),
        background: bool,
        smoke: *const c_char,
    ) -> i32;
    fn ranslator_ui_emit(event: *const c_char);
}
pub fn emit(value: Value) {
    #[cfg(not(core_only))]
    if let Ok(text) = CString::new(value.to_string()) {
        unsafe {
            ranslator_ui_emit(text.as_ptr());
        }
    }
    #[cfg(core_only)]
    let _ = value;
}
#[cfg(not(core_only))]
extern "C" fn on_ui_event(raw: *const c_char) {
    // The bridge lends a NUL-terminated UTF-8 buffer only for this callback.
    if raw.is_null() {
        return;
    }
    let data = unsafe { CStr::from_ptr(raw) };
    if let Ok(value) = serde_json::from_slice(data.to_bytes()) {
        if let Some(tx) = EVENTS.get() {
            let _ = tx.send(controller::Event::Ui(value));
        }
    }
}

/// Provides active proxy credentials directly to Qt WebEngine on `proxyAuthenticationRequired`
/// within this process so passwords are never placed in UI JSON or settings widgets.
#[cfg(not(core_only))]
extern "C" fn ranslator_proxy_credentials(
    user_buf: *mut c_char,
    user_cap: usize,
    pass_buf: *mut c_char,
    pass_cap: usize,
) -> bool {
    if user_buf.is_null() || pass_buf.is_null() || user_cap == 0 || pass_cap == 0 {
        return false;
    }
    let Some((user, pass)) = provider::http::current_proxy_credentials() else {
        return false;
    };
    let u = user.as_bytes();
    let p = pass.as_bytes();
    if u.len() + 1 > user_cap || p.len() + 1 > pass_cap || u.contains(&0) || p.contains(&0) {
        return false;
    }
    unsafe {
        std::ptr::copy_nonoverlapping(u.as_ptr().cast::<c_char>(), user_buf, u.len());
        *user_buf.add(u.len()) = 0;
        std::ptr::copy_nonoverlapping(p.as_ptr().cast::<c_char>(), pass_buf, p.len());
        *pass_buf.add(p.len()) = 0;
    }
    true
}
fn main() {
    if let Err(e) = run() {
        eprintln!("Ranslator: {e:#}");
        std::process::exit(1);
    }
}
fn run() -> Result<()> {
    // Settings → Restart now starts the new process with the process ID of the instance it
    // replaces (`restartVariable` in native/ui.cpp). It belongs to this process alone: programs
    // started later, including a later restart, must not inherit it.
    let replaces = std::env::var_os(RESTART_VARIABLE);
    if replaces.is_some() {
        // SAFETY: no other thread has been started yet.
        unsafe { std::env::remove_var(RESTART_VARIABLE) };
    }
    let replaces = replaces.and_then(|pid| pid.to_str()?.parse::<u32>().ok());
    let args: Vec<String> = std::env::args().skip(1).collect();
    #[cfg(all(target_os = "macos", not(core_only)))]
    if args.first().is_some_and(|arg| arg == ocr::VISION_OPTION) {
        let target = args
            .get(1)
            .context("Usage: ranslator --vision-ocr IMAGE|--warm-up [LANGUAGES]")?;
        let languages = CString::new(args.get(2).map_or("", String::as_str))?;
        std::process::exit(if target == ocr::WARM_UP_OPTION {
            unsafe { ranslator_vision_warm_up(languages.as_ptr()) }
        } else {
            let image = CString::new(target.as_str())?;
            unsafe { ranslator_vision_ocr(image.as_ptr(), languages.as_ptr()) }
        });
    }
    if args.iter().any(|a| a == "--help" || a == "-h") {
        println!(
            "Ranslator — native selection translation\n\n  ranslator                     Start in tray (popup mode)\n  ranslator --settings          Open settings\n  ranslator --window            Open full translator\n  ranslator --background        Start in tray\n  ranslator --translate-selection Translate the current selection (desktop keybinding command)\n  ranslator --select            Arm one selection (desktop keybinding command)\n  ranslator --listen            Toggle continuous selection\n  ranslator --snapshot          Capture screen (desktop keybinding command)\n  ranslator --screen-translate  Translate the whole screen in place\n  ranslator --visual-search     Select an area and search it on the web\n  ranslator --scan-qr           Scan the whole screen for QR codes, offline\n  ranslator --dictate           Dictate text into the translator\n  ranslator --look-up [WORD]    Look up a word: hear it, see how it is pronounced, translate it\n  ranslator --pronounce [--slow] WORD [LANG] Print a word's transcription and speak it\n  ranslator --toggle-window     Show or hide the full translator\n  ranslator --translate-clipboard Translate the clipboard in the full translator\n  ranslator --update-preview     Show the update window for the latest release\n  ranslator --translate [LANG]   Translate UTF-8 stdin\n  ranslator --image IMAGE        Open image in the OCR selection view\n  ranslator --quit               Quit the running app\n  ranslator --ocr IMAGE          Print OCR words as JSON\n  ranslator --doctor             Report dependencies and local models\n  ranslator --smoke-test PATH    Render widget to PNG, then exit\n  ranslator --design-preview DIR Render light/dark UI previews\n\nSettings: {}",
            Config::path().display()
        );
        return Ok(());
    }
    let mut config = Config::load()?;
    let cancel = Arc::new(AtomicBool::new(false));
    let passive_command = args.first().is_some_and(|arg| {
        matches!(
            arg.as_str(),
            "--doctor" | "--ocr" | "--smoke-test" | "--design-preview" | "--quit"
        )
    });
    if !passive_command {
        let _ = secrets::migrate_legacy_secrets(&mut config, &Config::path(), secrets::store());
        provider::http::configure(&config.network);
    }
    match args.first().map(String::as_str) {
        Some("--doctor") => {
            let resolved_proxy =
                network::resolve_proxy(&config.network, secrets::store(), false).ok();
            println!(
                "{}",
                json!({"platform": ranslator::platform::capabilities(), "config":Config::path(), "ocr_data":ocr::data_dir(&config), "english_ocr":ocr::data_dir(&config).join("eng.traineddata").exists(), "ocr_engine":ocr::engine(&config), "installed_ocr_models":ocr::installed_models(&config).keys().collect::<Vec<_>>(), "tesseract":std::process::Command::new(ocr::executable()).arg("--version").output().is_ok_and(|output| output.status.success()), "ollama_model":provider::local_model(), "wayland":std::env::var_os("WAYLAND_DISPLAY").is_some(), "secret_storage":{"keyring_available":secrets::store().available(), "backend":secrets::store().backend_name(), "api_key_storage":config.effective_api_key_storage().as_str(), "proxy_password_storage":config.network.effective_password_storage().as_str()}, "network":{"proxy_mode":config.network.proxy_mode, "source":resolved_proxy.as_ref().map(|p| p.source), "proxy":resolved_proxy.as_ref().and_then(|p| p.display_endpoint()), "warning":resolved_proxy.as_ref().and_then(|p| p.warning.clone())}, "pronunciation":pronounce::doctor(&config.pronunciation), "vocabulary":vocab::doctor()})
            );
            return Ok(());
        }
        Some("--translate") => {
            let mut text = String::new();
            std::io::stdin().take(65_537).read_to_string(&mut text)?;
            // A one-shot command cannot unload a model kept "until Ranslator quits".
            let mut config = config.clone();
            if config.ollama_keep_alive == "quit" {
                config.ollama_keep_alive = "5m".into();
            }
            let result = provider::translate(
                &config,
                &text,
                None,
                args.get(1).map(String::as_str),
                &cancel,
            )?;
            println!("{}", result.text);
            return Ok(());
        }
        Some("--pronounce") => {
            return pronounce::command_line(&config.pronunciation, &args[1..]);
        }
        Some("--ocr") => {
            let path = args.get(1).context("Usage: ranslator --ocr IMAGE")?;
            println!(
                "{}",
                serde_json::to_string(&ocr::recognize(
                    &config,
                    std::path::Path::new(path),
                    &cancel
                )?)?
            );
            return Ok(());
        }
        Some(
            "--settings"
            | "--window"
            | "--background"
            | "--smoke-test"
            | "--design-preview"
            | "--image"
            | "--quit"
            | "--translate-selection"
            | "--select"
            | "--listen"
            | "--snapshot"
            | "--screen-translate"
            | "--visual-search"
            | "--scan-qr"
            | "--dictate"
            | "--look-up"
            | "--toggle-window"
            | "--translate-clipboard"
            | "--update-preview",
        )
        | None => (),
        Some(other) => anyhow::bail!("Unknown option: {other}. Use --help."),
    }
    let (tx, rx) = std::sync::mpsc::channel();
    let _ = EVENTS.set(tx.clone());
    let mut startup = config.for_ui(secrets::store())?;
    // Restart now keeps the options that say how Ranslator runs (native/desktop.cpp).
    startup["_arguments"] = json!(args);
    if let Some(pid) = replaces {
        startup["_restart_after"] = json!(pid);
    }
    if args.first().is_some_and(|arg| arg == "--design-preview") {
        let directory = args
            .get(1)
            .context("Usage: ranslator --design-preview DIRECTORY")?;
        std::fs::create_dir_all(directory)?;
        startup["_design_preview"] = json!(std::fs::canonicalize(directory)?);
    }
    if args.first().is_some_and(|arg| arg == "--image") {
        startup["_image"] = json!(std::fs::canonicalize(
            args.get(1).context("Usage: ranslator --image PATH")?
        )?);
    }
    if args.first().is_some_and(|arg| arg == "--settings") {
        startup["_settings"] = json!(true);
    }
    if args.first().is_some_and(|arg| arg == "--window") {
        startup["_window"] = json!(true);
    }
    if args.first().is_some_and(|arg| arg == "--quit") {
        startup["_quit"] = json!(true);
    }
    match args.first().map(String::as_str) {
        Some("--translate-selection") => startup["_action"] = json!("translate_selection"),
        Some("--select") => startup["_action"] = json!("once"),
        Some("--listen") => startup["_action"] = json!("continuous"),
        Some("--snapshot") => startup["_action"] = json!("snapshot"),
        Some("--screen-translate") => startup["_action"] = json!("screen_translate"),
        Some("--visual-search") => startup["_action"] = json!("visual_search"),
        Some("--scan-qr") => startup["_action"] = json!("scan_qr"),
        Some("--dictate") => startup["_action"] = json!("dictate"),
        Some("--look-up") => {
            startup["_action"] = json!("look_up_word");
            // Several words are one phrase: `ranslator --look-up take off`.
            startup["_word"] = json!(args[1..].join(" "));
        }
        Some("--toggle-window") => startup["_action"] = json!("show_window"),
        Some("--translate-clipboard") => startup["_action"] = json!("translate_clipboard"),
        Some("--update-preview") => startup["_action"] = json!("update_preview"),
        _ => (),
    }
    let settings = CString::new(startup.to_string())?;
    let smoke = CString::new(
        if args
            .first()
            .is_some_and(|s| s == "--smoke-test" || s == "--design-preview")
        {
            args.get(1).context("Provide a PNG output path")?.as_str()
        } else {
            ""
        },
    )?;
    // Screenshot folders of a Ranslator that was killed. Render-only runs leave them alone.
    if !args
        .first()
        .is_some_and(|arg| matches!(arg.as_str(), "--smoke-test" | "--design-preview" | "--quit"))
    {
        ranslator::tempdirs::clean_up_at_startup();
    }
    let worker = std::thread::spawn(move || controller::run(config, tx, rx));
    #[cfg(not(core_only))]
    let status = unsafe {
        ranslator_ui_set_proxy_credentials(ranslator_proxy_credentials);
        ranslator_ui_run(
            settings.as_ptr(),
            on_ui_event,
            args.iter().any(|a| a == "--background"),
            smoke.as_ptr(),
        )
    };
    #[cfg(core_only)]
    let status = {
        let _ = (settings, smoke);
        eprintln!("UI disabled in core-only build");
        1
    };
    let _ = EVENTS
        .get()
        .unwrap()
        .send(controller::Event::Ui(json!({"type":"quit"})));
    let _ = worker.join();
    if status != 0 {
        anyhow::bail!("Desktop UI exited with status {status}");
    }
    Ok(())
}
