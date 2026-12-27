# Ranslator user and build guide

A native Linux translator with a Rust core and Qt 6 widgets, developed on KDE Plasma/Wayland. macOS adapters and local packaging are experimental and still require real-Mac validation. Select text in another application, or capture the screen and select OCR words. No background model download or root input access; a browser engine (Qt WebEngine) loads only to show Search screen area results.

![Compact translation popup](../assets/screenshots/quick-light.png)

Native Qt render with sample text over a test backdrop. On KDE, the live window uses compositor background blur.

## Install

Build artifacts are separated by platform. Use the installed `~/.local/bin/ranslator` on the original Arch/KDE machine. Portable packages are built locally; this repository does not publish binaries automatically.

- **Portable Linux AppImage:** `scripts/package-portable.sh` creates `dist/portable/Ranslator-<architecture>.AppImage` using a glibc 2.35 baseline. Run `chmod +x` on the file before launching. Without FUSE, set `APPIMAGE_EXTRACT_AND_RUN=1`. See [portable build instructions](../packaging/portable/README.md) and the actual validation report before sharing.
- **Flatpak:** package the portable AppDir using the instructions above, then `flatpak install --user dist/portable/Ranslator.flatpak`. Launch with `flatpak run io.github.ranslator.Ranslator`; the required Freedesktop runtime is installed separately. The package declares host-command and accessibility permissions for desktop integration.
- **Native Arch:** install dependencies below, then `scripts/install.sh`. This installs to `~/.local` and adds a menu entry. `scripts/uninstall.sh` preserves settings. A native Arch AppImage from `scripts/package-appimage.sh` uses the builder's newer libraries; it is separate from the portable build.
- **macOS:** build on the target Mac with `scripts/package-macos.sh`; see [Mac instructions](../packaging/macos/README.md). No verified Mac binary is produced on Linux. Apple Silicon and Intel outputs remain separate.

For source archives, contribution guidelines, and release preparation, see [CONTRIBUTING.md](../CONTRIBUTING.md) and [docs/RELEASING.md](RELEASING.md). No GitHub Actions are required or configured.

Developers and coding agents adapting the app to another platform should follow
the [shared architecture and platform contribution guide](AGENT_GUIDE.md).

Both bundles contain Tesseract, the English OCR model, Qt and required native libraries. They do not bundle an LLM or a voice: the voices for [Listen](#voices-and-transcription) are programs of your system. Automatic mode discovers a running local Ollama instance and its first installed model, also one started after Ranslator (it looks again when you translate, at most once a minute). If none is available, it sends the text to Google Translate online (no account), then to Yandex Translate, then to MyMemory, and the widget displays the provider that produced each translation. When a local model is available, a failed request to it is reported instead of sending the text online.

## Use

| Action | Default shortcut | Behaviour |
| --- | --- | --- |
| Translate selection | `Alt+Shift+C` (Option+Shift+C on a Mac) | Select text in another app first, then press it to translate that selection. |
| Translate next selection | `Ctrl+Alt+R` | Press it, then select text in another app within 5 seconds: the next settled selection is translated, then it stops. If nothing is selected in time it stops waiting by itself. Press it again (or `Esc` in the translator) to stop sooner. |
| Auto translate | `Ctrl+Alt+Y` | Translate every new selection in other apps until you press it again (or `Esc` in the translator). |
| Snapshot | `Ctrl+Alt+O` | Capture the current monitor where supported, then click or drag across recognized words. |
| Scan QR codes | `Ctrl+Alt+Q` | Find every QR code on the screen. Part of **Search screen area**, and turned off with it. |
| Look up a word | `Ctrl+Alt+W` | Type a word to hear it, see how it is pronounced and translate it. See [Words](#words). |
| Show translator | unbound | Show the full translator with its text field focused, or hide it when it is in front, like a click on the tray icon. |
| Translate clipboard | unbound | Open the full translator and translate the clipboard, like **Translate clipboard** in the tray and **⋯** menus. |

The three selection actions are trigger rules you can mix: **Translate selection** acts only when you press it, **Translate next selection** waits for your next selection, and **Auto translate** translates every selection until turned off. Translate selection leaves a running listener alone and can be turned off in **Settings → Shortcuts**. Settings saved before it existed gain its default chord unless another action already uses it; it then starts unset. It reads the selection through Accessibility on macOS, data-control on Wayland and PRIMARY on X11. Mac apps that keep their selection out of Accessibility, such as browsers and Electron apps, are read with ⌘C, after which every clipboard item is restored; password fields are never read. Desktops without a way to read the current selection, such as GNOME without data-control, explain that Translate next selection or Snapshot still work.

**Show translator** and **Translate clipboard** start unbound for new and existing settings, so they never take a chord another application already uses; record one in **Settings → Shortcuts** to type text to translate without reaching for the tray. The optional modes **Translate screen** (`Ctrl+Alt+E`), **Search screen area** (`Ctrl+Alt+F`) and **Dictate** (unbound) can be turned off in **Settings → Modes**. A turned-off mode keeps its chord in **Settings → Shortcuts** but does not register it, so other applications, or another Ranslator action, can use that chord. **Look up a word** has no switch; clear its shortcut if you do not use it.

The first launch shows a short welcome card with these shortcuts, the optional modes and which translation engine receives your text; **Translation settings** opens that page, and closing the card in any way keeps it from coming back (settings files from earlier versions count as already welcomed). Click the tray icon to show or hide the translator, middle-click it for Snapshot; the tray menu starts with **Open translator**, **History** and the capture modes (**Snapshot**, **Translate screen**, **Search screen area**, **Dictate** when enabled) and **Look up a word**, each with its shortcut, then **Translate next selection** and **Auto translate** (checked while they wait), **Translate clipboard** and **Open image…**. The app starts in the tray by default. A translation opens a compact tool window over your current application, without a taskbar entry. Click outside, press Escape or close it to dismiss. **Open full translator** (the application-window button) opens the full translator explicitly, and the full-screen button (arrows out to the corners) reads the translation full screen; `ranslator --window` does the same. Open settings from the tray or with `ranslator --settings`. Disable **Settings → Languages → Show translations as a compact popup** for the full-window workflow. Use **Quit** in the tray menu to exit. The full translator translates shortly after you stop typing, immediately after a paste and whenever you change a language; it skips text it already translated with the same languages, and keeps the previous result dimmed until the new one arrives. Turn this off in **Settings → Languages → Translate as you type**. `Ctrl+Enter` (⌘↩ on a Mac) always translates immediately. `Ctrl+Shift+S` swaps languages and texts, `Ctrl+Shift+C` copies the translation. **Listen** buttons read the original or the translation aloud when a voice is installed, and the row under a translation is about the word itself; see [Words](#words). **Translate next selection** and **Auto translate** leave the translator open. While Translate next selection waits, its button reads **Waiting for a selection…** with a ×; **Auto translate** is tinted and shows an accent dot. Click the button again, press its shortcut again or press `Esc` in the translator to stop. A selection translated while the translator is open appears in it; a closed translator shows it in the compact popup. Auto translate fills an open translator without taking the focus from the app you read; Translate next selection brings it forward. **Stop** cancels listening and discards pending results. **Copy** copies the translation. Drag the top header to move the frameless window, or its edges to resize it. The language-swap button reverses the last translated language pair. A target language you choose by hand (in the translator, the popup or a chip) stays chosen for later selections and after a restart; choose the automatic entry, which names the language it resolves to (such as **Auto · English**, the same name in every picker), to go back to the preferred/fallback rule. A failed translation shows the reason with **Retry**, which sends the same request again, and **Change provider…**, which opens **Settings → Translation**. Up to three chips under the language bar switch the target in one click (`Alt+1`…`Alt+3`): your recent targets, then the preferred and fallback languages. The bar at the bottom holds actions: **Translate next selection**, **Auto translate**, and the capture modes **Snapshot**, **Translate screen** and **Search area** (modes turned off in **Settings → Modes** are hidden); hover one for what it does and its shortcut. Each starts its tool and, pressed again while the tool runs, stops it. The capture modes step aside for the screenshot: the translator hides while the mode runs and returns, with its size, text and focus, when the mode ends in any way (done, `Esc`, pressed again, cancelled or failed); a translator that was closed stays closed. In a narrow window the bar keeps every action and shows some as icons only, the capture modes last; a waiting **Translate next selection** keeps its name. **⋯** holds **Dictate** (when enabled), **Translate clipboard** and **Open image…**. `Esc` first stops a waiting Translate next selection or Auto translate, then leaves a text or language field that has your text; the next `Esc` hides the window. Closing Settings with unsaved changes asks whether to save or discard them. On KDE Plasma (Wayland) the compact popup opens next to the pointer: KWin reports the pointer position through a short-lived script and, when the build found LayerShellQt, the popup is a layer-shell overlay placed there; it grows away from the pointer when a longer translation arrives. Set `RANSLATOR_LAYER_SHELL=0` to keep an ordinary window, which KWin places itself (the pointer is then not queried). Portable bundles, the AppImage and the AUR `ranslator-bin` package are built without LayerShellQt, so there the popup is always an ordinary window that KWin places. Elsewhere on Wayland the compositor places it.

Snapshot freezes the current screen before OCR finishes. The frozen screen is lightly shaded, and the area you drag shows at full brightness. Start selecting immediately: a selection made before full-screen OCR completes is recognized as a smaller crop, on an independent worker so an earlier translation cannot block recognition. No intermediate full translator window opens. After selection the frozen overlay leaves and the compact result appears over your original application. Enable **Settings → Text recognition → Copy selected snapshot text to clipboard** to copy the source automatically.

Snapshot selection uses the actual screenshot pixels, scaled without changing the aspect ratio. All recognized words have a visible outline, even away from the pointer; hovering and selecting strengthen the highlight. Drag across words to translate (a flat drag along a line, or down a column, takes the words it crosses), click a single word, or press `Ctrl+A` then `Enter` for everything. The toolbar is one compact capsule floating over the screenshot. It starts with the capture-mode switcher, **Snapshot | Translate screen | Search area**: the other two modes reuse the current screenshot and the selected words (turned-off modes are not offered, and on a narrow screen only the current mode keeps its name). The first hint also names the Translate screen shortcut. drag it by its grip (double-click the grip to reset); it stays where you left it until Ranslator quits and is translucent until the pointer, keyboard focus or one of its panels is on it (opaque with Reduce transparency). Its icons are **Select all** (`Ctrl+A`), **Copy text** (`Ctrl+C`, recognized text without translating), **Keep open** and **Open in translator**; hover one for its name. The language chip, such as **→ RU**, opens the searchable language list for new selections. The main button reads **Translate all** until words are selected, then **Translate** (`Enter`). The **⋯** menu holds zoom and Fit (`Ctrl++`, `Ctrl+-`, `Ctrl+0`). Progress and confirmations appear briefly in a small label beside the toolbar. Scroll to zoom or right-drag to pan. `Esc` cancels the snapshot when no expanded reader is open. Settings → Text recognition offers current monitor, all monitors, area selection, and the system picker. On Plasma Wayland, current-monitor and all-monitor captures come directly from KWin (`RANSLATOR_KWIN_SCREENSHOT=0` turns this off); area selection, Flatpak, and a KWin that refuses use an installed Spectacle for direct capture, including through the host-command bridge in Flatpak. Current monitor follows KWin's active output and the screenshot's output metadata; the fullscreen surface is explicitly bound to that monitor. All monitors opens a separate fullscreen selection view on each output, with that monitor’s crop at its own scale. Translation cards stay on the output where the text was selected; Escape or Cancel closes the whole snapshot session. X11 supports direct capture. Other Wayland desktops use the screenshot portal or an explicitly enabled compositor integration; portal capabilities determine whether an exact monitor can be selected. See the platform notes below. Images can also be opened from the tray menu.

Drag the bottom-right grip of a translation widget or snapshot card to resize it. Its full-screen reading button expands that translation; snapshot cards remain in the same overlay, preserving the other cards and their source links. Tap **Shift** by itself, press **Esc**, or use the return button to restore the previous size and position. Shift+arrow and Shift+mouse selection remain available for copying text, and long translations scroll. The quick widget also retains a separate **Open full translator** button.

**Multiple translations:** turn on **Keep open** in the toolbar, choose a target language there, or hold `Shift` or `Ctrl` while selecting the first region. The frozen screen then stays open until `Esc` or **Cancel**, and further selections on any monitor add cards without needing to hold the modifier. This mode is shared across all snapshot windows, including while OCR is still running. Each card has a matching numbered, colored source underline and connector. Drag its header to move it; click anywhere on a card to bring it forward. Language changes, Copy, Retry and Close affect only that card. You can select several areas before OCR finishes. Requests keep their own results and run at most two at a time (up to 32 unfinished requests). Closing a card removes its queued work and ignores late results; leaving the snapshot cancels the whole session. Running CLI processes are stopped; an HTTP call already sent may run on until it finishes or reaches its configured timeout, but a closed card no longer holds up new ones (at most two closed cards' calls run beside the working ones). Ordinary selection still opens the existing compact popup.

**Translate screen** (`Ctrl+Alt+E`) freezes the screen, reads every block of text and paints its translation over the original, in the language chosen on its toolbar (**Settings → Modes → Translate into**). Click a block to copy its translation, double-click it to open it in the translator, hold `Space` (or turn on **Original**) to see the original. When it opens from another mode with an area selected, only that area is read and translated and the rest of the screen is dimmed; **Whole screen** on the toolbar extends it to everything.

**Search screen area** (`Ctrl+Alt+F`) freezes the screen; drag or circle what you want to look up, then choose **Search image**, **Search text**, **Translate**, copy or save. **Translate** translates the selected area in place, on the frozen screen, as Translate screen does for the whole screen; a small bar beside the area shows the progress and offers **Copy** (the translation), **Open in translator** (the recognized text and its translation, in the translator) and × to show the original again (`Esc` does the same). Moving the selection or selecting another area goes back to the original. The engine for Search image (Google Lens, Bing, Yandex or TinEye) is chosen beside the button and in **Settings → Modes**. In builds with Qt WebEngine (the AppImage, and source builds where `qt6-webengine` is installed), **Show results in Ranslator** in Settings → Modes, on by default, shows the results in a panel inside the frozen screen instead of the browser, as Circle to Search does on a phone: the selection stays, and the panel opens beside it (at the bottom on a narrow screen). Select another area while the panel is open to search it too; each search gets a chip with its picture at the top of the panel, and choosing a chip switches between the results (the four most recent stay loaded, older ones load again; once the panel has been out of sight for a minute, only the current one stays loaded). The chips of the whole session stay, up to 50 (then the oldest goes, and the panel says so); scroll the row with the mouse wheel or the touchpad, or use the arrows at its ends when it is longer than the panel. Hover a chip and click its ×, or press `Delete`, to remove it. Clicking the current chip again goes back to its first results page. The panel's header switches the engine for the current picture and has **Back** (`Alt+Left`), **Forward** (`Alt+Right`, when there is a page to go forward to), **Reload**, **Open in browser**, **Move**, **Collapse** and **Close**. **Back** never leaves the results: it stops at the first results page and skips cookie and check pages. To put the panel on another edge, drag its header to the left, the right or the bottom (an outline shows where it will go), or click **Move**; the edge stays until Ranslator quits. **Collapse** shrinks the panel to a small tab at its edge so you can select what was under it; click the tab, or search another area, to open it again. Drawing a selection that reaches under the open panel moves it out of the way by itself. `Esc` closes the panel first and the frozen screen next. Links to other sites open in your browser, and the frozen screen steps aside with its results: press the Search area shortcut again, or choose **Back to search results** in the tray menu, to return to them, until you start a new Search area. A cookie dialog or a robot check (Google, Cloudflare on TinEye) is yours to answer in the panel; Ranslator says what is waiting and goes on afterwards. A search never loads forever: after about 20 seconds without progress, or when the engine is unreachable, unavailable or answers with an error, the panel says so and offers **Retry** and **Try another engine**. When Bing or Yandex shows its start page instead of the results, the panel searches once more and then offers **Open in browser** too, which copies the picture and opens the engine's page to paste it. **Open in browser** opens Bing and Yandex results as they are; Google Lens and TinEye results cannot move to a browser, so it copies the image and opens the engine's page for you to paste it with `Ctrl+V`, which is also what Search image does without the panel. With two or more Bing or Yandex results it offers **Open this result** and **Open all results**, each in its own tab. The panel keeps its own cookies, cache and history, separate from your browser; **Clear search data** beside the setting deletes them. While history keeps image searches (**Settings → History**), they are saved in **History → Searches** with their picture, engine and time; clicking one opens Search area again with Bing and Yandex results as they were, and searches the picture again on Google Lens and TinEye. The other searches made in the same Search area come back with it as chips. The panel keeps web pages in Chromium's sandbox, which needs unprivileged user namespaces. Where the system does not allow them (Ubuntu 23.10 and later allow them only to programs with an AppArmor profile, which an AppImage does not have), the panel says so and **Open in browser** shows the results; started with `QTWEBENGINE_DISABLE_SANDBOX=1`, Ranslator shows them in the panel without that sandbox.

**QR codes** (in Search screen area): select an area with a QR code and a card shows its content. To find every code on the screen, press `Ctrl+Alt+Q` (**Settings → Shortcuts → Scan QR codes** changes it), choose **Scan QR codes** on the overlay or in the tray menu, or run `ranslator --scan-qr`. Codes are read on your computer, and nothing is sent or opened by itself: a web link shows its full address with **Open link** and **Copy**, a Wi-Fi password or one-time password secret stays masked until you reveal it, and a text can be translated.

**Switching capture modes:** Snapshot, Translate screen and Search area are one frozen screen with one selection. The switcher on each toolbar (**Snapshot | Translate screen | Search area**) changes what happens to the selection and never takes a new screenshot or drops the selection; hover a mode for what it will do. From Search area with an area selected, **Snapshot** opens Snapshot with that area already translated in a card, and **Translate screen** translates just that area (then **Whole screen** for everything); without a selection they work on the whole screen as when started by their shortcuts. In the other direction, the words selected in Snapshot (or its active card) and the area translated in Translate screen stay selected in Search area.

In Settings, choose your preferred and fallback languages. Text detected in the preferred language uses the fallback. The full translator, the compact popup, each snapshot card and Settings share one language picker: click it or start typing to search by English, native or interface-language name or by ISO code (`ger`, `deu`, `Deutsch`, `немецкий`), move with ↑/↓, choose with Enter and restore the previous choice with Esc. Recently used languages and detection come first. Text that is not a language reverts to the previous choice when you leave the field; a valid code that is not listed, such as `pt-BR`, is passed to the provider as typed. **Auto · RO**, for example, identifies a detected source, not a confirmed language. Very short or mixed-language selections can be misdetected; choose the source manually to translate the original text again. Each snapshot card keeps its own language choices, and older responses cannot replace a corrected translation. Available output languages depend on your provider/model.

Shortcuts support one, two, or three presses within a configurable interval. Recent KWin and native X11 support modifier-only sequences such as `Shift` twice or `Ctrl+Shift` three times; the macOS adapter requires Input Monitoring permission for these gestures. Keep each modifier press under 400 ms. GNOME Wayland requires ordinary chords such as `Ctrl+Alt+R`; its Shell integration cannot observe arbitrary modifier taps while another native Wayland app has focus. For desktops without shortcut registration, bind the commands `ranslator --translate-selection`, `ranslator --select`, `ranslator --listen`, `ranslator --snapshot`, `ranslator --look-up`, `ranslator --toggle-window` and `ranslator --translate-clipboard` in the desktop settings. The app reports shortcut conflicts instead of replacing another app's binding.

In **Settings → Shortcuts**, click a shortcut's **Record** field, then press and
release the desired keys. The highlighted field says **Listening** while recording.
`Esc`, clicking elsewhere or leaving the window cancels an unfinished recording.
Set **1–3 presses** separately, then **Save**. The **×** beside a shortcut turns it
off, leaving the action without a shortcut (the button, tray and menu entries keep working), and
**Reset to defaults** restores every default chord with a single press. Recording suppresses Ranslator's own
shortcut actions. Desktop-reserved keys may be intercepted; a portal-assigned
shortcut whose actual keys are unknown is reported instead of guessed.

Three timings on the same page decide how the shortcuts and selections behave; each is explained
under its field. **Translate next selection waits** (a slider, 1–60 seconds or **No limit**;
default 5 s, `select_timeout_seconds`, 0 = no limit) is how long Translate next selection waits
for you to select text before it stops by itself, so a shortcut pressed by accident, such as
`Shift` twice while typing, does not translate text you select much later. While it waits, the
translator's status line counts the seconds down (`Select text in another app within 4 s…`) and
then says that it stopped waiting; a selection that is still settling when the time runs out is
still translated. **Time between presses** (150–2000 ms, default 450, `tap_window_ms`) is the
longest pause between the presses of a 2- or 3-press shortcut: shorter means fewer accidental
triggers while typing. **Wait for selection to settle** (100–3000 ms, default 500,
`selection_delay_ms`) is how long a selection must stay unchanged before it is translated.

**History:** the clock button in the translator header, or `Ctrl+H`, opens your translation history: translations from the translator, selections and Snapshot cards, newest first, each with its languages, where it came from and when. Type to search both the original and the translation. Click an entry to show it in the translator again without a new request; hover it to copy the translation, star it or delete it. Translate as you type keeps one entry per text while you edit it, and repeating the latest translation adds nothing. Screen translate fills a whole screen at once and is not recorded. **Searches** lists your image searches from Search screen area, each with its picture; click one to open it again, or delete it. **Clear all** asks before deleting everything, image searches and their pictures included. History is stored only on this computer in `$XDG_DATA_HOME/ranslator/history.jsonl` (normally `~/.local/share/ranslator/`), readable only by you; image searches are in `searches.jsonl` beside it, with their pictures (at most 512 px, the newest 200 searches) in `searches/`; it stores text longer than 8 KB shortened. Empty `history.jsonl.lock` and `searches.jsonl.lock` files beside them let a second Ranslator process, such as one started by `ranslator --snapshot`, change the history without losing another process's entries. **Settings → History** chooses what is kept and for how long: **Keep history** turns saving on or off (existing entries stay until cleared); **What to keep** saves **Translations** (the text and its translation) and **Image searches** (a picture of the searched area and the results link) separately; Snapshot and Translate screen keep no screenshots, only the text you translate. **Keep for** deletes entries older than 1 day, 7, 30 or 90 days or 1 year (`history.keep_days`, 0 = forever, the default); **Most entries** keeps the newest 10–5000 translations (`history.max_entries`, default 500; image searches at most 200); **Most disk space** caps the translations, searches and pictures together at 10 MB–1 GB (`history.max_megabytes`, default 100). When a limit is reached the oldest entries go first; starred translations are never deleted by a limit but count toward the disk space. The limits apply at startup, when settings are saved and with each new entry. The page shows how many translations, starred entries and image searches are saved and how much space they use, with **Open folder** and **Clear history…** (press twice to confirm). `history.save_translations` and `history.save_searches` store the two kinds; settings files without these keys use the defaults.

### Start at login

Use **Start at login** in the tray menu or **Settings → Startup**. This switch
applies immediately; the Settings **Save** button is not required. Errors leave
the displayed state tied to the system's response. Closing and reopening Settings
does not lose a pending change.

- **Native Linux / AppImage:** registers an XDG autostart entry with `--background`.
  Keep the AppImage in its permanent location; moving or deleting it breaks the
  saved launcher. Relaunch from the new location and enable startup again. The
  app reads existing registration when the menu/settings opens or focus returns.
  Minimal compositor sessions must run XDG autostart entries themselves.
- **Flatpak:** requests startup through the Background portal; the desktop may
  ask permission. The public portal has no read-only status query, so the switch
  explicitly displays its last confirmed response. Changes made in other tools
  cannot be verified here. A missing/unsupported portal produces an error.
- **macOS:** the packaged `.app` registers through Login Items. If approval is
  required, use **Open Login Items settings**; uncheck the switch to cancel the
  registration. A loose development executable cannot register this way. Actual
  registration and login behavior still require testing on a Mac, including
  whether a full window appears when compact popup mode is disabled.

Native Linux paths containing `=` or line breaks are rejected with instructions
to move the app. Generated entries contain the launcher and fixed startup arguments;
they do not copy environment variables or credentials.

## Translation providers

| Provider | Configuration |
| --- | --- |
| Automatic | Checks `127.0.0.1:11434` in the background when the desktop app starts or settings change, and again when you translate or open the translator if the last check is more than a minute old, so an Ollama started later is used without restarting; uses your chosen installed Ollama model, otherwise the first available, and loads it in the background (see **Keep the model loaded** under Ollama). A translation started before the first check has finished waits for it (at most 5 seconds) instead of going online. Once a local model was found, a later check never switches to an online service; if you stop Ollama, save the settings or restart Ranslator to translate online again. With a local model, text stays on your device: if Ollama fails, the error is shown and nothing is sent online; choose Google Translate, Yandex Translate or MyMemory to use an online service. Without a local model it tries Google Translate, then Yandex Translate, then MyMemory, and the widget names the provider that answered; when it had to switch, the status line says why, for example *Google Translate is limiting requests from this network — used Yandex Translate.* An engine that blocks your network is skipped for 5 minutes. Text then leaves your device. |
| Ollama | Base URL defaults to `http://127.0.0.1:11434`; **Refresh** lists models from the configured runtime. Choose a model or type its name. Localhost keeps requests on your device. **Keep the model loaded** (5 minutes, 30 minutes by default, 2 hours, or until Ranslator quits) is how long Ollama keeps the model in memory after a translation; Ranslator also loads it when it starts, when settings are saved and when the full translator opens, so the first translation does not wait for the model to load. "Until Ranslator quits" unloads it when you quit Ranslator (also when it is ended with `kill`, Ctrl+C or logout). |
| Google Translate | No account or key. Text is sent to `translate.googleapis.com` (the endpoint Crow Translate and Translate Shell use) in parts of up to 4500 characters; Google detects the source language. Heavy use can be rate-limited for a while (HTTP 429). Networks Google considers suspicious, often VPNs and shared addresses, get an "unusual traffic" block for minutes to hours; Ranslator reports it and, in Automatic mode, uses the next engine. |
| Yandex Translate | No account or key. Text is sent to `browser.translate.yandex.net`, the service Yandex Browser uses to translate pages, in parts of up to 1500 bytes, one line per item so line breaks survive; Yandex detects the source language. Yandex can also block a network with a CAPTCHA; that is reported like Google's block. |
| DeepL | API key from your DeepL account, or the `RANSLATOR_API_KEY` variable. Keys ending in `:fx` use DeepL API Free (`api-free.deepl.com`), others DeepL API Pro (`api.deepl.com`); a Base URL overrides this for a proxy. Optional formality (more or less formal) applies where DeepL supports it. |
| Compatible LLM API | Base URL ending in the API prefix, e.g. `https://your-server/v1`; model and API key. Uses `/chat/completions`. Also supports compatible local servers on localhost. |
| LibreTranslate | Base URL, plus an API key if the server requires one (the public `libretranslate.com` does); uses `/translate`. When the server refuses a request, its own explanation is shown, such as where to get a key. |
| Lingva | Instance URL; left empty, `https://lingva.ml` is used, which is often offline. Lingva forwards text to Google. Public instances are often down or behind bot checks; use one you host or trust. When the server does not answer, the error names it; enter another server or choose Google Translate, which gives the same results directly. |
| MyMemory | No account required; text is sent to `api.mymemory.translated.net` in pieces of up to 500 bytes. The anonymous daily quota is 5000 characters, so longer selections are refused up front; an optional email address (sent with each request as MyMemory's `de` parameter) raises it to 50000. When the quota is used up, the error says when it resets. MyMemory needs a source language: short text is matched against your preferred, fallback and OCR languages. |
| Local command | Executable and JSON argument array. Input text arrives on stdin; UTF-8 stdout is the translation. No shell interpolation. |

For a CLI adapter, arguments can contain `{source}` and `{target}`. The same values are supplied as `RANSLATOR_SOURCE` and `RANSLATOR_TARGET`; the source is `auto` unless you chose one. Wrap runtimes that require a prompt in a small script; logs belong on stderr. The app itself never inserts selected text into command arguments or a shell command.

### Which engine should I choose?

There is no free online engine without limits; pick by what matters to you.

- **Free online, no account (Google Translate, Yandex Translate, MyMemory).** Nothing to install and good quality, but they are unofficial or anonymous endpoints with limits you cannot raise. Google and Yandex block networks that send a lot of traffic, which hits VPNs and shared or office addresses even if you translate little; you cannot undo such a block from Ranslator, only wait or change network. MyMemory allows 5000 characters a day (50000 with an email address). **Automatic** tries them in this order and moves on when one blocks you, so it is the least troublesome free choice. Your text goes to these companies.
- **With a key (DeepL).** A free DeepL API account (card verification required) gives 500000 characters a month with stable limits and very good quality; Ranslator switches between DeepL API Free and Pro by the key. Your text goes to DeepL.
- **Local LLM (Ollama).** Nothing leaves your computer and there are no rate limits, but you need a model (2–5 GB for a small one such as `qwen2.5:3b`), memory to hold it, and ideally a GPU. Loading the model takes seconds (about 2 s on a GPU machine with the files cached; longer on CPU only); **Keep the model loaded** and the warm-up at startup and when the translator opens hide that wait. Keeping it loaded uses memory (VRAM) while you are not translating. Small models make more mistakes than online engines on long or unusual text.
- **Local machine translation (translateLocally, Argos Translate) through Local command.** Fast, offline, small (tens of MB per language pair) and CPU-friendly, but each model covers one language pair, and quality is below online engines. Ranslator has no preset for them; they are not tested with it. Use **Local command / runtime → Custom command** with a small script, because Ranslator sends `auto` as the source unless you chose one, and these tools need a real pair. For [translateLocally](https://translatelocally.com) (Bergamot models, the engine behind Firefox's translations), after downloading a model with `translateLocally -d <model>` (see `translateLocally -a`):

  ```sh
  #!/bin/sh
  # ~/.local/bin/ranslator-bergamot: text on stdin, translation on stdout.
  source=${RANSLATOR_SOURCE:-auto}; [ "$source" = auto ] && source=en
  exec translateLocally -m "$source-$RANSLATOR_TARGET-tiny"
  ```

  For [Argos Translate](https://github.com/argosopentech/argos-translate), after `argospm install translate-en_ru` (and the pairs you need), use `exec argos-translate --from-lang "$source" --to-lang "$RANSLATOR_TARGET"` as the last line instead. Argos starts Python and loads the model for every translation, which takes a second or more; translateLocally's tiny models start faster. Choose the script as the CLI executable with `[]` as arguments.

An explicitly chosen provider never falls back to another service; its errors suggest alternatives such as Automatic. Online services retry once after a dropped connection or a temporary server error, and stop between parts of long text when you cancel. Identical requests to machine-translation services (not LLMs) are answered from a small in-memory list of recent results, so repeated selections do not use quota again. Text without letters, such as numbers, is shown unchanged without a request.

Built-in LLM providers and CLI presets share instructions to translate every sentence faithfully, preserve uncertainty, negation and numbers, and copy code expressions verbatim. Reported refusals, output limits and provider failures produce actionable errors; authentication, quota and timeout errors are distinguished. These checks use response metadata and cannot establish semantic accuracy or reliably detect a refusal written as ordinary prose. Compare an unexpected result with the source and retry or change models.

Settings → Translation discovers models when opened. Under **Local command / runtime**, **Detect runtimes** searches PATH and common user installation directories for Codex, Claude Code, OpenCode and Antigravity CLI (`agy`). Programs are found as in your terminal: your own installs (`~/.local/bin`, `~/.cargo/bin`, npm, Bun, nvm, Homebrew, Nix) come before the system's `/usr/bin` unless your PATH lists the system directory first; an absolute path you enter is used as it is. Dictation engines and `ffmpeg` are found the same way. Choosing a preset fills editable executable and argument fields, wraps stdin in a translation prompt, and extracts response text. **Custom command** keeps raw stdin/stdout behavior. The model and timeout remain editable.

Each provider and CLI runtime remembers its own URL, model, credentials, command arguments and timeout. Switching restores that draft and refreshes its model list; **Save** persists all drafts while the selected provider supplies the active translation settings. Late discovery responses cannot replace another provider's models. Ollama selects the first available model if the saved model is missing; compatible APIs also allow manually entered IDs absent from their catalog. Manual executable and argument changes survive switching runtimes.

OpenCode lists models from the installed runtime, with a default filter for identifiers explicitly labeled `-free` or `:free`; availability and quotas belong to the upstream provider. This is a CLI integration, not a claim that coding models run locally. Existing CLI authentication is used; expired logins must be renewed in the runtime. Detection does not log in or send text. Presets run in temporary empty directories with restricted tool settings where supported; never enable bypass-permissions flags for translation.

 **Refresh** also works with compatible APIs that implement `/models`; servers without that endpoint still accept a typed model name. Model discovery sends no selected text. Install large LLM weights through your runtime; Ranslator does not download them implicitly.

Flatpak can reach host Ollama over localhost and run detected or manually configured host CLI runtimes through `flatpak-spawn --host`. This requires the declared `org.freedesktop.Flatpak` permission; denied access produces an explicit error. Host execution uses the existing host login and a shared private temporary directory. It does not require copying credentials into the sandbox. Custom OCR model files should be selected from a directory accessible inside the sandbox; the app's private data directory works without adding filesystem permissions.

## OCR and desktop support

English OCR runs locally with bundled `tessdata_fast`. **Settings → Text recognition → OCR languages** lists the chosen languages by name, in the interface language, in recognition order: the first is preferred, **↑** moves one earlier and **×** removes it (one always stays). Each shows whether its model is installed. A missing model makes recognition fail, so it is marked **Not installed**, and one short notice under the list names every missing language: **Download…** opens the language packs with the ones from the catalog below selected; for any other, **How to install** unfolds the command for your distribution's package (Arch `tesseract-data-<code>`, Debian/Ubuntu `tesseract-ocr-<code>`, Fedora `tesseract-langpack-<code>`; Flatpak, Snap and AppImage builds use a custom model directory instead). The saved value stays Tesseract's `ocr_languages` string, such as `eng+deu`. **Choose installed languages…** detects bundled, downloaded, system and custom `.traineddata` models (the `osd` orientation model is not a language and is not listed). Search by language name in the interface language, English name or code, tick the languages to use or click **Select all**, then **Use selected → Save**. Select all follows the current search and Installed only filter; it includes rows outside the visible scroll area. **Refresh installed models** picks up models installed while the dialog is open. Your existing language order is preserved and newly ticked languages follow in the order you tick them; choosing installed models performs no download. Open **Settings → Text recognition → Language packs** to download any of 24 curated languages, including Ukrainian, Chinese, Japanese and Arabic. The dialog shows download sizes and verifies SHA-256 checksums against a pinned upstream revision before installing. **Select all** and **Download all packs** install the whole catalog in one operation. Installation is separate from activation: all installed languages can be active together, although more active languages can slow recognition. Downloading the whole catalog preserves your active language set. Packs are stored in `$XDG_DATA_HOME/ranslator/tessdata` (normally `~/.local/share/ranslator/tessdata`), including inside Flatpak's private storage. Downloads happen only after a download button is pressed; Save applies the active OCR selection. Save keeps settings open, and Close leaves the last saved values in place.

On macOS, Snapshot reads text with Apple Vision by default. It runs on the device, needs no model downloads, detects languages on its own and uses the OCR languages as preferences; it also reads small, light-on-dark and mixed-script screen text that the bundled English Tesseract model misses. Vision compiles its recognizer the first time each app uses it after installation or a macOS update, which takes about a minute, so Ranslator prepares it in the background at startup. **Settings → Text recognition → Recognition** switches to the bundled Tesseract engine and its language packs (`"ocr_engine": "tesseract"`); `"auto"`, the default, means Vision on macOS and Tesseract elsewhere. If Vision fails, the error says so instead of silently changing engines.

For languages outside the catalog, put compatible `.traineddata` files in a custom directory and select them in the same checklist. The optional code field still accepts values such as `eng+ukr`. Discovery and recognition use the same directories, including `TESSDATA_PREFIX` and standard Linux/Homebrew locations; orientation-only `osd` data is excluded from the language list. Custom, managed, bundled and system models can be combined. Text translation itself supports more languages than the OCR catalog. Maintain the catalog with `python3 scripts/update-ocr-catalog.py` after reviewing the pinned revision and language list in that script; it downloads the listed models to calculate checksums without bundling their weights.

| Platform | Implementation and validation boundary |
| --- | --- |
| Arch/KDE Wayland | Primary selection, KDE shortcuts, modifier-only gestures with keystate v5, direct KWin/Spectacle/portal capture, and monitor-aware overlays. Real desktop checks have run on the development machine. |
| Native X11 | Primary selection, passive global key grabs, modifier-only gestures, and direct capture/region selection. Isolated Xvfb interaction tests pass; a physical multi-monitor X11 desktop remains a separate validation step. |
| GNOME Wayland | Screenshot portal and AT-SPI selection fallback. An experimental, explicitly enabled Shell companion adds compositor integration; its supported versions and limits are documented under `integrations/gnome/`. Arbitrary modifier-only gestures are not supported. |
| Other Wayland compositors | Selection through ext/wlr data-control or AT-SPI; screenshots and global shortcuts depend on the installed portals. Desktop command bindings are available where shortcut registration is missing. Exact monitor targeting and blur depend on compositor support. |
| macOS / Apple Silicon and Intel | Source adapters for AX selection, ScreenCaptureKit capture at the display's pixel resolution, Apple Vision OCR, shortcuts and AppKit blur, plus a native `.app` build script. Builds, passes the local checks and packages on Apple Silicon with macOS 27; the desktop checks in the [Mac handoff](PORTABILITY.md#mac-handoff) are still pending, so it remains experimental, not a verified release. |

Wayland does not expose arbitrary applications' internal text or global mouse-release events. Data-control selection uses a configurable quiet period (500 ms by default); pauses while dragging can trigger early. AT-SPI works only when the source application exposes selected text. Images, protected fields and inaccessible canvases require OCR. KWin's modifier protocol reports modifiers only, so short Shift presses while typing can resemble a gesture; ordinary chords avoid that ambiguity.

See [validation and platform limits](PORTABILITY.md). A successful container render is evidence of compatible bundled libraries, not proof that every compositor integration works.

## Words

Ranslator says how a word is pronounced, lets you check how you say it, and keeps the words you want to learn. [Words: hear them, say them, keep them](ULTIMATE_VOCAB_TTS.md) is the short version, with the setup of voices and of the vocabulary server; this section has the details.

### The word row

Under the translation in the compact popup there is one line about the original text. In the translator the same line stands below the original, in place of the character count, when the original is a word or a short phrase, or when you select a word inside a longer text.

- **The transcription** (IPA), between slashes.
- **Listen** (the loudspeaker, `Ctrl+P`) says the word; **0.7×** (`Ctrl+Shift+P`) says it slowly. The button you pressed stays tinted while the sound lasts: press it again to stop. Closing the popup stops the sound too.
- **Say it** (the microphone, `Ctrl+M`) records you saying the word and shows which sounds were understood differently.
- **Save** (the star, `Ctrl+S`) keeps the word. A filled star and **Saved** mean that you have it already.

For a sentence the row offers **Listen**, **0.7×**, **Save** and **Words…**, the words of the sentence to choose from. The row is then about the chosen word, with its translation, and remembers the sentence it came from. When the word cannot be translated, the line under the row says why. **Save** without a choice keeps the whole sentence, up to 200 characters. What cannot work is not shown: without a program that speaks there is no Listen, without a speech recogniser no microphone. **Settings → Words** says what is missing.

**Look up a word** (`Ctrl+Alt+W`, the tray menu or `ranslator --look-up [WORD]`) opens the popup with a field to type in. The transcription follows while you type, because it is made on your computer; the translation waits for `Enter`, so half a word is never sent to a translation service. `Enter` also says the word, unless you turn that off. When the translator is open, the action goes to its text field instead. A looked-up word is recorded in the translation history like typed text.

`ranslator --pronounce [--slow] WORD [LANGUAGE]` prints the transcription in a terminal and says the word.

### Voices and transcription

| Voice | Sounds | Needs |
| --- | --- | --- |
| Piper | natural | `piper-tts` and a voice file for the language |
| espeak-ng | clear, like a robot | the package `espeak-ng` |
| speech-dispatcher | as you set it up | `spd-say` |
| Speech server | natural | a server with OpenAI's `/audio/speech` interface, on your computer or online |

**Automatic** takes a Piper voice for the language, then espeak-ng, then speech-dispatcher. It never chooses the server, because that sends the text away. The sound is played by a program of your system, the first of these that works: `pw-play`, `paplay`, `aplay`, `ffplay`, `mpv` (on macOS `afplay`). In the AppImage and the Flatpak, all these programs are the ones of your system; Ranslator does not contain them.

The transcription comes from espeak-ng, also when another voice speaks. It is made by rule, so it can be wrong for names and rare words. There is none for Ukrainian, Belarusian, Bulgarian, Slovene, Lithuanian, Latvian, Danish, Icelandic, Korean and Norwegian: espeak-ng often stresses the wrong syllable there (in Ukrainian in more than one word of four) or gets the sounds wrong. Listen works in these languages, but it may stress a word wrongly.

**Settings → Words** has these choices; the names in brackets are those under `pronunciation` in the settings file:

- **Show how a word is pronounced**: the transcription, the voice and **Say it** (`enabled`). Without it the row only offers **Words…** and **Save**;
- **Voice** (`engine`: `auto`, `piper`, `espeak-ng`, `speech-dispatcher` or `server`), with a line that says what speaks now or what is missing. **Try the voice** says a sentence with the choices on the page, before you save them; **Check again** looks for the programs again;
- **Piper voices**, the folder with their files (`piper_voices`). Left empty, Ranslator looks in the folders `piper-voices`, `piper` and `piper-tts` of `~/.local/share`, and in `/usr/share/piper-voices`, `/usr/local/share/piper-voices` and `/usr/share/piper-tts`;
- **English accent**, when the text does not say which (`english`: `british` or `american`);
- **Slow speed**, 0.5–0.9 of the normal one (`slow`, default 0.7);
- **Say a looked-up word when I press Enter** (`speak_lookups`);
- for **Speech server** the **Server address** (`server_url`, for example `http://127.0.0.1:8880/v1`), the **Model** (`server_model`), the **Voice name** (`server_voice`) and, if it needs one, a **Key**. An address on another computer must be `https`. The key can also come from the environment variable `RANSLATOR_SPEECH_KEY` (another name: `server_key_env`), which wins.

### Saying it

Press the microphone, say the word, stop speaking. The recording ends after a short silence, or after six seconds. The speech recogniser of [Dictation](#dictation) writes down what it heard, on your computer, and Ranslator compares both words, first as text and then as sounds: words that sound alike count as the same. The answer stands under the row: “Understood as …”, and where something differed, “Different:” with the transcription in which those sounds are marked. Press the button again when you have said the word, or `Esc` to give up; the popup stays open.

This is the opinion of a speech recogniser, not of a teacher. It guesses towards real words, so a small mistake may pass; it may miss a rare word, a name or a very short word such as “hour” that you said well; and it does not judge your accent. The recording is deleted right after. The microphone also closes when you close the window.

### Keeping words

**Save** writes the word with its translation, both languages, the transcription, the part of speech, a definition, the sentence it came from and the time to `$XDG_DATA_HOME/ranslator/vocabulary.sqlite` (normally in `~/.local/share/`), readable only by you. It never waits for a network. Nothing is saved without a press. A word that you save while its translation is still on the way gets it a moment later, even if you close the popup. Its language is the one you chose or the translation found; as long as neither is known, the word is kept without a language and without a transcription. **Settings → Words** turns Save off (`vocabulary.enabled`), or only the sentence (`vocabulary.save_context`).

Press the button of a saved word for more: **Undo save** (after a press just now), **Review again soon**, **I know this word** or **Learn it again**, and **Remove**. After Remove the button says **Undo**.

Without a server the words simply stay on this computer. With a connection to your Study server they appear on your other devices, and words saved there appear here. Only words you save are sent, and only to that server:

1. In Study, make a key for this computer: **Settings → Connected → Connect something new → Connect Ranslator or the phone**. Say which device it is and when the key ends, and press **Make the key**. It shows two lines, once.
2. Press **Copy both lines**. Here, open **Settings → Words**, paste them into the field under **Vocabulary** and press **Connect** (the **Save** button of the window does the same). Ranslator tries the key at once and then shows the server, the last exchange, when the key ends, and how many words are saved and waiting. **Sync now** does not wait for the next exchange; **Disconnect**, pressed twice, forgets the key and keeps the words.

Ranslator sends a word two seconds after you save it, looks for news every fifteen minutes, and sends what is left for a moment when it quits. Whatever could not be sent waits in the database, also over a restart, and Settings → Words says how many words wait. After a failure it tries again after 30 seconds, then after longer pauses of up to an hour. When the server refuses the key, sending stops, nothing is lost, a notification says so once, and Settings → Words asks for a new key. That also happens when you remove the key in Study: it ends at once, and the words stay on both sides.

- The same word saved on two devices is one card. Different corrections on two devices both stay; for the same field the later one wins.
- When your server was restored from an older backup, it asks for everything, and Ranslator sends it all words once more. What you saved, corrected or removed here since then is there again.
- **Undo** takes back the last press. If the word was already there from another device, it stays there. **Remove** removes the word everywhere.
- The two lines are kept in `vocabulary-key` beside the settings file, readable only by you, and are never shown again. For scripts, the environment variables `STUDY_VOCAB_URL` and `STUDY_VOCAB_TOKEN` do the same and win over the file. The address must be `https`, or a server on this computer.

### Troubleshooting

- **No Listen**: install espeak-ng, then press **Check again** in Settings → Words. `ranslator --doctor` lists the voices it finds under `pronunciation`.
- **`piper` is installed, but Ranslator does not use it**: the package `piper` of most distributions sets up gaming mice. The voice is `piper-tts`, and it needs a voice file for the language, two files with the same name: `….onnx` and `….onnx.json`.
- **No transcription**: espeak-ng is missing, or it is not good enough in this language (see above).
- **Words do not arrive on the other device**: Settings → Words says what is wrong and when it tries again; `ranslator --doctor` shows whether a server is connected and how many words wait, under `vocabulary`.

## Dictation

Dictation lets you speak instead of typing: Ranslator records your voice, turns it into text with a speech-to-text engine on your computer, and translates it. Nothing you say leaves the computer; only the recognized text goes to your translation provider, as typed text would.

### What you need

- A speech-to-text engine that is already installed: Voxtype (`voxtype transcribe`, using the engine and model configured in Voxtype), or whisper.cpp's `whisper-cli` (Arch: `whisper-cpp`) with a ggml model, or your own command. Ranslator never downloads a model.
- A microphone recorder: PipeWire's `pw-record` (installed with PipeWire), or `parecord` (pulseaudio-utils) or `arecord` (alsa-utils). Inside Flatpak the recorder and engine run on the host.

Before you press anything, the microphone button says whether dictation is ready: its tooltip explains how it works and shows the shortcut, and an amber dot on it means something is missing; the tooltip then names what. **Settings → Modes → Dictate** shows the same check in full.

### Start and stop

- **Microphone button** in the translator's text field or in the compact popup. The text goes where you pressed it.
- **Dictate shortcut** (unbound until you record one in **Settings → Shortcuts**; `ranslator --dictate` does the same) or **Dictate** in the tray menu, from any application.

While you speak, a pill shows **Listening… speak now**, a level meter that moves with your voice, the elapsed time and how it ends: **Stops after 1.5 s of silence**. The microphone button turns red. To finish:

- just pause (the pause length is a setting), or press **Stop**, the microphone button or the shortcut again: what you said is transcribed;
- **Cancel** (or `Esc` while a Ranslator window is active) throws the recording away.

A recording also ends at the longest length you allow (2 minutes by default). The pill then says **Transcribing with whisper.cpp…** (or Voxtype, or your custom command).

### Where the text goes

The pill always ends by saying where the text went:

- **Microphone in the translator:** the text is inserted at the cursor and translated (**Inserted into the translator and translated.**). Turn off **Translate text dictated into the translator** to only insert it.
- **Microphone in the compact popup:** the popup translates the text and stays a popup.
- **Shortcut or tray while you work in another application:** Ranslator does what **After dictation** says, and while you speak the pill floats at the bottom of the screen over that application (on Plasma Wayland as an overlay that never takes the focus):
  - **Translate it in the translator window** (default): the translator opens with the text and its translation;
  - **Show the translation in the compact popup**;
  - **Copy the transcript**: nothing opens; paste the recognized text with `Ctrl+V` wherever you want;
  - **Copy the translation**: nothing opens; the translation is copied.
- **Shortcut while the translator is the active window:** as the microphone in the translator.

If the translator is open but hidden behind your application, the pill still floats where you can see it, and the translator comes forward with the result.

### Settings

**Settings → Modes → Dictate**:

- the switch turns dictation (button, shortcut and tray entry) on or off;
- **Speech-to-text engine**: **Automatic** (Voxtype, else whisper.cpp with a model, else your custom command), Voxtype, whisper.cpp or **Custom command**. Below it, Ranslator lists what it found (✓/✗ for each engine and the recorder) and whether dictation is ready; **Check again** looks again after you install something. A copy in your own folders, such as `~/.local/bin/voxtype`, is preferred over the system's `/usr/bin/voxtype` (see **Detect runtimes** above for the order);
- **whisper.cpp model**: found automatically in `~/.local/share/voxtype/models`, `~/.local/share/whisper.cpp`, `~/.cache/whisper.cpp` and similar folders, or chosen with **Choose…**;
- **Custom command**: for example `my-stt --input {wav} --language {language}`; it must print the text. It runs as an argument list, never through a shell;
- **Spoken language**: **Detect automatically**, **Same as the translator's source language**, or **Choose a language**. Naming the language helps with short phrases;
- **Stop listening after a pause** and **Pause length** (0.8–5 s); **Longest recording** (30 s–10 min);
- **After dictation**: what the shortcut and the tray do, see above;
- **Test microphone** listens for 3 seconds and shows the level only: nothing is recorded or transcribed. It says whether the microphone works, heard only silence, or sent no sound.

### Troubleshooting

- **Dictation needs setup** appears instead of listening, with what is missing: install the engine or recorder it names, or choose a model, then press **Check again**. **Set up dictation** opens the settings above.
- **No speech was recognized** or **The recording is too short**: speak after **Listening… speak now** appears, closer to the microphone; run **Test microphone**; name the spoken language.
- **Ranslator can't reach the audio server**: PipeWire or PulseAudio is not running; check your sound settings.
- The engine failed: the pill shows the engine's own message; **Try again** records again, **Open settings** goes to the engine settings. Make sure the engine works on its own, for example `whisper-cli -m MODEL -f file.wav`.
- The text stops too early or too late: change **Pause length**, or turn off **Stop listening after a pause** and press **Stop** yourself.
- **The text could not be copied to the clipboard**: on Wayland a background application can copy only when the compositor offers the data-control protocol (KDE Plasma, wlroots compositors). Choose **Translate it in the translator window** instead.

Recordings are kept in a private temporary folder only until they are transcribed. Builds configured with `-DRANSLATOR_QT_MULTIMEDIA=ON` record through Qt Multimedia instead of a recorder program. See the [design notes](design/dictation.md).

## Appearance

Linux and macOS share the rounded glass surfaces, capsule buttons, quiet toolbar icons, thin edges, body-shaped shadows, compact type scale and animated segmented mode bar. The interface uses the system UI font, with embedded Inter and Noto fallbacks for CJK, Arabic, Hebrew, Devanagari, Bengali and Thai. CJK translation text selects regional font variants from the target language. Other scripts depend on available system fonts.

On Linux, KDE WindowSystem supplies compositor blur and background contrast, clipped to the visible rounded body. Without compositor blur support, the same material becomes opaque for readability. Desktop theme icons replace the built-in glyphs when available; missing icons retain their drawn fallback. Keyboard labels keep Linux's Ctrl/Alt conventions, and Ctrl+Enter translates.

The Settings portal supplies the system light/dark preference, accent color, reduced-motion preference and higher-contrast preference, including changes while the app is running. Light accent colors use dark text and checkmarks. Higher contrast removes transparency and strengthens secondary text. **Settings → Appearance → Reduce motion** and **Reduce transparency** remain available even without a portal; system accessibility preferences take precedence over leaving those switches off. Explicit light/dark choices still override the system theme. If the portal is absent, Qt's palette supplies the theme and accent. Linux window fades use Qt surface opacity, so they work on Wayland without requesting unsupported whole-window opacity.

This is a KDE glass implementation, without optical refraction. The referenced [`liquid-glass-rs`](https://github.com/Stapxs/liquid-glass-rs) uses macOS 26+ AppKit and cannot render on Linux. The shared design lives in `native/design.cpp`; platform blur adapters supply the backdrop without changing the widget layout.

On macOS the platform adapters supply San Francisco with PingFang, Hiragino or Apple SD Gothic Neo, the user's accent color and SF Symbols. The window body is Liquid Glass (`NSGlassEffectView`) on macOS 26 and later and vibrant `NSVisualEffectView` material before that. Shortcuts read ⌥⇧C rather than Alt+Shift+C, and ⌘↩ translates. The system Reduce motion and Reduce transparency settings apply too. `ranslator --design-preview DIR` writes `glyphs.png`, every icon at 16–48 px in both themes, drawn and native side by side. Preview backdrops are synthetic; they do not establish compositor blur behavior.

## Build and verify

Arch dependencies:

```sh
sudo pacman -S --needed rust gcc cmake ninja pkgconf qt6-base qt6-wayland qt6-svg kglobalaccel kwindowsystem layer-shell-qt tesseract tesseract-data-eng xcb-util-keysyms libxcb libxkbcommon
cargo run
cargo test --all-targets
cargo test --test core repeated_shortcuts
cargo fmt --check
cargo clippy --all-targets -- -D warnings
cargo build --release --locked
```

Give every checkout or worktree of this repository its own `CARGO_TARGET_DIR`, or leave the variable unset. Cargo takes two checkouts for the same package, so in a shared folder it can start a program that was built from the other one's sources without building anything.

Qt 6.4+ is required. KDE Frameworks GlobalAccel and WindowSystem are optional for development builds, as is `layer-shell-qt` (popup placement at the pointer on Plasma Wayland; turned off with `-DRANSLATOR_LAYER_SHELL=OFF` and never used by portable bundles, whose private Qt it would not match; a source build that does not find it prints a CMake warning); portable release builds require them and the X11 libraries so the bundle retains those integrations. On other desktops, the appropriate adapter/portal is used; without a blur provider the material becomes opaque. `qt6-webengine` is optional as well: when CMake finds it, Search screen area can show image search results in a panel inside the frozen screen (`-DRANSLATOR_WEBENGINE=OFF`, or `RANSLATOR_WEBENGINE=0 cargo build`, leaves it out; release bundles include it, which makes the AppImage about 190 MB). On Linux the build embeds the results view as a module that loads Qt WebEngine only with the first search, so WebEngine adds neither start-up time nor memory until then. CMake resolves platform libraries for Cargo. `clang-format -i native/*.cpp native/*.hpp` formats the UI bridge.

Portal integration tests use a fake screenshot service on a private D-Bus session, covering accepted, cancelled, failed, concurrent and stale requests without capturing your desktop:

```sh
cmake -S native -B build/ui-tests -DRANSLATOR_UI_TESTS=ON
cmake --build build/ui-tests --target ui_tests -j 2
ctest --test-dir build/ui-tests --output-on-failure
python3 scripts/run-ui-tests.py build/ui-tests/ui_tests  # the same in several processes, faster

cmake -S native -B build/portal-tests -DRANSLATOR_PORTAL_TESTS=ON
cmake --build build/portal-tests --target portal_tests -j 2
ctest --test-dir build/portal-tests --output-on-failure
```

`scripts/check-build.sh` runs the formatting checks, the lints and all of these tests. It uses half of the processors and at most six jobs, for Rust and C++ alike; `RANSLATOR_BUILD_JOBS` sets another number.

```sh
./target/release/ranslator --doctor
./target/release/ranslator --pronounce ubiquitous
printf 'Hello, this is a test sentence.' | ./target/release/ranslator --translate es
./target/release/ranslator --ocr picture.png
./target/release/ranslator --image picture.png
QT_QPA_PLATFORM=offscreen ./target/release/ranslator --smoke-test /tmp/widget.png
QT_QPA_PLATFORM=offscreen ./target/release/ranslator --design-preview build/design-preview
scripts/package-appimage.sh
scripts/package-flatpak.sh
python3 scripts/verify-bundles.py
# Optional on a running KDE Wayland desktop; opens each package briefly:
python3 scripts/verify-bundles.py --kde-blur
```

Packaging downloads official linuxdeploy tooling on its first run. The Flatpak wrapper uses the already-built AppDir and requires the matching Freedesktop runtime, without installing a compiler SDK. A corresponding flatpak-builder manifest is in `packaging/flatpak/`. Host CLI tests run with synthetic executables and cover discovery, output limits, exit errors, cancellation, denied permission and descendant cleanup. Changing that runtime requires checking the bundled libraries' glibc requirements. Nothing is published to Flathub or AppImageHub by these scripts.

For an optional live integration check, launch the app and run `/usr/bin/python3 scripts/check-desktop.py` with Python GObject/AT-SPI and `wl-clipboard` installed. It uses a synthetic PRIMARY selection, verifies that it reaches the compact popup and produces a translation, and restores the previous text selection. It can call the configured provider. Unit tests use fixtures and a local mock HTTP server.

`/usr/bin/python3 scripts/check-snapshot.py` additionally compiles a temporary fullscreen fixture and verifies KDE shortcut → screenshot → OCR → zoom/fit → selected-text translation. Use Automatic snapshot mode and Spectacle. It refuses to translate a capture that does not match the fixture. It temporarily covers the current monitor and calls the configured provider. Both live checks require an idle desktop session.

With the regular app stopped, `/usr/bin/python3 scripts/check-monitors.py` covers each physical monitor with a synthetic fixture, then verifies current-monitor and combined-desktop captures and fullscreen placement on each output. It uses a temporary profile and makes no translation requests. Requires KDE Wayland, Spectacle, XWayland, xdotool and Python GObject/AT-SPI. The native UI suite also covers provider switching, stale model replies, saved profiles, and model selection; Rust tests cover bounded model discovery and profile serialization.

`/usr/bin/python3 scripts/check-multi-snapshot.py` uses a private D-Bus session, Xvfb display, temporary configuration, synthetic image and local mock API. It exercises real mouse gestures, three selections before OCR, Tesseract, out-of-order translation replies, dragging and Escape through the release binary. It never captures the user's desktop or calls a cloud provider. Requires Xvfb, xdotool, fontconfig, Python Pillow/GObject and AT-SPI; saves the rendered test scene as `build/multi-snapshot.png`.

To check per-monitor snapshot windows and live material on an isolated KDE compositor, run `python3 scripts/check-desktop-ui.py` after `scripts/check-build.sh`. It requires KWin, Spectacle, D-Bus and Python Pillow; it creates two virtual outputs and captures only synthetic fixtures. Reports and actual composited screenshots are saved in `build/desktop-ui-checks/`.

## Configuration and maintenance

Ranslator quits cleanly on SIGTERM, SIGINT and SIGHUP (logout, `kill`, Ctrl+C, a closed terminal), like **Quit** in the tray menu. At startup, when no other Ranslator of yours is running, it removes `ranslator-snapshot-*` screenshot folders that a killed or crashed Ranslator left in the temporary directory: only your own folders with that exact name that are empty, or that contain only your regular files and have not changed for a day.

Settings live in `$XDG_CONFIG_HOME/ranslator/config.json` (normally `~/.config/ranslator/config.json`), or Flatpak's private config directory. `RANSLATOR_CONFIG` overrides the path. Settings are atomically replaced with mode 0600. `RANSLATOR_API_KEY` overrides the saved key by default; the variable name is configurable. Translated text is written to disk in two places only: the translation history (**Settings → History**) and the words you saved yourself (`$XDG_DATA_HOME/ranslator/vocabulary.sqlite`, see [Keeping words](#keeping-words)). There is no translation cache. The sounds of single words are kept in `$XDG_CACHE_HOME/ranslator/speech`, so that a word is made only once; the file names do not show the word, the oldest files go first when the folder is full, and you can delete it at any time. Sounds of longer texts are not kept. Screenshots use a private temporary directory and are removed after loading the selection view or on normal exit. An area chosen in **Search screen area** is saved there only until it has been uploaded or its text read, and dictation recordings only until they are transcribed. The Search area results panel keeps cookies, cache and history in `$XDG_DATA_HOME/ranslator/web` and `$XDG_CACHE_HOME/ranslator/web`; **Settings → Modes → Clear search data** deletes them. Saved image searches and their pictures live with the translation history in `$XDG_DATA_HOME/ranslator/searches.jsonl` and `searches/`, and clearing history deletes them; **Settings → History** limits their age, number and disk space.

`provider_profiles` stores saved engine drafts under provider IDs (`ollama`, `compatible`, etc.) or `cli/<runtime>`. The top-level fields remain authoritative for translation and preserve compatibility with existing configurations. Old settings acquire profiles on their next save. Provider API keys and manual proxy passwords are stored in your system keyring (Freedesktop Secret Service on Linux, Keychain on macOS, Credential Manager on Windows) when available and are never echoed back to the UI, logs, or `--doctor`. When no keyring is available, Ranslator asks for explicit confirmation before saving an unencrypted secret to `config.json` (mode 0600); environment variables remain supported at any time. Two keys are not in the keyring, because they are needed while nobody is there to unlock it: the connection to your vocabulary server (`vocabulary-key`) and the key of a speech server (`speech-key`). Each has a file of its own beside `config.json`, mode 0600, and is never copied into the settings file.

**Network & Proxy (`Settings → Network`):** choose **Follow system** (reads `ALL_PROXY`/`HTTPS_PROXY`/`HTTP_PROXY`/`NO_PROXY`, KDE `kioslaverc`, GNOME `gsettings`, and the Flatpak proxy portal), **No proxy**, or **Manual proxy** (`http://`, `https://`, `socks5://`, `socks4://`). Manual `socks5://` resolves domain names through the proxy (`socks5h`) to prevent local DNS leaks. `localhost`, `127.0.0.1`, `::1`, and configured bypass entries always connect directly so local Ollama keeps working. Proxy changes apply immediately on Save without restarting, and **Test connection** checks your active translation engine, GitHub OCR pack downloads, and visual search without sending user text.

**Update notifications (`Settings → Startup → Updates`):** by default, Ranslator quietly checks GitHub Releases at most once every 24 hours (cached with `ETag` in `$XDG_STATE_HOME/ranslator/updates.json`, routed through your proxy settings, sending no personal data). Turn off **Check for updates automatically** to make zero update requests, or click **Check now** to check on demand. `ranslator --update-preview` opens the update window for the latest release at any time, also when you already have it, to see how it looks; Skip there changes nothing, and offline it shows sample notes.

[`config.example.json`](../config.example.json) contains the default settings without credentials. Prefer Settings for normal setup; for a separate profile, copy the example outside the repository and launch with `RANSLATOR_CONFIG=/path/to/profile.json`. No fields are required for automatic mode. Other providers require the fields listed in the provider table above; keep real keys out of the example and Git.

Rust modules in `src/` own configuration, routing, provider requests, subprocess limits, OCR parsing and state machines. `src/platform/linux.rs` owns Wayland selection and KWin modifier protocols. `native/` contains Qt widgets, the screenshot/global-shortcut portal bridge, and KDE registration. UTF-8 JSON messages cross a narrow C ABI; Rust runs blocking work away from the GUI thread. A new translation cancels the previous one and starts at once on its own worker, without waiting for it (at most three workers per provider, counting replaced requests that have not returned yet); OCR has a single-worker queue that also cancels stale work. Selected-area OCR takes priority over pending full-screen recognition. CLI cancellation terminates its process group. HTTP cancellation suppresses stale results immediately; a streamed Ollama request disconnects, so Ollama stops generating, while other in-flight requests finish in the background until their timeout without holding up new ones. All HTTP providers share one connection pool. Settings changes and startup look for a local model in the background, so shortcuts are never held up by a slow Ollama.

Add providers in `src/provider.rs` and `src/provider/` (see the [provider design notes](design/providers.md)), platform adapters under `src/platform/`, and behavioural tests in `tests/`. Keep desktop capability checks separate from translation logic. `AGENTS.md` is preserved as originally supplied.

## Upstream references and licenses

- [KDE window effects](https://api.kde.org/kwindoweffects.html)
- [Inter font](https://github.com/rsms/inter)
- [KDE KGlobalAccel](https://api.kde.org/kglobalaccel.html)
- [XDG screenshot portal](https://flatpak.github.io/xdg-desktop-portal/docs/doc-org.freedesktop.portal.Screenshot.html)
- [Codex non-interactive mode](https://developers.openai.com/codex/noninteractive)
- [Claude Code headless mode](https://code.claude.com/docs/en/headless)
- [OpenCode CLI](https://opencode.ai/docs/cli/)
- [Antigravity headless mode](https://www.antigravity.google/docs/cli/headless/)
- [Ollama chat API](https://docs.ollama.com/api/chat)
- [MyMemory API](https://mymemory.translated.net/doc/spec.php)
- [DeepL API](https://developers.deepl.com/docs/api-reference/translate)
- [Lingva Translate](https://github.com/thedaviddelta/lingva-translate)
- [Tesseract fast models](https://github.com/tesseract-ocr/tessdata_fast)
- [espeak-ng](https://github.com/espeak-ng/espeak-ng)
- [Piper](https://github.com/OHF-Voice/piper1-gpl) and [its voices](https://huggingface.co/rhasspy/piper-voices)
- [OpenAI speech API](https://platform.openai.com/docs/api-reference/audio/createSpeech), the interface of speech servers
- [macOS liquid-glass-rs](https://github.com/Stapxs/liquid-glass-rs)

Application code: GPL-3.0-only. Embedded Inter: SIL Open Font License 1.1 (`assets/fonts/OFL.txt`). Bundled English OCR data: Apache-2.0 (license included). KDE's vendored key-state protocol retains its LGPL-2.1-or-later notice. SQLite (public domain) is compiled in through `rusqlite` (MIT); `unicode-normalization` carries the Unicode licence for its tables, and the notices of all Rust crates are collected into the bundles by `scripts/collect-licenses.py`. espeak-ng and Piper (GPL-3.0-or-later) are not included: Ranslator starts the ones of your system. Each Piper voice has a licence of its own, named in its `MODEL_CARD`. Qt/KDE and other dynamically bundled libraries retain their upstream licenses. Release preparation and store publication requirements are documented in [RELEASING.md](RELEASING.md).
