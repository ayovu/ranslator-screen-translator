# Changelog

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
