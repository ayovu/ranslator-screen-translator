# Ranslator 0.3.0-beta.4 (beta)

Fixes the update window: it opened black, and in the light theme its dark text could not be read. **This is a beta.**

In 0.3.0-beta.3 and earlier this window opens black. If that is how you see these notes now, this update fixes it.

## What's new since 0.3.0-beta.3

- **The update window is readable in both themes.** It was a plain dialog without a background of its own, so the screen showed black behind it. It now uses the same glass card as the welcome window and Settings.
- **Release notes read as text.** Tables show one row per line, lists show as bullets, and code blocks, rules and the repeated title are gone. Notes saved by an earlier version are cleaned the same way.
- **New command `ranslator --update-preview`.** It opens the update window for the latest release at any time, also when you already have it, so you can see how it looks. **Skip this version** there changes nothing; offline it shows sample notes. With the AppImage: `./Ranslator-0.3.0-beta.4-linux-x86_64.AppImage --update-preview`.
- A new UI test draws the update window, the welcome window and Settings in both themes and checks their background and the contrast of their text as it reaches the screen.

## Where it was tested

- **Arch Linux, KDE Plasma, Wayland**: developed and tested here. Qt UI tests with and without Qt WebEngine; this AppImage in an isolated nested KWin session, light and dark theme: the update window from `--update-preview` and from the update notice.
- **Ubuntu 22.04 / 24.04, Debian 12 / 13, Fedora 44, Arch (containers)**: portable AppImage ABI audit (glibc 2.35 or newer), Qt offscreen and X11 rendering, bundled OCR.
- **Other Wayland desktops (GNOME, wlroots) and X11**: not re-tested on a real desktop for this beta.
- **macOS**: not launched. Do not rely on Mac builds yet.

## Upgrading

Settings from 0.3.0-beta.3 and earlier keep working. Apart from the update window, nothing changed since 0.3.0-beta.3.

## Downloads (Linux x86_64)

- `Ranslator-0.3.0-beta.4-linux-x86_64.AppImage`: portable build (glibc 2.35 or newer) with Qt, Qt WebEngine, Tesseract and English OCR. `chmod +x` and run it. About 190 MB.
- `Ranslator-0.3.0-beta.4-linux-x86_64.tar.gz`: the same package as an archive, for systems without FUSE.
- `ranslator-0.3.0-beta.4.tar.gz`: source archive; build with the steps in the README.
- `SHA256SUMS`: checksums of the release files.

Full change list: [CHANGELOG.md](../CHANGELOG.md).
