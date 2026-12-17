# Ranslator 0.3.0-beta.3 (beta)

Fixes **Search screen area** in the AppImage: image search results now show in the panel inside Ranslator, as in source builds. In 0.3.0-beta.2 the AppImage had no web view, so every engine ended on "not available". **This is a beta.**

## Where it was tested

| Platform | Status |
| --- | --- |
| **Arch Linux, KDE Plasma, Wayland** | **Developed and tested here**: Qt UI tests with and without Qt WebEngine; this AppImage in an isolated nested KWin session with a local stand-in for Google Lens (results in the panel; the card and **Open in browser** without user namespaces; the panel again with `QTWEBENGINE_DISABLE_SANDBOX=1`). |
| Ubuntu 22.04 / 24.04, Debian 12 / 13, Fedora 44, Arch (containers) | Portable AppImage ABI audit (glibc ≤ 2.35), Qt offscreen and X11 rendering, bundled OCR. These checks do not open the results panel. |
| Ubuntu 23.10 and later on a real desktop | **Not tested on a real machine.** The missing user namespaces were reproduced with bubblewrap. |
| Other Wayland desktops (GNOME, wlroots) and X11 | Code paths exist, but **were not re-tested on a real desktop for this beta**. |
| **macOS** | **Not launched.** Do not rely on Mac builds yet. |

Live Google Lens, Bing, Yandex and TinEye pages were not loaded for this beta: the panel was checked against a local stand-in page, and the engines' upload flows by the automated UI tests.

## What's new since 0.3.0-beta.2

### Search results inside Ranslator in the AppImage
- The AppImage and the portable archive include **Qt WebEngine 6.140.1** (Chromium 140), compiled for glibc 2.35 so the bundle still runs on Ubuntu 22.04 and newer. Only the widgets view is built: no PDF, printing, WebRTC, spelling, location or patented codecs. Chromium's third-party notices are included.
- The web engine still loads only with the first image search, so it adds neither start-up time nor memory until then.
- Fixed two problems that appeared once the web engine was bundled: Chromium stopping Ranslator at the first search on systems with a newer NSS (its crypto modules are now bundled), and the screen overlay freezing when the panel opened (the bundle now uses the system's `libOpenGL.so.0`, with a stand-in where the system has none).

### Systems without Chromium's sandbox
Chromium keeps web pages in a sandbox that needs unprivileged user namespaces. Ubuntu 23.10 and later allow them only to programs with an AppArmor profile, which an AppImage does not have; some containers forbid them too. Chromium then stops the whole program. Ranslator now checks this before the web engine starts: where the sandbox is not available, the panel says so and **Open in browser** shows the results instead.

To see the results in the panel anyway, start Ranslator with the sandbox turned off (web pages then run without it):

```sh
QTWEBENGINE_DISABLE_SANDBOX=1 ./Ranslator-0.3.0-beta.3-linux-x86_64.AppImage
```

### Clearer card without a results view
When there is no results view, the panel no longer shows an engine error with **Retry** and **Try another engine**, which cannot help; it shows a neutral card with **Open in browser** as the main action.

## Upgrading
Settings from 0.3.0-beta.2, 0.3.0-beta.1 and 0.2.0 keep working. **Show results in Ranslator** (Settings → Modes) stays as you set it; turn it off to keep opening results in the browser. The panel keeps its cookies and cache in `~/.local/share/ranslator/web` and `~/.cache/ranslator/web`; **Clear search data** deletes them.

## Downloads (Linux x86_64)
- `Ranslator-0.3.0-beta.3-linux-x86_64.AppImage`: portable build (glibc 2.35 or newer) with Qt, Qt WebEngine, Tesseract and English OCR. `chmod +x` and run it. About 190 MB.
- `Ranslator-0.3.0-beta.3-linux-x86_64.tar.gz`: the same package as an archive, for systems without FUSE.
- `ranslator-0.3.0-beta.3.tar.gz`: source archive; build with the steps in the README.
- `SHA256SUMS`: checksums of the release files.

Full change list: [CHANGELOG.md](../CHANGELOG.md).
