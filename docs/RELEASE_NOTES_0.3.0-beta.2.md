# Ranslator 0.3.0-beta.2 (beta)

Adds proxy support (HTTP/HTTPS/SOCKS4/SOCKS5), OS keyring credential storage, Search screen area panel reliability fixes, and quiet GitHub Releases update notifications. **This is a beta. Mark the GitHub / GitLab release as a pre-release.**

## Where it was tested

| Platform | Status |
| --- | --- |
| **Arch Linux, KDE Plasma, Wayland** | **Developed and tested here**: full Rust/Qt/CTest suite (`scripts/check-build.sh`), live end-to-end HTTP CONNECT and SOCKS5 (`socks5h` remote DNS + auth) proxy runs against Google Translate, and native `--doctor`/`--smoke-test`. |
| Ubuntu 22.04 / 24.04, Debian 12 / 13, Fedora, Arch (containers) | Portable AppImage ABI audit (glibc ≤ 2.35), Qt rendering and bundled OCR verified across distribution containers. |
| Other Wayland desktops (GNOME, wlroots) and X11 | Code paths exist, but **were not re-tested on a real desktop for this beta**. |
| **macOS** | **Not launched.** Do not rely on Mac builds yet. |

## What's new since 0.3.0-beta.1

### Proxy support (`Settings → Network`)
- **Modes**: **Follow system** (environment variables, KDE `kioslaverc`, GNOME `gsettings`, Flatpak `ProxyResolver` portal), **No proxy**, and **Manual proxy** (`http://`, `https://`, `socks5://`, `socks4://`).
- **No DNS leaks on SOCKS5**: `socks5://` resolves target domains through the proxy (`socks5h`).
- **Bypass list & loopback safety**: `localhost`, `127.0.0.1`, `::1`, and private networks bypass the proxy so local Ollama keeps working even when a manual proxy is enabled.
- **Applies everywhere inside Ranslator**: online translation engines, dictionary lookups, OCR pack downloads, visual search uploads + embedded Qt WebEngine view, update checks, and passwordless proxy forwarding for CLI providers. Hot-swaps immediately on Save with no restart.
- **Test connection**: probes the active translation engine, `raw.githubusercontent.com`, and the active visual search engine without sending user text.

### Secure credential storage
- Provider API keys (for every profile in `provider_profiles`) and manual proxy passwords are stored in your system keyring (Freedesktop Secret Service / KWallet / GNOME Keyring on Linux, Keychain on macOS, Credential Manager on Windows).
- Existing plaintext keys in `config.json` are migrated to the keyring automatically on startup (skipped silently if the keyring is locked or absent).
- If no system keyring is available, Ranslator asks for explicit confirmation before writing an unencrypted secret to `config.json` (mode `0600`), or you can supply secrets via environment variables.
- Stored secrets are never sent back to the UI, logs, error messages, or `--doctor` output.

### Search screen area panel fixes
- Automatic redirects during page load (Yandex `sso.dzen.ru` / `smartcaptcha.yandexcloud.net`, Bing `login.live.com`, or unknown hosts) no longer hijack the external browser or hide the overlay. Explicit link clicks still open in your browser.
- Fixed a null-pointer crash on Bing when the embedded web view fails to initialize.
- The results panel now always opens first by default for all four engines (showing a clean **Open in browser** / **Try another engine** card in builds without Qt WebEngine), unless **Show results in Ranslator** is unchecked in Settings → Modes.

### Quiet update notifications (`Settings → Startup → Updates`)
- Enabled by default (opt-out in Settings → Startup → Updates): checks GitHub Releases at most once every 24 hours with `ETag` caching, routed through the configured proxy.
- No personal data or unique identifiers are sent (`User-Agent: Ranslator/<version>`). Release notes are stripped to plain text and release URLs are strictly restricted to this repository's GitHub Releases pages.
- Beta builds receive both newer beta and stable releases; stable builds only receive stable releases. Includes **Check now** and **Skip this version**.

## Upgrading
Settings files from `0.3.0-beta.1` and `0.2.0` keep working automatically. Existing API keys are migrated into the system keyring when available; `network.proxy_mode` defaults to `system` and `check_updates` defaults to `true`.

Portable Ubuntu 22.04 AppImage builds remain built with `RANSLATOR_WEBENGINE=0` (keeping glibc ≤ 2.35 compatibility); Search screen area opens the in-app panel with **Open in browser**. Native Linux AppImage builds (`scripts/package-appimage.sh`) bundle Qt WebEngine automatically when installed on the host.

## Downloads (Linux x86_64)
- `Ranslator-0.3.0-beta.2-linux-x86_64.AppImage`: portable build (glibc 2.35 or newer), Qt, Tesseract and English OCR included. `chmod +x` and run it.
- `Ranslator-0.3.0-beta.2-linux-x86_64.tar.gz`: the same package as an archive, for systems without FUSE.
- `ranslator-0.3.0-beta.2.tar.gz`: source archive; build with the steps in the README.
- `SHA256SUMS`: checksums of the release files.

Full change list: [CHANGELOG.md](../CHANGELOG.md).
