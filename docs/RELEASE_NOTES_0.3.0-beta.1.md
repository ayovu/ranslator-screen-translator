# Ranslator 0.3.0-beta.1 (beta)

A large update since 0.2.0: three new screen modes, a translation history, more translation
engines, a Russian interface and many speed-ups. **This is a beta. Mark the GitHub / GitLab
release as a pre-release.**

## Where it was tested

| Platform | Status |
| --- | --- |
| **Arch Linux, KDE Plasma, Wayland** | **Developed and tested here**: automated checks (Rust, native UI, portals, private headless KWin sessions) and hands-on runs in an isolated nested KWin session. |
| Other Wayland desktops (GNOME, wlroots) and X11 | Code paths exist and have container checks, but **were not re-tested on a real desktop for this beta**. Shortcuts, monitor capture and blur may differ. |
| **macOS** | **Not launched.** The Mac adapters were not built or run for this beta; do not rely on them. |

Known limits of the testing:

- Search screen area results for Google Lens were verified only against a local stand-in server
  (Google blocks the development network); Bing and Yandex uploads were tried for real with synthetic images.
- Dictation was tested with synthetic speech and the Voxtype / whisper.cpp tools of the developer's machine.
- The Open image dialog and the language list fix were checked in an isolated KWin session, not yet by a person on a daily desktop.

## New

### Screen modes
- **Translate screen** (Lens-style): translates all text on the screen in place, over a frozen screenshot.
- **Search screen area** (Circle to Search-style): select an area and search it with Google Lens, Bing, Yandex or TinEye.
  Results open in a panel inside the overlay (with Qt WebEngine) or in the browser; searches are saved in history.
- **Dictation**: speak into the translator with Voxtype, whisper.cpp or a custom command, with a floating pill, recovery actions and Esc to cancel.
- Selecting an area in one mode carries over to the others. Modes can be turned off in Settings → Modes.

### Translation
- **More engines**: Google Translate and Yandex Translate (no account), DeepL, Lingva, plus an **Automatic** mode that keeps text on a local Ollama model when one exists and falls back through online services otherwise.
- Local Ollama model is **kept loaded** and loaded ahead of time; translations stream in; up to 3 requests per engine run in parallel.
- **Dictionary card** for single words; **translate as you type**; a searchable **language picker**; remembered target language and recent-language chips.
- Clear explanations when an engine fails (blocked network, rate limits, missing key).

### History
- Searchable **translation history** (Ctrl+H) with starring, plus saved image searches with their pictures.
- Limits by age, number of entries and disk space in Settings → History; history files are safe with several Ranslator processes at once.

### Interface
- **Russian interface** (Settings → Languages, with Restart now); the Rust core's messages are translated too.
- The popup opens next to the pointer on Plasma Wayland; a welcome card for new users.
- Maximizable translator with room for long texts; every tool button has one name and one glyph; Snapshot toolbar folded into a compact capsule.
- New shortcuts: **Show translator** and **Translate clipboard**; command flags `--window` and `--translate-clipboard`.

### Fixes in the last round
- **Language list** (Original / Translation) no longer closes when scrolled or when a language is clicked.
- **Translate next selection** (for example double Shift) now **stops waiting after 5 seconds** instead of waiting forever,
  so an accidental press cannot translate text selected much later. The status line counts the time down, and
  **Settings → Shortcuts** has a slider (1–60 s or *No limit*; `select_timeout_seconds`) with an explanation under each timing.
- **Open image**, **Save selected area** and the whisper.cpp model chooser use the desktop's own file dialog through the portal (readable in light and dark themes), with a readable fallback.

### Speed (measured on the developer's machine)
- Screenshots on KDE go through KWin directly (about 5 ms instead of about 320 ms).
- Translate screen ready in 261 ms (was 651 ms); Snapshot shown in 9 ms (was 332 ms).
- Qt WebEngine loads with the first search and idle pages are released: idle memory 176 → 135 MB, start-up 105 → 82 ms.

## Upgrading
Settings files from 0.2.0 keep working; new options use defaults (`select_timeout_seconds` is 5).
Release bundles (AppImage / Flatpak) are built without Qt WebEngine: Search screen area opens results in the browser there.

## Checksums and assets
Attach the AppImage, Flatpak, source archive and `SHA256SUMS` built with the steps in [RELEASING.md](RELEASING.md).
Full change list: [CHANGELOG.md](../CHANGELOG.md).
