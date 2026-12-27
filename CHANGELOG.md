# Changelog

## 0.3.0-beta.5 — 2026-12-27 (beta)

Two Linux builds are published: **Standard** (recommended for everyone — local Saved Words, no cloud server connection) and **Ultimate** (identical plus optional Warblan / Ordentum cloud vocabulary sync). Tested on **Arch Linux / KDE Plasma Wayland** and in distribution containers. **Not launched on macOS.** Details and limits: [release notes](docs/RELEASE_NOTES_0.3.0-beta.5.md).

How to set up pronunciation and saved words: [Words: hear them, say them, keep them](docs/ULTIMATE_VOCAB_TTS.md).

### Added
- **QR codes in Search screen area**, read entirely on your computer. Select an area with a code and a card shows what it says; **Scan QR codes** (`Ctrl+Alt+Q`, the overlay, the tray menu or `ranslator --scan-qr`) finds every code on the screen. Links show their full address and open only when you choose **Open link**; Wi-Fi passwords and one-time password secrets stay masked until you reveal them ([details](docs/design/qr-scan.md)).
- **How a word sounds**: a row in the popup and the translator with the transcription (IPA), **Listen** and **0.7×**. The voice is Piper (with one-click voice downloader), espeak-ng, speech-dispatcher or a speech server with OpenAI's interface; the first three work offline, and a server is used only when you choose it. UK/US toggle for English. For a sentence, **Words…** picks one of its words.
- **Say it**: records you saying the word and shows which sounds the speech recogniser of Dictation understood differently.
- **Look up a word** (`Ctrl+Alt+W`, tray, `ranslator --look-up [WORD]`): type a word to see its transcription, hear it and translate it.
- **Save**: one press keeps a word with its translation, transcription and sentence in a database on this computer. In the **Ultimate** edition, connecting a Warblan / Ordentum Study server syncs saved words across devices; without a network they wait.
- **Settings → Words** with the voice, the accent, the slow speed, and (in Ultimate) the connection to the vocabulary server.
- `ranslator --pronounce [--slow] WORD [LANGUAGE]`; `--doctor` reports `pronunciation` and `vocabulary` (with `edition`), without keys.
- Compile-time edition split (`RANSLATOR_ULTIMATE=0|1`) separating **Standard** (local-only, no cloud vocabulary sync code or UI) from **Ultimate** (with cloud vocabulary sync).

### Changed
- Text that another app marks as a password on the clipboard is no longer picked up for translation on Linux.
- **Listen** no longer needs speech-dispatcher. It takes the best voice that is installed.
- SQLite is part of the program (`rusqlite` with its bundled copy); nothing new has to be installed to build or run Ranslator.
- `scripts/check-build.sh`: `RANSLATOR_BUILD_JOBS` limits the compilers of Rust and C++ together (by default half of the processors, at most 6), and the interface tests run in several processes (`scripts/run-ui-tests.py`).

### Fixed
- Translate as you type: text changed while the first answer with an automatic target language was on its way was not translated.

## 0.3.0-beta.4 — 2026-12-19 (beta)

Fixes the black update window. Tested on **Arch Linux / KDE Plasma Wayland** and in
distribution containers. **Not launched on macOS.** Details and limits:
[release notes](docs/RELEASE_NOTES_0.3.0-beta.4.md).

### Fixed
- **The update window was black**, with the light theme's dark text on it: it was a plain dialog without a background of its own. It is now a glass card like the welcome and Settings, readable in both themes, and a test checks the colours that reach the screen for it, the welcome card and Settings.
- Release notes in the update window read as text: tables show one row per line, list items as bullets, and code fences, rules and the repeated title are gone.

### Added
- `ranslator --update-preview` opens the update window for the latest release whenever you like, also when you already have it; offline it shows sample notes.

## 0.3.0-beta.3 — 2026-12-17 (beta)

Fixes Search screen area in the AppImage. Tested on **Arch Linux / KDE Plasma Wayland** and in
distribution containers. **Not launched on macOS.** Details and limits:
[release notes](docs/RELEASE_NOTES_0.3.0-beta.3.md).

### Fixed
- **AppImage: Search screen area results show inside Ranslator.** The 0.3.0-beta.2 AppImage was built without Qt WebEngine, so every engine ended on "not available". The portable build now compiles Qt WebEngine 6.140.1 against glibc 2.35 and bundles it.
- The AppImage with Qt WebEngine bundles the NSS crypto modules (on systems with a newer NSS, Chromium otherwise stopped Ranslator at the first search) and uses the system's `libOpenGL.so.0` (the one from Ubuntu 22.04 froze the screen overlay against a newer GLVND), with a small stand-in where the system has none.
- Systems that do not let Chromium sandbox web pages (no unprivileged user namespaces, as for an AppImage on Ubuntu 23.10 and later) no longer crash at the first search: the panel says why and offers **Open in browser**. `QTWEBENGINE_DISABLE_SANDBOX=1` shows the results in the panel without the sandbox.
- A missing results view is no longer shown as an engine failure: the panel shows a neutral card with **Open in browser** instead of **Retry** and **Try another engine**.

### Changed
- The AppImage is about 190 MB (was about 60 MB) because it includes Qt WebEngine.
- `scripts/package-portable.sh` builds with Qt WebEngine by default, tests the search view module (also without user namespaces) and refuses to package a bundle without it.

## 0.3.0-beta.2 — 2026-12-12 (beta)

Tested on **Arch Linux / KDE Plasma Wayland** (including live HTTP CONNECT and SOCKS5 proxy tests and portable multi-distro container verification). **Not launched on macOS.** Details and limits: [release notes](docs/RELEASE_NOTES_0.3.0-beta.2.md).

### Added
- **Proxy support (`Settings → Network`)**: system proxy detection (environment variables, KDE `kioslaverc`, GNOME `gsettings`, Flatpak portal), direct mode, and manual `http://`, `https://`, `socks5://` (remote DNS via `socks5h`), and `socks4://` proxies with bypass rules, hot-swapping without restart, Qt WebEngine proxy/auth forwarding, and a **Test connection** check.
- **System keyring credential storage**: provider API keys (across all saved provider profiles) and manual proxy passwords are stored in the OS keyring by default, never echoed back to the UI, logs, or `--doctor`, and legacy keys in `config.json` are migrated automatically. Saving unencrypted to `config.json` requires explicit confirmation when no keyring is available.
- **Quiet update notifications (`Settings → Startup → Updates`)**: checks GitHub Releases at most once every 24 hours (with `ETag` caching, channel-aware SemVer comparison, strict GitHub URL allowlist, and plain-text notes), routed through the configured proxy, with "Skip this version" and an opt-out toggle.

### Changed
- **Search screen area**: the results panel opens first by default for all four engines (even when Qt WebEngine is unavailable, showing a card with **Open in browser** and engine switching) unless **Show results in Ranslator** is turned off.
- Native Linux AppImage builds (`scripts/package-appimage.sh`) now bundle Qt WebEngine automatically when installed on the build host.

### Fixed
- Automatic redirects during Search screen area loading (such as Yandex SSO/SmartCaptcha and Bing sign-in redirects) no longer hijack the external browser or hide the overlay.
- Crash in Bing visual search when the embedded web view fails to start.

## 0.3.0-beta.1 — 2026-12-11 (beta)

Tested on **Arch Linux / KDE Plasma Wayland**. **Not launched on macOS**; other desktops were
not re-tested for this beta. Details and limits: [release notes](docs/RELEASE_NOTES_0.3.0-beta.1.md).

### Added
- Translate screen: translate all text on the screen in place.
- Search screen area: Circle to Search-style search with Google Lens, Bing, Yandex and TinEye; results panel, search history.
- Dictation with Voxtype, whisper.cpp or a custom command.
- Translation history with search, starring and limits by age, count and disk space.
- Engines: Google Translate, Yandex Translate, DeepL, Lingva and an Automatic fallback chain; local Ollama model kept loaded; streaming and parallel requests.
- Dictionary card for single words, translate as you type, searchable language picker, remembered target language.
- Russian interface, popup at the pointer on Plasma Wayland, welcome card.
- Shortcuts Show translator and Translate clipboard; flags `--window`, `--translate-clipboard`.
- `select_timeout_seconds` setting and slider: how long Translate next selection waits (default 5 s, 0 = no limit).
- Optional timing log (`RANSLATOR_TIMING=1`).

### Changed
- Translate next selection stops waiting after 5 seconds by default; the status line shows a countdown.
- File dialogs (Open image, Save selected area, whisper.cpp model) use the desktop portal with a readable fallback.
- KDE screenshots go through KWin; Qt WebEngine loads on first use; idle pages are released.
- Release bundles are built without Qt WebEngine.

### Fixed
- Language list closing on scroll and on click.
- Black, unreadable file dialogs.
- Several crashes and races in cards, popups, history files and capture modes.

## 0.2.0 — 2026-11-12
First public prerelease (Linux x86_64).

## 0.1.0 — 2026-10-18
Initial version.
