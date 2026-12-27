<p align="center"><img src="assets/io.github.ranslator.Ranslator.svg" width="128" height="128" alt="Ranslator icon"></p>

# Ranslator

Translate selected text or words on your screen, then keep reading where you were.
A native Linux app with a Rust core, OCR and a floating translation popup.

![Snapshot: select a passage, then keep multiple translations open and arrange their cards](assets/screenshots/snapshot-demo.gif)

*Actual Snapshot recording: English → Spanish with local Ollama. Hold Shift for multiple selections, then drag the cards. [Recording notes](assets/screenshots/README.md).*

- **Select or capture.** Translate text selections, images and otherwise unselectable screen content.
- **Keep several translations open.** Select multiple regions, move and resize their cards, or expand one for comfortable reading.
- **Choose your engine.** Ollama, Google Translate or Yandex Translate (no account), DeepL, OpenAI-compatible APIs, CLI runtimes, LibreTranslate, Lingva or MyMemory. [Which one?](docs/USER_GUIDE.md#which-engine-should-i-choose)
- **Translate the whole screen, search an area, dictate.** *Translate screen* replaces all text in place, *Search screen area* sends a selection to Google Lens, Bing, Yandex or TinEye, and *Dictation* types what you say into the translator.
- **Hear, say and keep words.** See how a word is pronounced, listen to it, also slowly, check how you say it, and save it with one press. It works offline; with a server of your own the words appear on your other devices. [Set it up](docs/ULTIMATE_VOCAB_TTS.md). Not in a release yet.
- **Keep a history.** A searchable local history of translations and image searches, with limits you set.
- **Make it yours.** Preferred and fallback languages, editable source language, shortcuts, light/dark themes, OCR packs and a start-at-login toggle.

## What's new in the beta

| | |
| --- | --- |
| ![Translate screen: every text block on the screen replaced in place with its translation](assets/screenshots/screen-translate.png) | **Translate screen.** All text on the screen is replaced in place; *Original* shows the source again and *Copy all* copies the translations. |
| ![Search screen area: a selected region with a glowing frame and a toolbar with Search image, Google Lens, Search text and Translate](assets/screenshots/search-area.png) | **Search screen area.** Select a region, then search it as an image (Google Lens, Bing, Yandex, TinEye), search its text or translate it. Results open in a panel next to the selection (with Qt WebEngine) or in your browser. |
| ![History: saved translations with language pair, source (selection, dictation, snapshot, typed), star and time](assets/screenshots/history.png) | **History.** Every translation is kept on your computer with its languages and where it came from; search, star, reopen or delete. Limits by age, count and disk space are in Settings. |
| ![Settings, Shortcuts: a slider sets how long Translate next selection waits, with explanations under each timing](assets/screenshots/settings-shortcuts.png) | **Everything is adjustable, and explained.** Translate next selection stops waiting after a time you choose (5 s by default). **Dictation** types what you say into the translator; it needs a recorder and Voxtype, whisper.cpp or your own command ([guide](docs/USER_GUIDE.md)). |

Screenshots come from the running app on KDE Plasma Wayland with synthetic content and a local Ollama model ([notes](assets/screenshots/README.md)).

## Get it

[Releases](https://github.com/ayovu/ranslator-screen-translator/releases) · [Build from source](docs/USER_GUIDE.md#build-and-verify) · [User guide](docs/USER_GUIDE.md)

**Current: 0.3.0-beta.5 (beta).** See the [release notes](docs/RELEASE_NOTES_0.3.0-beta.5.md) and the [changelog](CHANGELOG.md). Linux packages are produced as **AppImage** and **Flatpak**, with Qt, Tesseract and English OCR included. Additional OCR packs include Ukrainian, Japanese, Chinese and Arabic. No LLM weights are downloaded automatically.

Automatic translation uses an available local Ollama model, kept loaded so the first translation does not wait, and keeps the text on your device, even when that model fails. Only without a local model does it use Google Translate online, then Yandex Translate when Google blocks your network (common behind VPNs), then MyMemory.

Developed and tested on **Arch Linux / KDE Plasma Wayland**; this beta was tested only there. Other Wayland desktops and X11 use their available integrations, but were not re-tested for this beta; shortcuts, monitor capture and blur can differ. **macOS is experimental and was not launched for this beta.** See the [platform validation notes](docs/PORTABILITY.md).

AUR and Flathub publication is planned; the app is not listed there yet. [Packaging and release details](docs/RELEASING.md).

## Build

Pick the row for the machine you build on. There are no cross builds: a Mac package is built on a Mac of the same architecture.

| Target | Build on | Command | Result | Runs on |
| --- | --- | --- | --- | --- |
| Linux x86_64 | Linux with the [build dependencies](docs/USER_GUIDE.md#build-and-verify) | `scripts/install.sh` (or `scripts/package-appimage.sh`, `scripts/package-flatpak.sh`) | `~/.local` install, AppImage or Flatpak | glibc desktops; Wayland or X11 |
| macOS Apple Silicon | An Apple Silicon Mac with Xcode | `scripts/package-macos.sh` | `dist/macos-arm64/Ranslator.app` and ZIP | macOS 14.4 or newer\* |
| macOS Intel | An Intel Mac with Xcode | `scripts/package-macos.sh` | `dist/macos-x86_64/Ranslator.app` and ZIP | macOS 14.4 or newer\* |

\* Qt 6.12's minimum. The script raises it to the newest minimum among the bundled libraries, which is the build machine's macOS when Homebrew compiles them from source. Linux and macOS share the glass controls and animations, adapting fonts, accent colors and icons to the desktop. Linux uses compositor blur when available; macOS uses Liquid Glass (26 and later) or vibrancy (14 and 15). Details: [Appearance](docs/USER_GUIDE.md#appearance) and [Mac build guide](packaging/macos/README.md).

For development on either platform, install the [platform dependencies](docs/USER_GUIDE.md#build-and-verify), then:

```sh
cargo build --release --locked
cargo run --release --locked -- --window
```

On Linux, `scripts/install.sh` installs to `~/.local`.

Optional: with Qt WebEngine installed (Arch `qt6-webengine`, Debian/Ubuntu `qt6-webengine-dev`, Fedora `qt6-qtwebengine-devel`), Search screen area shows image search results in a Ranslator window instead of the browser. `RANSLATOR_WEBENGINE=0 cargo build --release --locked` builds without it; the release AppImage and portable archive include it.

## Contribute

Bug reports, focused pull requests and platform testing are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md); platform ports and coding agents should also follow the [shared architecture guide](docs/AGENT_GUIDE.md).

The interface is available in English and Russian (Settings → Languages → Interface language, or `RANSLATOR_UI_LANGUAGE=ru`, which takes precedence). After choosing another language, **Restart now** beside it saves the settings and restarts Ranslator in that language; it is not offered inside Flatpak, where Ranslator must be quit and started again. Want to translate it into another language? Start with the [translation guide](docs/TRANSLATING.md). English is the source language; community catalogs are separate from OCR packs.

[GNU GPL v3](LICENSE). Bundled components retain their own licenses.
