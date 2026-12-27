use ranslator::{
    config::Config,
    dictionary, history, network, ocr, packs,
    process::Cancellation,
    pronounce, provider, secrets, snapshot,
    state::{ListenMode, SelectionState, TapCounter, canonical_modifier},
    updates, vocab,
};
use serde_json::{Value, json};
use std::{
    collections::BTreeMap,
    sync::{
        Arc,
        atomic::{AtomicBool, Ordering},
        mpsc::{self, Receiver, Sender},
    },
    time::{Duration, Instant},
};

pub enum Event {
    Ui(Value),
    // Sent by the Wayland selection and modifier watchers; other platforms only match them.
    #[cfg_attr(not(target_os = "linux"), allow(dead_code))]
    Selection(u64, Result<String, String>),
    #[cfg_attr(not(target_os = "linux"), allow(dead_code))]
    Modifier(String),
    #[cfg_attr(not(target_os = "linux"), allow(dead_code))]
    Capability(String),
    Completed(u64, Value),
    OcrCompleted(u64, Value),
    RegionUpdate(snapshot::Key, Value),
    RegionCompleted(snapshot::Key, Value),
    Models(u64, Result<Vec<String>, String>),
    Packs(u64, Result<(), String>),
    Dictionary(u64, Value),
    /// Automatic mode's look for a local model finished (see [`App::detect`]).
    Resolved(u64, Box<Config>),
}
/// How long typed text must stay unchanged before its dictionary entry is looked up.
const DICTIONARY_TYPING_PAUSE_MS: u64 = 700;
/// Most translation workers one provider may have running: the current request and replaced
/// ones still waiting for an HTTP answer that cannot be interrupted. A new request starts at
/// once below this; above it, it waits for the oldest to finish or reach its timeout, so a
/// slow service never collects an unbounded number of abandoned requests.
const TRANSLATION_WORKERS: usize = 3;
/// Automatic mode looks for a local model again when it translates and the last look is older
/// than this, so an Ollama started after Ranslator is used without restarting Ranslator.
const AUTOMATIC_RECHECK: Duration = Duration::from_secs(60);
/// A local model is being loaded in the background; see [`warm_up`].
static WARMING: AtomicBool = AtomicBool::new(false);

/// Loads the local Ollama model in the background when `resolved` translates with one, so the
/// first translation does not wait for the model to load. At most one load runs at a time.
fn warm_up(resolved: &Config) {
    if resolved.provider != "ollama" || WARMING.swap(true, Ordering::AcqRel) {
        return;
    }
    let resolved = resolved.clone();
    std::thread::spawn(move || {
        if let Err(error) = provider::warm_up(&resolved) {
            eprintln!("Ranslator: could not load the Ollama model in advance: {error:#}");
        }
        WARMING.store(false, Ordering::Release);
    });
}

/// Waits `pause`, returning false as soon as the job is cancelled.
fn settle(cancel: &Cancellation, pause: Duration) -> bool {
    let deadline = Instant::now() + pause;
    while Instant::now() < deadline {
        if cancel.load(Ordering::Relaxed) {
            return false;
        }
        std::thread::sleep(Duration::from_millis(25));
    }
    !cancel.load(Ordering::Relaxed)
}

/// Whether a request comes from Look up a word. Its id begins with this prefix; History records
/// it as typed text.
fn is_lookup(request_id: &str) -> bool {
    request_id.starts_with("lookup-")
}

/// Translates a request. A selection or a looked-up word goes to the target remembered from the
/// user's last manual choice; text already in that language follows the preferred/fallback rule
/// instead (see `provider::translate_preferring`).
fn translate_selection_aware(
    config: &Config,
    text: &str,
    source: &str,
    target: &str,
    request_id: &str,
    cancel: &Cancellation,
) -> anyhow::Result<provider::Translation> {
    if history::origin(request_id) == "selection" || is_lookup(request_id) {
        provider::translate_preferring(config, text, source, target, cancel)
    } else {
        provider::translate(config, text, Some(source), Some(target), cancel)
    }
}

#[derive(Clone)]
enum Work {
    Translation {
        text: String,
        source: String,
        target: String,
        request_id: String,
    },
    Ocr(String),
}
/// The newest job of one kind (translation or OCR) and the workers still running. Only the
/// newest job's result is shown: a new job cancels the previous one at once, and a replaced
/// worker's late result is discarded by its generation.
struct Jobs {
    generation: u64,
    cancel: Cancellation,
    pending: Option<(u64, Config, Work)>,
    /// Running workers: generation and lane. A replaced worker stays here, cancelled, until it
    /// returns; a process stops at once, an HTTP request when its answer or timeout arrives.
    running: Vec<(u64, String)>,
    /// Most running workers per lane before a new job waits for one to return.
    per_lane: usize,
    tx: Sender<Event>,
    ocr: bool,
}
impl Jobs {
    fn new(tx: Sender<Event>, ocr: bool) -> Self {
        Self {
            generation: 0,
            cancel: Arc::new(AtomicBool::new(false)),
            pending: None,
            running: Vec::new(),
            // Tesseract stops as soon as it is cancelled, and parallel OCR runs would compete
            // for the processor; translations start without waiting for a replaced request.
            per_lane: if ocr { 1 } else { TRANSLATION_WORKERS },
            tx,
            ocr,
        }
    }
    fn stop(&mut self) {
        self.generation += 1;
        self.cancel.store(true, Ordering::Relaxed);
        self.pending = None;
    }
    fn submit(&mut self, config: &Config, work: Work) {
        self.stop();
        self.pending = Some((self.generation, config.clone(), work));
        self.dispatch();
        crate::emit(json!({"type":"busy", "text": if self.pending.is_some() {
            "Waiting for previous request to stop…"
        } else {
            "Working…"
        }}));
    }
    /// Workers that share a lane share a service: a translation provider (the Automatic
    /// engine it starts with), or Tesseract.
    fn lane(config: &Config, work: &Work) -> String {
        match work {
            Work::Translation { .. } => config.provider.clone(),
            Work::Ocr(_) => "ocr".into(),
        }
    }
    /// A worker returned. Returns whether its result belongs to the newest job.
    fn finish(&mut self, id: u64) -> bool {
        if let Some(index) = self.running.iter().position(|(running, _)| *running == id) {
            self.running.remove(index);
        }
        id == self.generation
    }
    fn dispatch(&mut self) {
        let Some((id, config, work)) = self.pending.take() else {
            return;
        };
        let lane = Self::lane(&config, &work);
        if self
            .running
            .iter()
            .filter(|(_, running)| *running == lane)
            .count()
            >= self.per_lane
        {
            self.pending = Some((id, config, work));
            return;
        }
        self.running.push((id, lane));
        self.cancel = Arc::new(AtomicBool::new(false));
        let cancel = self.cancel.clone();
        let tx = self.tx.clone();
        let is_ocr = self.ocr;
        std::thread::spawn(move || {
            let request_id = match &work {
                Work::Translation { request_id, .. } => Some(request_id.clone()),
                Work::Ocr(_) => None,
            };
            // Automatic mode has not finished looking for a local model (Ranslator has just
            // started, or its settings were saved): this worker waits for its own look, which
            // gives up after a few seconds, rather than send text online that a local model
            // should translate. The controller never waits for it.
            let config = if matches!(work, Work::Translation { .. }) {
                provider::resolve_auto(&config)
            } else {
                config
            };
            let mut lookup = None;
            let result = match work {
                Work::Translation { text, source, target, request_id } => translate_selection_aware(&config, &text, &source, &target, &request_id, &cancel)
                    // A request replaced by a newer one (typing, a new selection) is not history.
                    .inspect(|r| if !cancel.load(Ordering::Relaxed) { history::record(&config, history::origin(&request_id), &text, (&source, &target), r) })
                    .inspect(|r| lookup = dictionary::Request::new(&config, &text, r, &request_id))
                    .map(|r| {
                        let mut value = json!({"type":"translation", "text":r.text, "source":r.source, "target":r.target, "provider":r.provider});
                        // Automatic mode used a fallback: say which engine and why.
                        if let Some(notice) = provider::fallback_notice(&config, &r.provider) {
                            value["notice"] = json!(notice);
                        }
                        value
                    }),
                Work::Ocr(path) => ocr::recognize(&config, std::path::Path::new(&path), &cancel).map(|words| json!({"type":"ocr", "path":path, "words":words})),
            };
            let mut value =
                result.unwrap_or_else(|e| json!({"type":"error", "text":e.to_string()}));
            if let Some(request_id) = &request_id {
                value["request_id"] = json!(request_id);
            }
            let _ = tx.send(if is_ocr {
                Event::OcrCompleted(id, value)
            } else {
                Event::Completed(id, value)
            });
            // After the translation is shown, so the card never arrives before its text. The
            // controller is free to start the next job meanwhile; that job cancels this lookup.
            // Text typed in the window is looked up only once typing has paused, so translate
            // as you type does not double the requests to the dictionary service.
            let settled = || {
                request_id.as_deref().map(history::origin) != Some("window")
                    || request_id.as_deref().is_some_and(is_lookup)
                    || settle(&cancel, Duration::from_millis(DICTIONARY_TYPING_PAUSE_MS))
            };
            if let Some(entry) = lookup
                .filter(|_| settled())
                .and_then(|lookup| lookup.run(&cancel))
            {
                let _ = tx.send(Event::Dictionary(id, entry));
            }
        });
    }
}
struct App {
    config: Config,
    resolved: Config,
    selection: SelectionState,
    listen_generation: u64,
    accessibility_selection: bool,
    #[cfg(target_os = "linux")]
    watcher: Option<ranslator::platform::linux::SelectionWatch>,
    focus: bool,
    taps: [TapCounter; ranslator::config::BINDING_COUNT],
    shortcut_recording: bool,
    shortcut_resume_at: Option<Instant>,
    jobs: Jobs,
    ocr_jobs: Jobs,
    regions: snapshot::Queue,
    snapshot_session: Option<String>,
    tx: Sender<Event>,
    models: ranslator::discovery::Queue,
    packs_busy: bool,
    packs_cancel: Cancellation,
    /// Automatic mode's look for a local model: the newest look's number, whether it is still
    /// running, and when the last one finished.
    detection: u64,
    detecting: bool,
    detected_at: Option<Instant>,
}
impl App {
    /// Resolves the provider for the current settings (at startup and after Save) without
    /// blocking this thread. A chosen provider needs no network and is resolved at once.
    /// Automatic mode looks for a local Ollama model in the background, which takes
    /// milliseconds, or a few seconds when Ollama hangs. Until the answer arrives
    /// (`Event::Resolved`), `resolved` stays Automatic: a translation worker started meanwhile
    /// waits for its own look instead of sending text online that a local model should
    /// translate. The interface learns the provider when it is known, as after saving settings.
    fn resolve(&mut self) {
        self.resolved = self.config.clone();
        self.detected_at = None;
        self.detect();
    }
    fn detect(&mut self) {
        self.detection += 1;
        if self.config.provider != "auto" {
            self.detecting = false;
            self.resolved = provider::resolve_auto(&self.config);
            self.provider_label();
            warm_up(&self.resolved);
            return;
        }
        self.detecting = true;
        let (id, config, tx) = (self.detection, self.config.clone(), self.tx.clone());
        std::thread::spawn(move || {
            let _ = tx.send(Event::Resolved(
                id,
                Box::new(provider::resolve_auto(&config)),
            ));
        });
    }
    /// Starts a new look for a local model when Automatic mode is about to translate and the
    /// last look finished more than [`AUTOMATIC_RECHECK`] ago. The translation itself does not
    /// wait. Before the first look (the interface is not ready yet) workers resolve by
    /// themselves.
    fn recheck(&mut self) {
        if self.config.provider == "auto"
            && !self.detecting
            && self
                .detected_at
                .is_some_and(|at| at.elapsed() >= AUTOMATIC_RECHECK)
        {
            self.detect();
        }
    }
    /// Applies a finished look for a local model unless newer settings replaced it. A look
    /// repeated during use ([`App::recheck`]) can move Automatic mode to a local model that
    /// became available, but never moves text from a local model to an online service: when
    /// Ollama stops, its errors keep explaining that, as before, until settings are saved or
    /// Ranslator restarts.
    fn resolved(&mut self, id: u64, resolved: Config) {
        if id != self.detection || self.config.provider != "auto" {
            return;
        }
        self.detecting = false;
        self.detected_at = Some(Instant::now());
        let current = &self.resolved;
        let repeated = current.provider != "auto";
        if repeated
            && (current.provider == "ollama" && resolved.provider != "ollama"
                || current.provider == resolved.provider && current.model == resolved.model)
        {
            return;
        }
        self.resolved = resolved;
        self.provider_label();
        warm_up(&self.resolved);
    }
    fn dispatch_models(&mut self) {
        while let Some((id, config)) = self.models.take_next() {
            let tx = self.tx.clone();
            std::thread::spawn(move || {
                let result = provider::models(&config).map_err(|e| e.to_string());
                let _ = tx.send(Event::Models(id, result));
            });
        }
    }
    fn dispatch_regions(&mut self) {
        while let Some((config, request, cancel)) = self.regions.take_next() {
            let tx = self.tx.clone();
            std::thread::spawn(move || {
                let key = request.key.clone();
                let result = snapshot::run(&config, &request, &cancel, |value| {
                    let _ = tx.send(Event::RegionUpdate(key.clone(), value));
                });
                let value =
                    result.unwrap_or_else(|e| json!({"phase":"error", "text":e.to_string()}));
                let _ = tx.send(Event::RegionCompleted(key, value));
            });
        }
    }
    fn region_update(&self, key: &snapshot::Key, mut value: Value) {
        if self.regions.accepts(key) && self.snapshot_session.as_deref() == Some(&key.session) {
            value["type"] = json!("snapshot_region");
            value["session"] = json!(key.session);
            value["id"] = json!(key.id);
            crate::emit(value);
        }
    }
    fn provider_label(&self) {
        crate::emit(
            json!({"type":"provider", "text":format!("{}{}", self.resolved.provider,
            if self.resolved.model.is_empty() { String::new() } else { format!(" · {}", self.resolved.model) })}),
        );
    }
    fn arm(&mut self, mode: ListenMode) {
        self.listen_generation += 1;
        self.selection.arm(mode);
        self.accessibility_selection = cfg!(target_os = "macos");
        #[cfg(target_os = "linux")]
        {
            self.watcher = None;
        }
        if mode != ListenMode::Off {
            #[cfg(target_os = "linux")]
            if std::env::var_os("WAYLAND_DISPLAY").is_some() {
                let tx = self.tx.clone();
                let id = self.listen_generation;
                match ranslator::platform::linux::watch_selection(
                    self.config.watch_clipboard,
                    move |result| {
                        let _ = tx.send(Event::Selection(id, result.map_err(|e| e.to_string())));
                    },
                ) {
                    Ok(watcher) => self.watcher = Some(watcher),
                    Err(_) => {
                        // GNOME and other compositors may not expose data-control. Read
                        // selected text through the application's accessibility API instead.
                        self.accessibility_selection = true;
                    }
                }
            }
        }
        // The translator stays open while listening: its button shows the state, and the
        // native layer dismisses an earlier popup when listening starts.
        self.listening();
    }
    fn listening(&self) {
        let mut message = json!({"type":"listening", "generation":self.listen_generation,
            "accessibility":self.accessibility_selection,
            "mode":match self.selection.mode { ListenMode::Off=>"off", ListenMode::Once=>"once", ListenMode::Continuous=>"continuous" }});
        // The translator counts the time left down; without it, the wait has no limit.
        if let Some(at) = self.selection.expiry(self.select_timeout()) {
            message["expires_in_ms"] =
                json!(at.saturating_duration_since(Instant::now()).as_millis() as u64);
        }
        crate::emit(message);
    }
    fn select_timeout(&self) -> Duration {
        Duration::from_secs(self.config.select_timeout_seconds)
    }
    /// Translate next selection stops waiting when nothing was selected in time, so a shortcut
    /// pressed by accident does not translate a selection made much later.
    fn expire_wait(&mut self, now: Instant) {
        let limit = self.select_timeout();
        if !self.selection.expire(now, limit) {
            return;
        }
        self.arm(ListenMode::Off);
        crate::emit(json!({"type":"listen_expired", "seconds":limit.as_secs()}));
    }
    fn selection_event(&mut self, id: u64, result: Result<String, String>) {
        if id != self.listen_generation || self.selection.mode == ListenMode::Off {
            return;
        }
        match result {
            Ok(text) if !self.focus => self.selection.offer(text, Instant::now()),
            Ok(_) => (),
            Err(_) => {
                #[cfg(target_os = "linux")]
                {
                    self.watcher = None;
                }
                self.listen_generation += 1;
                self.selection.arm(self.selection.mode);
                self.accessibility_selection = true;
                self.listening();
            }
        }
    }
    fn action(&mut self, action: &str) {
        match action {
            "once" => self.arm(if self.selection.mode == ListenMode::Once {
                ListenMode::Off
            } else {
                ListenMode::Once
            }),
            "continuous" => self.arm(if self.selection.mode == ListenMode::Continuous {
                ListenMode::Off
            } else {
                ListenMode::Continuous
            }),
            // Reads what is already selected; listening modes stay as they are.
            "translate_selection" => self.read_selection(),
            "snapshot" => {
                self.arm(ListenMode::Off);
                self.jobs.stop();
                self.ocr_jobs.stop();
                self.regions.stop();
                crate::emit(json!({"type":"capture"}));
            }
            // Optional modes. A disabled mode explains where to turn it on instead of
            // silently ignoring the shortcut.
            "screen_translate" | "visual_search" | "dictate" => {
                if !self.config.modes.enabled(action) {
                    crate::emit(json!({"type":"mode_disabled", "mode":action}));
                    return;
                }
                if action != "dictate" {
                    self.arm(ListenMode::Off);
                    self.jobs.stop();
                    self.ocr_jobs.stop();
                    self.regions.stop();
                }
                crate::emit(json!({"type":"mode", "mode":action}));
            }
            // Search area with its scan of the whole screen for QR codes (tray, --scan-qr).
            "scan_qr" => {
                if !self.config.modes.enabled("visual_search") {
                    crate::emit(json!({"type":"mode_disabled", "mode":"visual_search"}));
                    return;
                }
                self.arm(ListenMode::Off);
                self.jobs.stop();
                self.ocr_jobs.stop();
                self.regions.stop();
                crate::emit(json!({"type":"mode", "mode":action}));
            }
            // Window actions belong to the native UI, which owns the window and the clipboard.
            "show_window" | "translate_clipboard" | "look_up_word" => {
                crate::emit(json!({"type":action}))
            }
            // ranslator --update-preview: the update window for the latest published release,
            // whatever version runs and whether or not automatic checks are on.
            "update_preview" => {
                std::thread::spawn(|| {
                    crate::emit(updates::preview(env!("CARGO_PKG_VERSION")).to_preview_message())
                });
            }
            _ => (),
        }
    }
    fn read_selection(&mut self) {
        #[cfg(target_os = "linux")]
        if std::env::var_os("WAYLAND_DISPLAY").is_some() {
            // Data-control gives the primary selection directly; without it the native layer
            // explains which commands still work on this desktop.
            let tx = self.tx.clone();
            std::thread::spawn(move || {
                let message = match ranslator::platform::linux::read_primary() {
                    Ok(text) => json!({"type":"selection_read", "text":text}),
                    Err(_) => json!({"type":"read_selection_fallback"}),
                };
                let _ = tx.send(Event::Ui(message));
            });
            return;
        }
        crate::emit(json!({"type":"read_selection"}));
    }
    fn selection_read(&mut self, value: &Value) {
        if let Some(error) = value["error"].as_str() {
            crate::emit(json!({"type":"error", "text":error}));
            return;
        }
        let text = value["text"].as_str().unwrap_or("");
        if text.trim().is_empty() {
            crate::emit(json!({"type":"selection_missing"}));
        } else {
            self.selected(text.into());
        }
    }
    fn selected(&mut self, text: String) {
        self.recheck();
        let request_id = format!("selection-{}", self.jobs.generation + 1);
        crate::emit(json!({"type":"selected", "text":text, "request_id":request_id}));
        self.jobs.submit(
            &self.resolved,
            Work::Translation {
                text,
                source: "auto".into(),
                // A target chosen by hand in the translator or popup stays chosen.
                target: self.config.last_target.clone(),
                request_id,
            },
        );
    }
    fn set_shortcut_recording(&mut self, active: bool) {
        if self.shortcut_recording == active {
            return;
        }
        self.shortcut_recording = active;
        self.taps = Default::default();
        // D-Bus/native activation can arrive after the recorder receives the key release.
        self.shortcut_resume_at = (!active).then(|| Instant::now() + Duration::from_millis(250));
    }
    fn modifier(&mut self, chord: &str) {
        // Shift/Ctrl belong to the selection gesture while a snapshot is open.
        if self.snapshot_session.is_some() {
            return;
        }
        let action = self
            .config
            .bindings()
            .into_iter()
            .find(|(id, binding)| {
                self.config.binding_active(id)
                    && canonical_modifier(&binding.sequence).as_deref() == Some(chord)
            })
            .map(|(action, _)| action);
        if let Some(action) = action {
            self.shortcut(action);
        }
    }
    fn shortcut(&mut self, action: &str) {
        if self.shortcut_recording
            || self
                .shortcut_resume_at
                .is_some_and(|resume| Instant::now() < resume)
        {
            return;
        }
        let bindings = self.config.bindings();
        let Some((index, (_, binding))) = bindings
            .iter()
            .enumerate()
            .find(|(_, (id, _))| *id == action)
        else {
            return;
        };
        // Backends do not register a turned-off mode's chord; another action may now own it.
        if !self.config.binding_active(action) {
            return;
        }
        // Modifier releases belong to the snapshot's multi-selection gesture on every
        // backend (X11/macOS/companion as well as KWin's separate modifier channel).
        if self.snapshot_session.is_some() && canonical_modifier(&binding.sequence).is_some() {
            return;
        }
        if self.taps[index].press(
            Instant::now(),
            binding.taps,
            Duration::from_millis(self.config.tap_window_ms),
        ) {
            self.action(action);
        }
    }
}
fn new_app(config: Config, tx: Sender<Event>) -> App {
    App {
        resolved: config.clone(),
        config,
        selection: Default::default(),
        listen_generation: 0,
        accessibility_selection: false,
        #[cfg(target_os = "linux")]
        watcher: None,
        focus: false,
        taps: Default::default(),
        shortcut_recording: false,
        shortcut_resume_at: None,
        jobs: Jobs::new(tx.clone(), false),
        ocr_jobs: Jobs::new(tx.clone(), true),
        tx: tx.clone(),
        regions: Default::default(),
        snapshot_session: None,
        models: Default::default(),
        packs_busy: false,
        packs_cancel: Arc::new(AtomicBool::new(false)),
        detection: 0,
        detecting: false,
        detected_at: None,
    }
}

pub fn run(config: Config, tx: Sender<Event>, rx: Receiver<Event>) {
    let mut app = new_app(config, tx.clone());
    // Only the running application keeps history; tests build an App without this.
    history::activate(history::default_path(), Arc::new(crate::emit));
    // Limits changed in the settings file, or days passed, since the last run.
    history::enforce_limits(&app.config);
    loop {
        let delay = Duration::from_millis(app.config.selection_delay_ms);
        let wake = [
            app.selection.deadline(delay),
            app.selection.expiry(app.select_timeout()),
        ]
        .into_iter()
        .flatten()
        .min();
        let event = if let Some(deadline) = wake {
            match rx.recv_timeout(deadline.saturating_duration_since(Instant::now())) {
                Ok(e) => Some(e),
                Err(mpsc::RecvTimeoutError::Timeout) => None,
                Err(_) => break,
            }
        } else {
            match rx.recv() {
                Ok(e) => Some(e),
                Err(_) => break,
            }
        };
        if let Some(event) = event {
            match event {
                Event::Ui(value) => {
                    let kind = value["type"].as_str().unwrap_or("");
                    match kind {
                        "ready" => {
                            app.resolve();
                            ocr::warm_up(&app.config);
                            pronounce::announce(&app.config.pronunciation, Arc::new(crate::emit));
                            // Only the running application opens and sends saved words.
                            vocab::activate(&app.config.vocabulary, Arc::new(crate::emit));
                            if app.config.check_updates {
                                let cached = updates::cached_status(
                                    env!("CARGO_PKG_VERSION"),
                                    &updates::state_path(),
                                );
                                crate::emit(cached.to_message());
                                if std::env::var_os("RANSLATOR_NO_UPDATE_CHECK").is_none() {
                                    let stop = app.packs_cancel.clone();
                                    std::thread::spawn(move || {
                                        if settle(
                                            &stop,
                                            Duration::from_secs(updates::STARTUP_DELAY_SECS),
                                        ) && let Some(status) = updates::check_updates(false)
                                        {
                                            crate::emit(status.to_message());
                                        }
                                    });
                                }
                            }
                            #[cfg(target_os = "linux")]
                            if std::env::var_os("WAYLAND_DISPLAY").is_some() {
                                let keys = tx.clone();
                                let errors = tx.clone();
                                ranslator::platform::linux::watch_modifiers(
                                    move |chord| {
                                        let _ = keys.send(Event::Modifier(chord));
                                    },
                                    move |message| {
                                        let _ = errors.send(Event::Capability(message));
                                    },
                                );
                            }
                        }
                        "quit" => {
                            app.jobs.stop();
                            app.ocr_jobs.stop();
                            app.regions.stop();
                            app.packs_cancel.store(true, Ordering::Relaxed);
                            pronounce::stop();
                            vocab::stop();
                            // "Keep the model loaded: until Ranslator quits" ends here.
                            provider::unload_models();
                            break;
                        }
                        // The full translator opened: the local model may have been unloaded
                        // since the last translation; load it while the user types. Automatic
                        // mode also looks again for a local model started since.
                        "translator_shown" => {
                            app.recheck();
                            warm_up(&app.resolved);
                        }
                        "action" => app.action(value["action"].as_str().unwrap_or("")),
                        "shortcut" => app.shortcut(value["action"].as_str().unwrap_or("")),
                        "shortcut_recording" => {
                            app.set_shortcut_recording(value["active"].as_bool().unwrap_or(false));
                        }
                        "focus" => app.focus = value["active"].as_bool().unwrap_or(false),
                        // A shell looks the runtimes up (through flatpak-spawn in Flatpak), which
                        // can take seconds; shortcuts must not wait for it.
                        "list_runtimes" => {
                            std::thread::spawn(|| {
                                let mut found = ranslator::runtimes::discover();
                                found["type"] = json!("runtimes");
                                crate::emit(found);
                            });
                        }
                        "list_models" => {
                            let id = value["id"].as_u64().unwrap_or(0);
                            if let Ok(mut config) =
                                serde_json::from_value::<Config>(value["config"].clone())
                            {
                                if let Some(override_key) =
                                    value["api_key_override"].as_str().filter(|k| !k.is_empty())
                                {
                                    config.api_key = override_key.into();
                                    config.api_key_storage = secrets::SecretStorage::None;
                                } else if value["api_key_cleared"].as_bool() == Some(true) {
                                    config.api_key.clear();
                                    config.api_key_storage = secrets::SecretStorage::None;
                                } else if config.api_key.is_empty() {
                                    let profile_key = config.active_profile_key();
                                    if app.config.active_profile_key() == profile_key {
                                        config.api_key = app.config.api_key.clone();
                                        config.api_key_storage =
                                            app.config.effective_api_key_storage();
                                    } else if let Some(saved) =
                                        app.config.provider_profiles.get(&profile_key)
                                    {
                                        config.api_key = saved.api_key.clone();
                                        config.api_key_storage = saved.effective_api_key_storage();
                                    }
                                }
                                app.models.submit(id, config);
                                app.dispatch_models();
                            } else {
                                crate::emit(
                                    json!({"type":"models", "id":id, "error":"Model lookup settings are invalid."}),
                                );
                            }
                        }
                        "list_packs" => {
                            let mut candidate = app.config.clone();
                            candidate.tessdata_dir =
                                value["directory"].as_str().unwrap_or("").into();
                            crate::emit(
                                json!({"type":"packs_list", "id":value["id"], "packs":packs::list(&candidate)}),
                            );
                        }
                        "cancel_packs" => app.packs_cancel.store(true, Ordering::Relaxed),
                        "install_packs" => {
                            let id = value["id"].as_u64().unwrap_or(0);
                            if app.packs_busy {
                                crate::emit(
                                    json!({"type":"packs_done", "id":id, "error":"A language download is still stopping. Try again in a moment."}),
                                );
                            } else if let Ok(codes) =
                                serde_json::from_value::<Vec<String>>(value["codes"].clone())
                            {
                                app.packs_busy = true;
                                app.packs_cancel = Arc::new(AtomicBool::new(false));
                                let cancel = app.packs_cancel.clone();
                                let tx = tx.clone();
                                std::thread::spawn(move || {
                                    let result = packs::install(&codes, &cancel, |text| {
                                        crate::emit(
                                            json!({"type":"packs_progress", "id":id, "text":text}),
                                        )
                                    })
                                    .map_err(|e| e.to_string());
                                    let _ = tx.send(Event::Packs(id, result));
                                });
                            }
                        }
                        "selection" => {
                            if !app.focus
                                && value["generation"]
                                    .as_u64()
                                    .is_none_or(|id| id == app.listen_generation)
                            {
                                app.selection.offer(
                                    value["text"].as_str().unwrap_or("").into(),
                                    Instant::now(),
                                );
                            }
                        }
                        "selection_read" => app.selection_read(&value),
                        "read_selection_fallback" => crate::emit(json!({"type":"read_selection"})),
                        "selection_unavailable" => {
                            if value["generation"].as_u64() == Some(app.listen_generation)
                                && app.selection.mode != ListenMode::Off
                            {
                                app.arm(ListenMode::Off);
                                crate::emit(json!({"type":"error", "text": value["text"]}));
                            }
                        }
                        "translate" => {
                            app.recheck();
                            app.jobs.submit(
                                &app.resolved,
                                Work::Translation {
                                    text: value["text"].as_str().unwrap_or("").into(),
                                    source: value["source"].as_str().unwrap_or("auto").into(),
                                    target: value["target"].as_str().unwrap_or("auto").into(),
                                    request_id: value["request_id"].as_str().unwrap_or("").into(),
                                },
                            );
                        }
                        "ocr" => app.ocr_jobs.submit(
                            &app.config,
                            Work::Ocr(value["path"].as_str().unwrap_or("").into()),
                        ),
                        "ocr_selected" => app.selected(value["text"].as_str().unwrap_or("").into()),
                        "snapshot_start" => {
                            app.regions.stop();
                            app.snapshot_session = value["session"].as_str().map(str::to_owned);
                        }
                        "snapshot_end" => {
                            let session = value["session"].as_str().unwrap_or("");
                            app.regions.cancel(session, None);
                            if app.snapshot_session.as_deref() == Some(session) {
                                app.snapshot_session = None;
                                app.ocr_jobs.stop();
                            }
                            app.dispatch_regions();
                        }
                        "snapshot_cancel_region" => {
                            app.regions.cancel(
                                value["session"].as_str().unwrap_or(""),
                                value["id"].as_u64(),
                            );
                            // A closed card's slot goes to the next card at once.
                            app.dispatch_regions();
                        }
                        "snapshot_request" => {
                            if let Ok(request) = serde_json::from_value::<snapshot::Request>(value)
                            {
                                if app.snapshot_session.as_deref() == Some(&request.key.session) {
                                    app.recheck();
                                    let key = request.key.clone();
                                    if let Err(error) = app.regions.enqueue(&app.resolved, request)
                                    {
                                        crate::emit(
                                            json!({"type":"snapshot_region", "session":key.session,
                                            "id":key.id,"phase":"error","text":error.to_string()}),
                                        );
                                    }
                                    app.dispatch_regions();
                                }
                            }
                        }
                        "dismiss_popup" => app.jobs.stop(),
                        "cancel" => {
                            app.jobs.stop();
                            app.ocr_jobs.stop();
                            app.regions.stop();
                            app.arm(ListenMode::Off);
                            crate::emit(json!({"type":"cancelled"}));
                        }
                        // Remembered interface state (welcome card, last target language, the
                        // Search area toolbar's engine). Saved without restarting work: these
                        // fields never affect requests already running or the registered
                        // shortcuts.
                        "ui_state" => {
                            app.config.apply_ui_state(&value);
                            if let Err(error) = app.config.save() {
                                eprintln!(
                                    "Ranslator: could not remember interface state: {error:#}"
                                );
                            }
                        }
                        "update_check" => {
                            crate::emit(json!({
                                "type": "update_status",
                                "state": "checking",
                                "current": env!("CARGO_PKG_VERSION"),
                                "manual": true,
                            }));
                            std::thread::spawn(|| {
                                if let Some(status) = updates::check_updates(true) {
                                    crate::emit(status.to_message());
                                }
                            });
                        }
                        "update_skip" => {
                            if let Some(version) = value["version"].as_str() {
                                let status = updates::skip_version(
                                    &updates::state_path(),
                                    env!("CARGO_PKG_VERSION"),
                                    version,
                                );
                                crate::emit(status.to_message());
                            }
                        }
                        "network_test" => {
                            let id = value["id"].as_u64().unwrap_or(0);
                            let mut candidate_net =
                                serde_json::from_value::<network::NetworkConfig>(
                                    value["network"].clone(),
                                )
                                .unwrap_or_else(|_| app.config.network.clone());
                            if let Some(override_pw) = value["proxy_password_override"]
                                .as_str()
                                .filter(|p| !p.is_empty())
                            {
                                candidate_net.proxy_password = override_pw.into();
                                candidate_net.proxy_password_storage = secrets::SecretStorage::None;
                            } else if value["proxy_password_cleared"].as_bool() == Some(true) {
                                candidate_net.proxy_password.clear();
                                candidate_net.proxy_password_storage = secrets::SecretStorage::None;
                            } else if candidate_net.proxy_password.is_empty() {
                                candidate_net.proxy_password =
                                    app.config.network.proxy_password.clone();
                                candidate_net.proxy_password_storage =
                                    app.config.network.effective_password_storage();
                            }
                            let cfg = app.config.clone();
                            std::thread::spawn(move || {
                                let mut report = network::test_connection(
                                    &cfg,
                                    &candidate_net,
                                    secrets::store(),
                                );
                                report["type"] = json!("network_test_result");
                                report["id"] = json!(id);
                                crate::emit(report);
                            });
                        }
                        "save_config" => {
                            let updates: BTreeMap<String, secrets::SecretUpdate> = value
                                .get("secret_updates")
                                .cloned()
                                .and_then(|v| serde_json::from_value(v).ok())
                                .unwrap_or_default();
                            let allow_plaintext =
                                value["allow_plaintext"].as_bool().unwrap_or(false);
                            let outcome =
                                match serde_json::from_value::<Config>(value["config"].clone()) {
                                    Ok(candidate) => secrets::apply_and_save(
                                        &app.config,
                                        candidate,
                                        &updates,
                                        allow_plaintext,
                                        secrets::store(),
                                        &Config::path(),
                                    ),
                                    Err(e) => secrets::SaveOutcome::Error(e.into()),
                                };
                            match outcome {
                                secrets::SaveOutcome::Saved(config) => {
                                    app.arm(ListenMode::Off);
                                    app.jobs.stop();
                                    app.ocr_jobs.stop();
                                    app.regions.stop();
                                    app.taps = Default::default();
                                    let prev_check_updates = app.config.check_updates;
                                    app.config = *config;
                                    provider::http::configure(&app.config.network);
                                    history::enforce_limits(&app.config);
                                    pronounce::announce(
                                        &app.config.pronunciation,
                                        Arc::new(crate::emit),
                                    );
                                    vocab::activate(&app.config.vocabulary, Arc::new(crate::emit));
                                    if let Ok(ui_config) = app.config.for_ui(secrets::store()) {
                                        crate::emit(
                                            json!({"type":"config_saved", "config":ui_config}),
                                        );
                                    }
                                    if !app.config.check_updates {
                                        crate::emit(json!({
                                            "type": "update_status",
                                            "state": "idle",
                                            "current": env!("CARGO_PKG_VERSION"),
                                            "manual": false,
                                        }));
                                    } else if !prev_check_updates
                                        && std::env::var_os("RANSLATOR_NO_UPDATE_CHECK").is_none()
                                    {
                                        std::thread::spawn(|| {
                                            if let Some(status) = updates::check_updates(false) {
                                                crate::emit(status.to_message());
                                            }
                                        });
                                    }
                                    app.resolve();
                                    ocr::warm_up(&app.config);
                                }
                                secrets::SaveOutcome::NeedsPlaintextConsent(text) => crate::emit(
                                    json!({"type":"config_plaintext_prompt", "text":text}),
                                ),
                                secrets::SaveOutcome::Error(e) => crate::emit(
                                    json!({"type":"config_error", "text":e.to_string()}),
                                ),
                            }
                        }
                        kind if kind.starts_with("history_") => {
                            history::handle(&app.config, &value)
                        }
                        kind if kind.starts_with("pronounce_") || kind.starts_with("vocab_") => {
                            let context = ranslator::modes::Context {
                                config: &app.config,
                                resolved: &app.resolved,
                                emit: Arc::new(crate::emit),
                            };
                            if kind.starts_with("vocab_") {
                                vocab::handle(&context, &value);
                            } else {
                                pronounce::handle(&context, &value);
                            }
                        }
                        kind if ranslator::modes::IDS
                            .iter()
                            .any(|id| kind.starts_with(&format!("{id}_"))) =>
                        {
                            if matches!(kind, "screen_translate_request" | "dictate_translate") {
                                app.recheck();
                            }
                            let context = ranslator::modes::Context {
                                config: &app.config,
                                resolved: &app.resolved,
                                emit: std::sync::Arc::new(crate::emit),
                            };
                            ranslator::modes::handle(&context, &value);
                        }
                        _ => (),
                    }
                }
                Event::Modifier(chord) => app.modifier(&chord),
                Event::Selection(id, result) => app.selection_event(id, result),
                Event::Capability(message) => {
                    crate::emit(json!({"type":"capability", "text":message}))
                }
                // Only the newest request's result reaches the interface; a replaced worker's
                // late result only frees its place for a waiting request.
                Event::Completed(id, value) => {
                    if app.jobs.finish(id) {
                        crate::emit(value);
                    }
                    app.jobs.dispatch();
                }
                Event::OcrCompleted(id, value) => {
                    if app.ocr_jobs.finish(id) {
                        crate::emit(value);
                    }
                    app.ocr_jobs.dispatch();
                }
                Event::Resolved(id, resolved) => app.resolved(id, *resolved),
                Event::RegionUpdate(key, value) => app.region_update(&key, value),
                Event::RegionCompleted(key, value) => {
                    app.region_update(&key, value);
                    app.regions.finish(&key);
                    app.dispatch_regions();
                }
                Event::Models(id, result) => {
                    if app.models.finish(id) {
                        crate::emit(match result {
                            Ok(models) => json!({"type":"models", "id":id, "models":models}),
                            Err(error) => json!({"type":"models", "id":id, "error":error}),
                        });
                    }
                    app.dispatch_models();
                }
                Event::Packs(id, result) => {
                    app.packs_busy = false;
                    crate::emit(json!({"type":"packs_done", "id":id, "error":result.err()}));
                }
                Event::Dictionary(id, value) => {
                    if id == app.jobs.generation {
                        crate::emit(value);
                    }
                }
            }
        }
        if let Some(text) = app.selection.settle(Instant::now(), delay) {
            if app.selection.mode == ListenMode::Off {
                #[cfg(target_os = "linux")]
                {
                    app.watcher = None;
                }
            }
            app.listening();
            app.selected(text);
        } else {
            app.expire_wait(Instant::now());
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn translate_selection_reads_now_and_translates_only_real_text() {
        let (tx, _) = mpsc::channel();
        let mut app = new_app(Config::default(), tx);
        // Translation goes to a closed local port: tests never send text to a real provider.
        app.resolved.provider = "libretranslate".into();
        app.resolved.endpoint = "http://127.0.0.1:9".into();
        app.action("continuous");
        let generation = app.listen_generation;
        app.shortcut("translate_selection");
        // Reading the current selection leaves an active listener untouched.
        assert_eq!(app.selection.mode, ListenMode::Continuous);
        assert_eq!(app.listen_generation, generation);
        app.selection_read(&json!({"text":"   "}));
        app.selection_read(&json!({"error":"Allow Ranslator in Accessibility."}));
        assert_eq!(app.jobs.generation, 0);
        app.selection_read(&json!({"text":"Bonjour tout le monde"}));
        assert_eq!(app.jobs.generation, 1);
    }

    #[test]
    fn translate_next_selection_stops_waiting_after_its_time_limit() {
        let (tx, _) = mpsc::channel();
        let config = Config {
            select_timeout_seconds: 2,
            ..Config::default()
        };
        let mut app = new_app(config, tx);
        app.action("once");
        assert_eq!(app.selection.mode, ListenMode::Once);
        let generation = app.listen_generation;
        let expiry = app.selection.expiry(app.select_timeout()).unwrap();
        app.expire_wait(expiry - Duration::from_millis(1));
        assert_eq!(app.selection.mode, ListenMode::Once);
        app.expire_wait(expiry);
        assert_eq!(app.selection.mode, ListenMode::Off);
        // A late event of the old listener is ignored.
        assert_eq!(app.listen_generation, generation + 1);
        app.selection_event(generation, Ok("Selected much later".into()));
        assert!(app.selection.deadline(Duration::ZERO).is_none());
        // Pressed again, the shortcut waits anew.
        app.action("once");
        assert_eq!(app.selection.mode, ListenMode::Once);
    }

    #[test]
    fn disabled_translate_selection_shortcut_never_fires() {
        let (tx, _) = mpsc::channel();
        let mut config = Config::default();
        config.translate_selection.sequence.clear();
        let mut app = new_app(config, tx);
        app.modifier("");
        assert_eq!(app.jobs.generation, 0);
        assert_eq!(app.selection.mode, ListenMode::Off);
    }

    #[test]
    fn focused_watcher_disconnect_enables_fallback_without_accepting_own_text() {
        let (tx, _) = mpsc::channel();
        let mut app = new_app(Config::default(), tx);
        app.selection.arm(ListenMode::Continuous);
        app.listen_generation = 7;
        app.focus = true;
        app.selection_event(7, Ok("Our own popup".into()));
        assert!(app.selection.deadline(Duration::ZERO).is_none());
        app.selection_event(7, Err("Compositor disconnected".into()));
        assert_eq!(app.listen_generation, 8);
        assert!(app.accessibility_selection);
        assert_eq!(app.selection.mode, ListenMode::Continuous);
        app.selection_event(7, Err("Late duplicate".into()));
        assert_eq!(app.listen_generation, 8);
        app.selection.arm(ListenMode::Off);
        app.selection_event(8, Err("Stopped listener".into()));
        assert_eq!(app.listen_generation, 8);
    }

    #[test]
    fn snapshot_modifier_gestures_do_not_count_as_global_shortcuts() {
        let (tx, _) = mpsc::channel();
        let mut config = Config::default();
        config.once.sequence = "Shift".into();
        config.once.taps = 2;
        let mut app = new_app(config, tx);
        app.snapshot_session = Some("test-snapshot".into());
        app.shortcut("once");
        app.shortcut("once");
        assert_eq!(app.selection.mode, ListenMode::Off);
        assert!(!app.taps[0].press(Instant::now(), 2, Duration::from_millis(500)));
    }

    #[test]
    fn turned_off_modes_do_not_match_shortcuts_and_free_their_chord() {
        let (tx, _) = mpsc::channel();
        let mut config = Config::default();
        config.modes.screen_translate.enabled = false;
        config.screen_translate.sequence = "Shift".into();
        config.screen_translate.taps = 2;
        config.validate().unwrap();
        let mut app = new_app(config.clone(), tx.clone());
        let index = config
            .bindings()
            .iter()
            .position(|(id, _)| *id == "screen_translate")
            .unwrap();
        // Neither the modifier watcher nor a stray backend callback counts taps for it.
        app.modifier("Shift");
        assert!(!app.taps[index].press(Instant::now(), 2, Duration::from_millis(500)));
        let mut app = new_app(config.clone(), tx.clone());
        app.shortcut("screen_translate");
        assert!(!app.taps[index].press(Instant::now(), 2, Duration::from_millis(500)));
        // Its chord is free for another action, which then receives the gesture.
        config.snapshot.sequence = "Shift".into();
        config.snapshot.taps = 1;
        config.validate().unwrap();
        let mut app = new_app(config, tx);
        app.modifier("Shift");
        assert_eq!(app.jobs.generation, 1);
    }

    #[test]
    fn snapshot_ordinary_chords_still_count() {
        let (tx, _) = mpsc::channel();
        let mut config = Config::default();
        config.once.taps = 2;
        let mut app = new_app(config, tx);
        app.snapshot_session = Some("test-snapshot".into());
        app.shortcut("once");
        assert!(app.taps[0].press(Instant::now(), 2, Duration::from_millis(500)));
    }

    #[test]
    fn shortcut_recording_blocks_native_and_kwin_channels_without_carrying_partial_taps() {
        let (tx, _) = mpsc::channel();
        let mut config = Config::default();
        config.snapshot.sequence = "Shift".into();
        config.snapshot.taps = 2;
        let mut app = new_app(config, tx);
        app.modifier("Shift"); // One tap before opening the recorder.
        app.set_shortcut_recording(true);
        for _ in 0..3 {
            app.shortcut("snapshot"); // Native X11/macOS/portal callback.
            app.modifier("Shift"); // Independent KWin modifier watcher.
        }
        assert_eq!(app.jobs.generation, 0);
        assert_eq!(app.listen_generation, 0);
        app.set_shortcut_recording(false);
        let resume = app.shortcut_resume_at.unwrap();
        app.set_shortcut_recording(false); // Hide/destroy notifications must not extend the guard.
        assert_eq!(app.shortcut_resume_at, Some(resume));
        app.shortcut("snapshot");
        app.modifier("Shift");
        assert_eq!(app.jobs.generation, 0);
        std::thread::sleep(resume.saturating_duration_since(Instant::now()));
        app.modifier("Shift");
        assert_eq!(app.jobs.generation, 0); // Recording and pre-recording taps are discarded.
        app.modifier("Shift");
        assert_eq!(app.jobs.generation, 1); // The normal two-tap gesture works again.
    }

    #[test]
    fn recording_does_not_disable_explicit_controls_and_restarting_capture_resets_all_taps() {
        let (tx, _) = mpsc::channel();
        let mut app = new_app(Config::default(), tx);
        app.set_shortcut_recording(true);
        app.shortcut("once");
        app.shortcut("continuous");
        app.shortcut("snapshot");
        assert_eq!(app.selection.mode, ListenMode::Off);
        assert_eq!(app.listen_generation, 0);
        app.action("snapshot"); // Explicit tray/button actions are not global key events.
        assert_eq!(app.jobs.generation, 1);
        app.set_shortcut_recording(false);
        app.set_shortcut_recording(true); // Switch recorder before the previous guard expires.
        assert!(app.shortcut_resume_at.is_none());
        app.shortcut("snapshot");
        assert_eq!(app.jobs.generation, 1);
        for counter in &mut app.taps {
            assert!(!counter.press(Instant::now(), 2, Duration::from_secs(1)));
        }
    }

    #[test]
    fn selections_translate_into_the_remembered_target_language() {
        let (tx, rx) = mpsc::channel();
        let mut config = Config {
            provider: "cli".into(),
            cli_program: "/bin/cat".into(),
            ..Config::default()
        };
        config.apply_ui_state(&json!({"last_target": "de", "recent_targets": ["de"]}));
        let mut app = new_app(config.clone(), tx);
        app.resolved = config;
        app.selected("Synthetic selection".into());
        let Event::Completed(_, reply) = rx.recv_timeout(Duration::from_secs(3)).unwrap() else {
            panic!("Expected translation completion")
        };
        assert_eq!(reply["type"], "translation");
        assert_eq!(reply["target"], "de");
    }

    #[test]
    fn selection_already_in_the_remembered_target_uses_the_automatic_rule() {
        let (tx, rx) = mpsc::channel();
        let mut config = Config {
            provider: "cli".into(),
            cli_program: "/bin/cat".into(),
            preferred_language: "en".into(),
            fallback_language: "ru".into(),
            ..Config::default()
        };
        config.apply_ui_state(&json!({"last_target": "de", "recent_targets": ["de"]}));
        let mut app = new_app(config.clone(), tx);
        app.resolved = config;
        app.selected(
            "Die Mitarbeiter haben gestern im Büro über das neue Projekt gesprochen.".into(),
        );
        let Event::Completed(_, reply) = rx.recv_timeout(Duration::from_secs(3)).unwrap() else {
            panic!("Expected translation completion")
        };
        assert_eq!(reply["type"], "translation");
        assert_eq!(reply["source"], "de");
        // German into German would echo the selection; the preferred language is used instead.
        assert_eq!(reply["target"], "en");
    }

    #[test]
    fn settle_stops_waiting_when_the_job_is_cancelled() {
        let cancel: Cancellation = Arc::new(AtomicBool::new(true));
        let started = Instant::now();
        assert!(!settle(&cancel, Duration::from_secs(5)));
        assert!(started.elapsed() < Duration::from_secs(1));
        let cancel: Cancellation = Arc::new(AtomicBool::new(false));
        assert!(settle(&cancel, Duration::from_millis(30)));
    }

    /// Reads one HTTP request from `stream`: its head and body.
    fn read_request(stream: &mut std::net::TcpStream) -> (String, String) {
        use std::io::Read;
        stream
            .set_read_timeout(Some(Duration::from_secs(5)))
            .unwrap();
        let mut input = Vec::new();
        let mut bytes = [0; 8192];
        loop {
            let length = stream.read(&mut bytes).unwrap_or(0);
            if length == 0 {
                break;
            }
            input.extend_from_slice(&bytes[..length]);
            if let Some(end) = input.windows(4).position(|part| part == b"\r\n\r\n") {
                let head = String::from_utf8_lossy(&input[..end]).to_lowercase();
                let length = head
                    .lines()
                    .find_map(|line| line.strip_prefix("content-length:"))
                    .map_or(0, |value| value.trim().parse::<usize>().unwrap());
                if input.len() >= end + 4 + length {
                    let body = String::from_utf8_lossy(&input[end + 4..end + 4 + length]);
                    return (head, body.into_owned());
                }
            }
        }
        (String::from_utf8_lossy(&input).into_owned(), String::new())
    }

    /// A LibreTranslate server on 127.0.0.1 that answers every request on its own thread.
    /// Requests whose text contains "slow" are reported on the returned channel and answered
    /// only after `release` receives a message (or 10 s); others are answered at once.
    fn slow_libretranslate() -> (String, Receiver<String>, Sender<()>) {
        use std::io::Write;
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let base = format!("http://{}", listener.local_addr().unwrap());
        let (arrived, arrivals) = mpsc::channel();
        let (release, released) = mpsc::channel::<()>();
        let released = Arc::new(std::sync::Mutex::new(released));
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { return };
                let (arrived, released) = (arrived.clone(), released.clone());
                std::thread::spawn(move || {
                    let (_, body) = read_request(&mut stream);
                    let text = serde_json::from_str::<Value>(&body).unwrap()["q"]
                        .as_str()
                        .unwrap()
                        .to_owned();
                    if text.contains("slow") {
                        let _ = arrived.send(text.clone());
                        let _ = released
                            .lock()
                            .unwrap()
                            .recv_timeout(Duration::from_secs(10));
                    }
                    let answer = json!({"translatedText": format!("Translated: {text}")});
                    let answer = answer.to_string();
                    let _ = write!(
                        stream,
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{answer}",
                        answer.len()
                    );
                });
            }
        });
        (base, arrivals, release)
    }

    fn libretranslate_config(base: &str) -> Config {
        let mut config = Config {
            provider: "libretranslate".into(),
            endpoint: base.into(),
            timeout_seconds: 20,
            ..Config::default()
        };
        // Nothing may reach a real dictionary service.
        config.dictionary.enabled = false;
        config
            .service_endpoints
            .insert("google".into(), "http://127.0.0.1:9".into());
        config
    }

    fn translation(text: &str, request_id: &str) -> Work {
        Work::Translation {
            text: text.into(),
            source: "en".into(),
            target: "de".into(),
            request_id: request_id.into(),
        }
    }

    /// Waits for the next completed translation and handles it as the controller does:
    /// returns its generation, its reply and whether the reply was shown.
    fn completed(app: &mut App, rx: &Receiver<Event>, wait: Duration) -> (u64, Value, bool) {
        loop {
            match rx.recv_timeout(wait).expect("a translation result") {
                Event::Completed(id, value) => {
                    let shown = app.jobs.finish(id);
                    app.jobs.dispatch();
                    return (id, value, shown);
                }
                _ => continue,
            }
        }
    }

    #[test]
    fn a_new_translation_does_not_wait_for_a_replaced_hanging_request() {
        let (base, arrivals, release) = slow_libretranslate();
        let config = libretranslate_config(&base);
        let (tx, rx) = mpsc::channel();
        let mut app = new_app(config.clone(), tx);
        app.resolved = config.clone();
        app.jobs
            .submit(&config, translation("A slow first request", "window-1"));
        let first = app.jobs.generation;
        // The first request is on the server, which holds its answer.
        arrivals.recv_timeout(Duration::from_secs(5)).unwrap();
        let started = Instant::now();
        app.jobs
            .submit(&config, translation("The second request", "window-2"));
        let second = app.jobs.generation;
        assert!(
            app.jobs.pending.is_none(),
            "the second request must start at once"
        );
        let (id, reply, shown) = completed(&mut app, &rx, Duration::from_secs(5));
        assert!(
            started.elapsed() < Duration::from_secs(3),
            "the second translation waited {:?} for the first",
            started.elapsed()
        );
        assert_eq!((id, shown), (second, true));
        assert_eq!(reply["text"], "Translated: The second request");
        assert_eq!(reply["request_id"], "window-2");
        // The first request's answer arrives late and is not shown as the translation.
        release.send(()).unwrap();
        let (id, reply, shown) = completed(&mut app, &rx, Duration::from_secs(5));
        assert_eq!(id, first);
        assert_eq!(reply["text"], "Translated: A slow first request");
        assert!(!shown, "a replaced request's late answer must be discarded");
        assert!(app.jobs.running.is_empty());
    }

    #[test]
    fn replaced_requests_are_capped_per_provider() {
        let (base, arrivals, release) = slow_libretranslate();
        let config = libretranslate_config(&base);
        let (tx, rx) = mpsc::channel();
        let mut app = new_app(config.clone(), tx);
        for index in 0..TRANSLATION_WORKERS {
            app.jobs.submit(
                &config,
                translation(&format!("slow request {index}"), "window"),
            );
            arrivals.recv_timeout(Duration::from_secs(5)).unwrap();
        }
        assert_eq!(app.jobs.running.len(), TRANSLATION_WORKERS);
        // Another provider is not held up by them.
        let other = Config {
            provider: "cli".into(),
            cli_program: "/bin/cat".into(),
            ..Config::default()
        };
        app.jobs
            .submit(&other, translation("Local command text", "window-cli"));
        assert!(app.jobs.pending.is_none());
        let (_, reply, shown) = completed(&mut app, &rx, Duration::from_secs(5));
        assert!(shown);
        assert_eq!(reply["text"], "Local command text");
        // Every worker of this provider waits for an answer: a new request waits for one.
        app.jobs
            .submit(&config, translation("slow request waiting", "window-last"));
        let last = app.jobs.generation;
        assert!(app.jobs.pending.is_some());
        assert!(arrivals.recv_timeout(Duration::from_millis(300)).is_err());
        // It starts as soon as one of them returns.
        release.send(()).unwrap();
        let (_, _, shown) = completed(&mut app, &rx, Duration::from_secs(5));
        assert!(!shown);
        assert_eq!(
            arrivals.recv_timeout(Duration::from_secs(5)).unwrap(),
            "slow request waiting"
        );
        for _ in 0..TRANSLATION_WORKERS {
            let _ = release.send(());
        }
        let mut shown_last = false;
        while !app.jobs.running.is_empty() {
            let (id, reply, shown) = completed(&mut app, &rx, Duration::from_secs(5));
            if shown {
                assert_eq!(id, last);
                assert_eq!(reply["request_id"], "window-last");
                shown_last = true;
            }
        }
        assert!(shown_last);
    }

    /// An Ollama server on 127.0.0.1 that, like a model loaded once, serves one chat at a time.
    /// A chat whose text contains "long" streams a word every 50 ms for 10 s, unless the client
    /// leaves; the returned channel reports when it started and when the client left.
    fn sequential_ollama() -> (String, Receiver<&'static str>) {
        use std::io::Write;
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let base = format!("http://{}", listener.local_addr().unwrap());
        let (events, received) = mpsc::channel();
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { return };
                let (_, body) = read_request(&mut stream);
                let request: Value = serde_json::from_str(&body).unwrap();
                assert_eq!(request["stream"], true);
                let text = request["messages"][1]["content"]
                    .as_str()
                    .unwrap()
                    .to_owned();
                let head = "HTTP/1.1 200 OK\r\nContent-Type: application/x-ndjson\r\nTransfer-Encoding: chunked\r\n\r\n";
                if stream.write_all(head.as_bytes()).is_err() {
                    continue;
                }
                let piece = |content: &str, done: bool| {
                    let line = format!(
                        "{}\n",
                        json!({"message":{"role":"assistant","content":content}, "done":done})
                    );
                    format!("{:x}\r\n{line}\r\n", line.len())
                };
                if text.contains("long") {
                    let _ = events.send("long started");
                    let deadline = Instant::now() + Duration::from_secs(10);
                    while Instant::now() < deadline {
                        if stream.write_all(piece("word ", false).as_bytes()).is_err() {
                            let _ = events.send("client left");
                            break;
                        }
                        std::thread::sleep(Duration::from_millis(50));
                    }
                } else {
                    let _ = stream.write_all(piece("Kurz", false).as_bytes());
                    let _ = stream.write_all(piece(" übersetzt", true).as_bytes());
                    let _ = stream.write_all(b"0\r\n\r\n");
                }
            }
        });
        (base, received)
    }

    #[test]
    fn a_replaced_ollama_request_frees_a_model_that_serves_one_request_at_a_time() {
        let (base, events) = sequential_ollama();
        let mut config = Config {
            provider: "ollama".into(),
            endpoint: base,
            model: "fixture".into(),
            ollama_keep_alive: "5m".into(),
            ..Config::default()
        };
        config.dictionary.enabled = false;
        let (tx, rx) = mpsc::channel();
        let mut app = new_app(config.clone(), tx);
        app.jobs
            .submit(&config, translation("A long first passage", "window-1"));
        assert_eq!(
            events.recv_timeout(Duration::from_secs(5)).unwrap(),
            "long started"
        );
        let started = Instant::now();
        app.jobs
            .submit(&config, translation("Short text", "window-2"));
        let second = app.jobs.generation;
        let mut shown = None;
        while shown.is_none() {
            let (id, reply, current) = completed(&mut app, &rx, Duration::from_secs(5));
            if current {
                assert_eq!(id, second);
                shown = Some(reply);
            }
        }
        // The server answered the second request only after the first client left.
        assert_eq!(events.try_recv().unwrap(), "client left");
        assert!(
            started.elapsed() < Duration::from_secs(3),
            "the short text waited {:?} for the replaced passage",
            started.elapsed()
        );
        assert_eq!(shown.unwrap()["text"], "Kurz übersetzt");
    }

    #[test]
    fn automatic_mode_detects_ollama_without_blocking_the_controller() {
        // Ollama accepts the connection but never answers, as when it hangs while starting.
        let hanging = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let mut config = Config::default();
        config.service_endpoints.insert(
            "ollama".into(),
            format!("http://{}", hanging.local_addr().unwrap()),
        );
        let (tx, rx) = mpsc::channel();
        let mut app = new_app(config, tx);
        let started = Instant::now();
        app.resolve();
        assert!(
            started.elapsed() < Duration::from_millis(500),
            "the controller waited {:?} for Ollama",
            started.elapsed()
        );
        assert!(app.detecting);
        assert_eq!(app.resolved.provider, "auto");
        // The look gives up after its timeout; Automatic mode then starts with Google.
        let Event::Resolved(id, resolved) = rx.recv_timeout(Duration::from_secs(10)).unwrap()
        else {
            panic!("Expected the look for a local model to finish")
        };
        app.resolved(id, *resolved);
        assert!(!app.detecting);
        assert_eq!(app.resolved.provider, "google");
        assert!(app.resolved.automatic);
        drop(hanging);
    }

    #[test]
    fn automatic_mode_rechecks_for_a_local_model_but_never_moves_text_online_by_itself() {
        let (tx, rx) = mpsc::channel();
        let mut config = Config::default();
        // No Ollama: nothing listens on this port.
        let closed = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let address = closed.local_addr().unwrap();
        drop(closed);
        config
            .service_endpoints
            .insert("ollama".into(), format!("http://{address}"));
        let mut app = new_app(config, tx);
        app.resolve();
        let Event::Resolved(id, resolved) = rx.recv_timeout(Duration::from_secs(10)).unwrap()
        else {
            panic!("Expected the look for a local model to finish")
        };
        app.resolved(id, *resolved);
        assert_eq!(app.resolved.provider, "google");
        // A recent look is not repeated.
        app.recheck();
        assert!(!app.detecting);
        // An older one is, when Automatic mode translates; a model found since is used.
        app.detected_at = Some(Instant::now() - AUTOMATIC_RECHECK);
        app.recheck();
        assert!(app.detecting);
        let Event::Resolved(id, _) = rx.recv_timeout(Duration::from_secs(10)).unwrap() else {
            panic!("Expected the repeated look to finish")
        };
        let mut local = app.resolved.clone();
        local.provider = "ollama".into();
        local.model = "fixture".into();
        // Loading the model in advance goes nowhere: no real Ollama is contacted.
        local.endpoint = format!("http://{address}");
        app.resolved(id, local);
        assert_eq!(app.resolved.provider, "ollama");
        assert_eq!(app.resolved.model, "fixture");
        // Ollama stopped: a repeated look that finds nothing keeps the local model, whose
        // errors explain the problem, instead of sending text online.
        app.detected_at = Some(Instant::now() - AUTOMATIC_RECHECK);
        app.recheck();
        let Event::Resolved(id, online) = rx.recv_timeout(Duration::from_secs(10)).unwrap() else {
            panic!("Expected the repeated look to finish")
        };
        assert_eq!(online.provider, "google");
        app.resolved(id, (*online).clone());
        assert_eq!(app.resolved.provider, "ollama");
        // A look started before the settings changed is ignored.
        app.detected_at = Some(Instant::now() - AUTOMATIC_RECHECK);
        app.recheck();
        let stale = app.detection;
        app.resolve();
        app.resolved(stale, *online);
        assert_eq!(app.resolved.provider, "auto");
        assert!(app.detecting);
    }

    /// Startup measurement for docs/ARCHITECTURE.ru.md: the controller loop starts, receives
    /// `ready` and then an interface request (`ui_state`, which the controller answers by
    /// saving the settings file), with Automatic mode and Ollama either on a closed local port
    /// or accepting connections without answering. Writes the settings file at
    /// `Config::path()`: run it only with a private `XDG_CONFIG_HOME`/`XDG_DATA_HOME`:
    /// `cargo test --bin ranslator measure_ -- --ignored --nocapture --test-threads=1`.
    #[test]
    #[ignore = "measurement that writes settings under XDG_CONFIG_HOME"]
    fn measure_launch_until_the_controller_answers_its_first_request() {
        for scenario in ["closed port", "hanging Ollama"] {
            let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
            let address = listener.local_addr().unwrap();
            let _hanging = (scenario == "hanging Ollama").then_some(listener);
            let mut config = Config::default();
            config
                .service_endpoints
                .insert("ollama".into(), format!("http://{address}"));
            let path = Config::path();
            let _ = std::fs::remove_file(&path);
            let mut samples = Vec::new();
            for _ in 0..5 {
                let (tx, rx) = mpsc::channel();
                let started = Instant::now();
                let worker = {
                    let (config, tx) = (config.clone(), tx.clone());
                    std::thread::spawn(move || run(config, tx, rx))
                };
                tx.send(Event::Ui(json!({"type":"ready"}))).unwrap();
                tx.send(Event::Ui(json!({"type":"ui_state", "welcome_seen": true})))
                    .unwrap();
                while !path.exists() {
                    std::thread::sleep(Duration::from_micros(200));
                }
                samples.push(started.elapsed());
                tx.send(Event::Ui(json!({"type":"quit"}))).unwrap();
                worker.join().unwrap();
                std::fs::remove_file(&path).unwrap();
            }
            samples.sort();
            println!(
                "{scenario}: launch → first request answered: median {:?}, min {:?}, max {:?}",
                samples[2], samples[0], samples[4]
            );
        }
    }

    #[test]
    fn translation_replies_preserve_client_request_identity_including_errors() {
        for (text, expected_type) in [("repository", "translation"), ("", "error")] {
            let (tx, rx) = mpsc::channel();
            let config = Config {
                provider: "cli".into(),
                cli_program: "/bin/cat".into(),
                ..Config::default()
            };
            let mut app = new_app(config.clone(), tx);
            app.jobs.submit(
                &config,
                Work::Translation {
                    text: text.into(),
                    source: "en".into(),
                    target: "ru".into(),
                    request_id: "corrected-source".into(),
                },
            );
            let Event::Completed(_, reply) = rx.recv_timeout(Duration::from_secs(3)).unwrap()
            else {
                panic!("Expected translation completion")
            };
            assert_eq!(reply["type"], expected_type);
            assert_eq!(reply["request_id"], "corrected-source");
            if expected_type == "translation" {
                assert_eq!(reply["source"], "en");
                assert_eq!(reply["target"], "ru");
                assert_eq!(reply["text"], text);
            }
        }
    }

    /// Measurement for docs/ARCHITECTURE.ru.md (item 5): a provider takes 3 s to answer the
    /// first request; how long the request that replaces it takes to be shown.
    #[test]
    #[ignore = "measurement: cargo test --release --bin ranslator measure_ -- --ignored --nocapture"]
    fn measure_a_new_translation_behind_a_slow_one() {
        use std::io::{Read as _, Write as _};
        let listener = std::net::TcpListener::bind("127.0.0.1:0").unwrap();
        let base = format!("http://{}", listener.local_addr().unwrap());
        std::thread::spawn(move || {
            for stream in listener.incoming() {
                let Ok(mut stream) = stream else { return };
                std::thread::spawn(move || {
                    let mut data = Vec::new();
                    let mut buffer = [0; 4096];
                    let body = loop {
                        let read = stream.read(&mut buffer).unwrap_or(0);
                        if read == 0 {
                            return;
                        }
                        data.extend_from_slice(&buffer[..read]);
                        let text = String::from_utf8_lossy(&data).into_owned();
                        let Some(end) = text.find("\r\n\r\n") else {
                            continue;
                        };
                        let length = text[..end]
                            .lines()
                            .find_map(|line| {
                                let (name, value) = line.split_once(':')?;
                                name.eq_ignore_ascii_case("content-length")
                                    .then(|| value.trim().parse::<usize>().ok())?
                            })
                            .unwrap_or(0);
                        if data.len() >= end + 4 + length {
                            break text[end + 4..].to_owned();
                        }
                    };
                    let text = serde_json::from_str::<Value>(&body).unwrap()["q"]
                        .as_str()
                        .unwrap()
                        .to_owned();
                    if text.contains("slow") {
                        std::thread::sleep(Duration::from_secs(3));
                    }
                    let answer =
                        json!({"translatedText": format!("Translated: {text}")}).to_string();
                    let _ = write!(
                        stream,
                        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: {}\r\nConnection: close\r\n\r\n{answer}",
                        answer.len()
                    );
                });
            }
        });
        let mut config = Config {
            provider: "libretranslate".into(),
            endpoint: base,
            timeout_seconds: 20,
            ..Config::default()
        };
        config.dictionary.enabled = false;
        config
            .service_endpoints
            .insert("google".into(), "http://127.0.0.1:9".into());
        let work = |text: String, request_id: &str| Work::Translation {
            text,
            source: "en".into(),
            target: "de".into(),
            request_id: request_id.into(),
        };
        let mut times = Vec::new();
        for round in 0..3 {
            let (tx, rx) = mpsc::channel();
            let mut app = new_app(config.clone(), tx);
            app.resolved = config.clone();
            app.jobs
                .submit(&config, work(format!("slow first {round}"), "window-1"));
            // Let the first request reach the server.
            std::thread::sleep(Duration::from_millis(300));
            let started = Instant::now();
            app.jobs
                .submit(&config, work(format!("second {round}"), "window-2"));
            let second = app.jobs.generation;
            loop {
                let Event::Completed(id, _) = rx.recv_timeout(Duration::from_secs(30)).unwrap()
                else {
                    continue;
                };
                let shown = app.jobs.finish(id);
                app.jobs.dispatch();
                if shown && id == second {
                    break;
                }
            }
            times.push(started.elapsed());
        }
        eprintln!(
            "first request answered in 3 s: the replacing translation was shown after {times:?}"
        );
    }
}
