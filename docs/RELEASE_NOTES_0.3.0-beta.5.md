# Ranslator 0.3.0-beta.5 (beta)

Ranslator 0.3.0-beta.5 brings offline QR code scanning, IPA pronunciation and neural speech, **Say it** pronunciation practice, **Look up a word**, and local Saved Words. Starting with this beta, two Linux builds are published: **Standard** (recommended for everyone) and **Ultimate**.

## Which edition should I download?

- **Standard** (`Ranslator-0.3.0-beta.5-linux-x86_64.AppImage` or `.tar.gz`): **Recommended for everyone.** Full offline screen translator, offline QR code reader (`Ctrl+Alt+Q` / `--scan-qr`), IPA pronunciation and neural speech (Piper with one-click voice downloader, espeak-ng, speech-dispatcher, OpenAI-compatible speech server, `0.7×` slow speech, UK/US toggle), **Say it**, **Look up a word** (`Ctrl+Alt+W`), local Saved Words (SQLite on this computer), and clipboard password exclusion. No cloud server connection is compiled in.
- **Ultimate** (`Ranslator-Ultimate-0.3.0-beta.5-linux-x86_64.AppImage` or `.tar.gz`): Identical to Standard **plus** cloud vocabulary server sync (`Settings → Words → Vocabulary`). **Only needed if you have a Warblan / Ordentum cloud profile.** Everyone else should download Standard.

## What's new since 0.3.0-beta.4

- **Offline QR code reader** in Search screen area and across the full screen (`Ctrl+Alt+Q`, overlay button, tray menu, or `ranslator --scan-qr`). Links show their full URL and only open when you choose **Open link**; Wi-Fi passwords and one-time password secrets stay masked until revealed.
- **IPA pronunciation and neural speech** row in the quick popup and full translator, with **Listen**, **0.7×** slow playback, and a **UK/US** accent switch for English. Supports Piper (with one-click voice downloader), espeak-ng, speech-dispatcher, or an OpenAI-compatible speech server. For a sentence, **Words…** lets you pick any word.
- **Say it**: records your voice and shows which sounds Dictation's speech recogniser heard differently.
- **Look up a word** (`Ctrl+Alt+W`, tray menu, or `ranslator --look-up [WORD]`): type a word to see its transcription, hear it, and translate it.
- **Saved Words**: press **Save** (`Ctrl+S`) to keep a word with its translation, transcription, and optional sentence in a local SQLite database (`rusqlite` bundled). Ultimate builds can also sync saved words with a Warblan / Ordentum Study server.
- **Settings → Words** for voice engine, accent, slow speed, and (in Ultimate) vocabulary server connection.
- **Privacy & fixes**: text marked as a password on the clipboard is skipped on Linux, and translate-as-you-type no longer drops edits made while the first auto-target response is still in flight.
- **CLI & diagnostics**: `ranslator --pronounce [--slow] WORD [LANGUAGE]`, and `ranslator --doctor` now reports `pronunciation` and `vocabulary` (including `edition`: `standard` or `ultimate`) without exposing keys.

## Where it was tested

- Arch Linux with KDE Plasma Wayland (unit tests, Rust/C++ checks, native Qt UI tests in English and Russian).
- Ubuntu 22.04 glibc 2.35 portable container build with bundled Qt WebEngine 6.140.1 and portability check.
- Multi-distribution container smoke checks for the Standard AppImage.
- **Not launched on macOS.**

## Upgrading

- Replace your previous AppImage (or unpack the `.tar.gz` archive) with the 0.3.0-beta.5 build. Your existing settings, history, and keyring credentials are preserved automatically.
- If you previously tried 0.3.0-beta.4, the glass update card, bundled Qt WebEngine Search results, and `--update-preview` are all included.

## Downloads (Linux x86_64)

- `Ranslator-0.3.0-beta.5-linux-x86_64.AppImage` — Standard AppImage (recommended for everyone)
- `Ranslator-0.3.0-beta.5-linux-x86_64.tar.gz` — Standard archive (no FUSE required)
- `Ranslator-Ultimate-0.3.0-beta.5-linux-x86_64.AppImage` — Ultimate AppImage (Warblan / Ordentum cloud sync)
- `Ranslator-Ultimate-0.3.0-beta.5-linux-x86_64.tar.gz` — Ultimate archive (Warblan / Ordentum cloud sync, no FUSE required)
- `ranslator-0.3.0-beta.5.tar.gz` — Source archive
- `SHA256SUMS` — SHA-256 checksums for all archives above

Full changelog: [CHANGELOG.md](https://github.com/ayovu/ranslator-screen-translator/blob/v0.3.0-beta.5/CHANGELOG.md)
