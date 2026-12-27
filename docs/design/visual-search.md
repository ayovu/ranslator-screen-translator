# Visual search ("Search screen area")

Circle to Search for the Linux desktop: press the `visual_search` shortcut
(default Ctrl+Alt+F), use the tray entry or run `ranslator --visual-search`, then
drag or circle part of the frozen screen. The selected area can be searched as an
image or as recognized text, translated in place, copied or saved. Builds with Qt WebEngine
show image search results in a panel inside the overlay (see
[Results in the overlay](#results-in-the-overlay)); the browser flows below are what
every other build, and the panel's **Open in browser**, use.

## How an image reaches each engine

A desktop app cannot hand a file to a web page. Either the engine accepts a
direct upload that answers with a results URL *any* browser can open (Bing,
Yandex), or the browser has to upload the image itself: the overlay copies the
selected area and opens the engine's own upload page, where the user pastes it
with Ctrl+V (Google Lens, TinEye). Research was checked on 2026-12-05 from a
German IP. Every request used a generated PNG (a red circle and "Hello Lens", or
the words "Eiffel Tower"), never a screenshot.

| Engine | Request | Response | Result |
| --- | --- | --- | --- |
| Google Lens, from the app | `POST https://lens.google.com/upload?ep=ccm&s=&st=<ms>`, multipart `encoded_image` | `302` to `https://www.google.com/search?vsrid=…&gsessionid=…` | **Broken in practice** (shipped in 0.2 and reported by a user): the `vsrid` session belongs to the client that uploaded, so the user's browser shows "this visual search has expired". The earlier check only looked at the redirect. |
| Google Lens, form posted from a local page | `POST https://lens.google.com/v3/upload` from a `file://` page, `<input type=file name=encoded_image>` filled through `DataTransfer` | `302` to `consent.google.com/m?continue=https://lens.google.com/v3/upload…` | Rejected: a cross-site POST does not carry Google's consent cookie (`SOCS` is `SameSite=Lax`), so EU browsers stop at the consent page even after consenting, and its "continue" link is a GET without the image. Verified in headless Chromium after declining cookies ("Reject all"). |
| Google Lens, pasted | `https://www.google.com/?olud` (Lens upload box), Ctrl+V | The page uploads the image itself and goes to `https://www.google.com/search?vsrid=…&udm=26&lns_mode=un` | **Used.** The session is the browser's own. Verified in headless Chromium with a synthetic paste event; Google then showed its "unusual traffic" check to the headless browser, so the results page itself was not rendered there (no attempt was made to get past it). |
| Bing Visual Search | `POST https://www.bing.com/images/search?view=detailv2&iss=sbiupload&FORM=SBIHMP`, multipart text field `imageBin` = base64 | `302` to relative `/images/search?view=detailV2&insightsToken=bcid_…` | Works. Headless Chromium showed the results ("Flag Of Japan", 175,000 results). The stored image is at `/images/blob?bcid=…`. |
| Bing `kblob` | `POST /images/kblob`, `knowledgeRequest` + `imageBase64` | JSON `redirectUrl` to a text query | Not used: it returns a guessed text search, not visual matches. |
| Yandex Images | `POST https://yandex.com/images/search?rpt=imageview&format=json&request={"blocks":[{"block":"b-page_type_search-by-image__link"}]}`, multipart `upfile` | JSON `blocks[0].params.cbirId` (older answers: `params.url`) | Works. The results page is `/images/search?rpt=imageview&cbir_id=<id>`. Headless Chromium showed similar images and sites. |
| TinEye | `POST https://tineye.com/search`, multipart `image` | `403` Cloudflare challenge | Not possible without a browser. Headless Chromium got the Cloudflare "Just a moment…" check on the home page itself (testing stopped there), so a form posted from a local page would not get through either. In a normal browser the user passes the check, then pastes the image (Ctrl+V). |
| SauceNAO | `POST https://saucenao.com/search.php`, multipart `file` | HTML results in the POST response | Not offered: there is no results URL to open. |

Results URLs from the app's own Bing and Yandex uploads open in a different
browser; that is what makes the direct upload usable. The repository's ignored
live test reproduces both uploads:
`RANSLATOR_LIVE_IMAGE=<synthetic.png> cargo test --test visual_search -- --ignored`.

Uploads use a desktop-browser `User-Agent`, because the upload endpoints are
built for browsers. Google answered `curl`'s default user agent the same way;
the browser user agent avoids differences between engines. Redirects are not
followed: the app needs only the `Location` header, and following it would load
the results page with the app's own cookies. The result is opened only if it is
on the engine's own domain (`*.bing.com`, `*.yandex.com`). Consent pages are
reported as errors. The app never uploads to Google Lens or TinEye
(`PASTE_ENGINES` in `src/modes/visual_search.rs`).

## Results in the overlay

A web view inside Ranslator is the client that uploads, so Google Lens and TinEye
results do not need the paste step: their session belongs to Ranslator. As on
Android, **Search image** keeps the overlay open: the frozen screen, the selection
and the action bar stay, and a results panel in the overlay's glass material opens
beside the selection (`SearchPanel::Panel`, `native/search_panel.cpp`).

- **Placement** (`SearchPanel::placement()`). On a wide overlay (at least 1100 px,
  at least as wide as tall, and wide enough for the selection's toolbar at its most
  compact beside a panel of 30 %) it is a side panel, 40 % of the width (400–680 px),
  12 px from the edge. It sits on the right unless the selection's centre is in the
  right half. On a narrower overlay it is a bottom sheet, 60 % of the height. The side
  is chosen when the panel opens. The selection's toolbar moves into the part the panel
  leaves free (`Panel::freeArea()`, for every edge and for the collapsed tab); the panel
  never covers it. Where the default size
  would (a side panel at 1280 px, a sheet on a very short screen), the panel opens
  smaller. On a screen narrower than the compact toolbar (Russian at 800 px), **Search
  text** and **Translate** show only their icons.
- **Resizing.** The handle (the sheet's top edge, the side panel's inner edge, with a
  resize cursor) changes the height to 30–90 % of the overlay, or the width to
  30–70 %, always leaving room for the toolbar at its most compact; the outer edge
  stays. A double-click switches between the default and the
  largest size. The size is kept as a share of the overlay for the rest of the
  session (`SearchPanel::sheetShare`, `sideShare`), not in the config.
- **Docking** (`SearchPanel::Dock`, `dock`). The user can put the panel on the left, the
  right or the bottom: by dragging the header's empty part (the panel follows the
  pointer, a dashed outline shows the edge it will snap to, `dropDock()`: the bottom
  for the lower third's middle half, otherwise the nearer side), or with **Move**, which
  goes round right → left → bottom, skipping edges that do not fit (`nextDock()`: a
  side panel needs 700 px and room for the compact toolbar beside it; the button hides
  when only the sheet fits). The chosen edge stays for the session (not in the config).
  With no choice, the default above applies.
- **Collapse.** The header's collapse button shrinks the panel to a tab at its edge
  (`tabRect()`, 56 × 148 px, centred on its edge) with the current thumbnail and the
  number of results; the frozen screen under the panel can then be selected. The tab,
  or a new search, opens the panel again. Drawing a selection that reaches under the
  open panel collapses it while the stroke lasts (`Panel::makeRoom()`); the new result
  opens it again, away from the new area unless the user chose the edge. A stroke that
  selects nothing gives the room back (`restoreRoom()`).
- **Header.** An engine switcher that searches the current result again, **Back**
  (`Alt+Left`), **Forward** (`Alt+Right`, shown only when there is a page to go forward
  to), **Reload**, **Open in browser**, **Move**, **Collapse** and **Close**.
- **Several results.** Every search becomes a chip with a thumbnail of its whole area
  (fitted on a quiet backdrop, never cropped, as in History → Searches),
  including a new area selected while the panel is open (it is searched at once).
  Choosing a chip shows its page and highlights its area on the frozen screen; choosing
  the current chip again returns to its first results page. A dot on the chip marks a
  search that is loading, waiting for the user, or failed. Pages are kept: at most
  `livePages` (4) stay loaded; choosing an older result loads its results URL again
  (Bing, Yandex) or searches its picture again (Google Lens, TinEye). The row keeps
  every result of the session up to `maxResults` (50); past that the oldest goes, and a
  note under the row says so. The row scrolls sideways with the wheel and the touchpad;
  small arrows at its ends show only while it overflows, and the current chip is
  always scrolled into view. A hovered chip shows a close mark (Delete does the same
  from the keyboard); the next newer result shows then, and the panel closes with the
  last one.
- **Esc** closes an open menu, then the panel (the selection stays), then the overlay.
- **Going to the browser keeps the session.** A link or **Open in browser** opens the
  browser first, while the overlay still has the focus, then the overlay steps aside: it
  hides when the browser takes the focus, or after 600 ms. Its results stay until a new
  Search area starts (`VisualSearch::resumable()`): the Search area shortcut, or **Back
  to search results** in the tray menu, shows them again as they were (`resume()`).
  Another capture mode does not close them. The first time in a run, a notification
  says how to come back.

  Before this, the overlay closed *before* the browser was asked to open. On Wayland,
  `QDesktopServices::openUrl()` asks for an xdg-activation token for the focused window;
  with the overlay gone there was none, so `xdg-open` ran without
  `XDG_ACTIVATION_TOKEN` and a browser that was already running opened the tab behind
  other windows (it looked as if nothing happened), and the results were lost. Checked
  in a nested KWin 6.8 with Chromium as the `xdg-open` handler: the token is now
  `kwin-<n>` and Chromium comes to the front. A browser menu that just closed leaves no
  window focused for a moment, so its actions wait for the overlay to have the focus
  again (300 ms at most).

The page renders inside the translucent full-screen overlay without problems (checked
on KWin Wayland with Qt 6.12). The panel draws an opaque card behind the page. A hidden
`QRhiWidget` in the overlay makes Qt create the overlay's native window with a
render-to-texture surface from the start, so adding the web view after the overlay is
shown does not re-create that window (which would flicker and lose its placement).

| Engine | In the panel | Checked 2026-12-05 (nested KWin, German IP, synthetic flags) |
| --- | --- | --- |
| Google Lens | The page itself posts `encoded_image` to `https://lens.google.com/upload?ep=ccm&s=&st=<ms>`, as Lens's own form does. A profile that has never seen Google opens `https://www.google.com/` first, so its cookie dialog comes up before anything is sent. | Fresh profile: the cookie dialog; after "Reject all" (by hand, throwaway profile) Google showed the results. The panel's flow (results, link to the browser, robot check, timeout, server and network errors) was checked against a local fake Google server. |
| Bing | The page itself posts `imageBin` (the image in base64) to `https://www.bing.com/images/search?view=detailv2&iss=sbiupload&FORM=SBIHMP`, as Bing's upload button does (`SearchPanel::bingUpload()`), and keeps the `insightsToken` results link it is redirected to. | 2026-12-05: the Japanese and French flags as two results. 2026-12-06: with the Rust upload, only the first search of a fresh profile showed results; later results links sent the panel's profile to the start page, also on Retry and with a desktop user agent, while a profile's own POST showed "Flag of France" twice in a row. A profile that had been sent to the start page several times got it for its own POST too (hence the fallback below); a new profile could still open an earlier results link, so a browser may too. |
| Yandex | Rust upload; the panel loads the results URL. | "Флаг Франции" with flag.ru. It shows once the page is mostly loaded, long before Yandex's pictures finish. |
| TinEye | The panel opens `https://tineye.com/`; once its upload box (`input[type=file]`) is there, the image goes into it through `DataTransfer` and a `change` event, as if chosen in a file dialog. | Cloudflare's check came up and was left alone. The fill step is covered by the automated tests only. |

### States and timeouts

Each result moves through stages: the upload by the Rust core (Yandex), Google's first
page, the Lens or Bing POST, TinEye's upload box and the results page. Every stage has a timeout of 20 s
(`SearchPanel::stageTimeout`), so the panel always ends in a page or in one of these
states. Every state but the page offers **Retry** (the same picture, the same engine)
and **Try another engine** (the same picture there; the bar's engine follows).

| State | When |
| --- | --- |
| Loading | A spinner that names the engine and the stage ("Uploading the selected area…", "Waiting for Bing…"). |
| Consent | The engine's cookie dialog is on the page. The panel shows the page with a hint above it; no timeout runs. |
| Check | A robot check (Google `/sorry`, Yandex `showcaptcha`, Cloudflare, reCAPTCHA). As for Consent. |
| Network error | No page arrived (`loadFinished(false)`), a stage timed out, or the Rust core reported `kind: network`. |
| Unavailable | The engine answered with a server error (HTTP 5xx), without results, without its upload box, or with `kind: unavailable`; its start page came twice instead of results; or the page's renderer stopped. This state also offers **Open in browser**. |
| Showing | The results page. It shows once a results page is 60 % loaded, or at the timeout when a results page is at least 30 % loaded. |

The probe that finds a consent dialog or a robot check runs after each load and every
700 ms while one is up. Answering it often closes a dialog without a new page; the
search then continues: Google's upload is sent then, and sent again once if a consent
page or check came between the upload and the results.

Why the 0.2 results window loaded endlessly: no WebEngine stage had a timeout; a page
that failed to load (`loadFinished(false)`) was ignored; TinEye's poll for its upload
box stopped silently and left "Searching…"; and the Rust core cancelled the previous
request on any new one, so an OCR or overlay request killed the window's upload, which
only a 45 s guard (longer than Rust's own 30 s) ended.

### Rules for the page

- **Consent and robot checks are the user's.** A probe script reads the page (Google's
  cookie dialog buttons `#W0wltc`/`#L2AGLb`, consent forms and frames, `consent.*` hosts,
  Google `/sorry`, Yandex `showcaptcha`, Cloudflare and reCAPTCHA markers) and the panel
  names what is waiting. Nothing is clicked, solved or bypassed.
- **Links.** Main-frame navigations stay only on the engine's own site: `google.<tld>`,
  `www.google.<tld>`, `lens.google.com`, `consent.google.<tld>` (not `accounts.google.com`);
  `*.bing.com`; `yandex.<tld>` and its subdomains, `ya.ru`; `tineye.com`. Everything else,
  `target=_blank`, `window.open()`, Google's `/url?q=` (its target) and `/goto`, Bing's
  `/ck/` and Yandex's `/clck/` click trackers open in the default browser
  (`Desktop::openUrl`), and the overlay steps aside with its results. Frames inside the
  page stay. `data:`, `file:`, `javascript:` and other schemes are refused. Downloads are cancelled and their
  `http(s)` URL goes to the browser. `SearchPanel::navigation()` and `newWindow()` are pure
  functions with unit tests.
- **Back** never leaves the results. History starts again with each search, so it never
  reaches another engine's page, and each result remembers the history index of its
  first results page (`home`): Back is disabled there, and steps over consent, robot
  check and other sites' pages and Google's upload (`passable()`); Forward does the same
  the other way. If the page itself goes back past that index (a mouse's Back button,
  `history.back()`), the panel returns to it.
- **Start page instead of results** (`SearchPanel::startPage()`): Bing's Images start
  page (`/images` without `q`), and Yandex's upload page (an `/images…` page that names no
  `cbir_id`, `url` or `text`, where a results link Yandex no longer knows leads). Bing
  sends a results link there when the session that opens it is not the one that
  uploaded the image, or when it doubts that a person is searching. After the upload,
  while a results link loads, and on results shown early that turn into it before the
  user went anywhere, the panel searches the image once more (Bing: the page posts it
  again; Yandex: a new Rust upload), then names the result unavailable and offers
  **Open in browser**. Retry starts over with one more try. Yandex's `sso.` and
  `passport.` pages, which it passes through on the way, are not taken for results.
- **Open in browser**: Bing and Yandex results open as their results URL (Bing's
  `insightsToken` link from the panel's own upload, Yandex's from the Rust upload; the
  desktop visual search), or as the page the user went on to in the panel; the panel's
  own first page is the phone layout (Bing's is a plain text search for the guessed
  name). When the engine showed its start page instead, there is no link to open: the
  button copies the image and opens the engine's page to paste it, as for Google Lens. Google Lens and TinEye
  results cannot move to another client, so the button copies the image and opens the
  engine's paste page, as the browser flow does (its tooltip says so). When two results
  or more can move, the button is a menu: **Open this result** and **Open all results
  (N)**, each in a tab of its own, oldest first. If no browser opens, the links are
  copied and the results stay.

The profile is persistent and Ranslator's own: cookies (a consent choice), cache and
history live in `$XDG_DATA_HOME/ranslator/web` and `$XDG_CACHE_HOME/ranslator/web`,
apart from any browser. Its user agent is Chrome on an Android phone (Qt WebEngine's
Chrome version, `SearchPanel::phoneUserAgent()`), with matching client hints and the touch
events API. The panel is about as wide as a phone held sideways, and the desktop layouts of
Bing (at least 1164 CSS px) and Yandex scroll sideways in it; their phone layouts fit, as in
Circle to Search. A zoom factor would have to shrink Bing's text to about half. Its
Accept-Language follows the interface language, and pages get no camera, location, notifications, plugins, PDF viewer or full
screen. Settings → Modes → **Clear search data** deletes cookies, cache and visited links
(or the two folders when no panel has been used since Ranslator started).

Nothing of WebEngine runs before the first search: the profile and views are created
then, and the views go with the overlay (the profile stays until quit). On Linux the
WebEngine libraries are not even loaded before: the web view (`search_view.cpp`) is a
module of its own, embedded in the executable and loaded from memory with the first view
(`search_view_loader.cpp`, `search_view.hpp`), so Ranslator itself does not link Qt WebEngine
(about 23 ms faster to start and 41 MB less resident memory until the first search, measured
in the nested KWin harness; the first search takes about 12 ms longer). A module that cannot
load (WebEngine removed since the build) leaves the panel unavailable: that search says to
open it in the browser, and later searches go there. Startup only sets
`Qt::AA_ShareOpenGLContexts`, which WebEngine needs before the application object exists
(`Placement::prepareApplication()`). A panel nobody has seen for a minute (closed, or its
overlay stepped aside for the browser) keeps only the current result's page, each page being
a renderer process; the others load again when chosen (`SearchPanel::idleRelease`). On quit
every panel's pages and then the profile are deleted while the engine still runs
(`SearchPanel::releaseViews()`), so cookies reach the disk and its threads stop before the
process exits.

Builds: CMake option `RANSLATOR_WEBENGINE` (default on for source builds, used when
`Qt6::WebEngineWidgets` is found); `RANSLATOR_WEBENGINE=0` turns it off for `cargo build`.
The portable bundles (AppImage, the portable archive and the Flatpak made from them) include
it, compiled for glibc 2.35 in `packaging/portable`; macOS bundles leave it out. Without a
results view the panel says so and offers Open in browser. Chromium stops the whole process
when it cannot sandbox web pages (no unprivileged user namespaces, as for an AppImage on Ubuntu
23.10 and later), so `search_view_loader.cpp` runs Chromium's own check first and does not load
the module then; the panel says why. `QTWEBENGINE_DISABLE_SANDBOX=1` skips the check.

## Search history

While "Keep translation history" is on, a search is saved in History under
**Searches** when its results show in the panel, or when the browser flow opens its
page (`SearchPanel::remember()`). The native side writes a copy of the area, at most
512 px on its longer side, to Ranslator's temporary directory and sends
`history_search`. The Rust core moves it to `$XDG_DATA_HOME/ranslator/searches/<id>.png`
(owner-only) and appends `{id, time, engine, url, session}` to `searches.jsonl` beside
`history.jsonl`. The URL is kept only for Bing and Yandex, whose results open in another
session; Google Lens and TinEye searches keep the picture and are searched again. At
most 200 searches are kept; older ones go with their pictures. Clearing history
(History → **Clear all**, Settings → History) deletes both histories and every picture;
deleting a search deletes its picture.

`session` is the id of the overlay's results (a UUID made per Search area; absent in
searches saved before). Opening a saved search in History captures the screen and opens
Search area with the panel: the other searches of its session come back as chips (oldest
first, `session_items` from History), the chosen one current; its results URL loads
(Bing, Yandex), or its picture is searched again. The others load when chosen. Without
WebEngine, or with the panel off, it opens the results URL in the browser, or copies the
picture and opens the engine's paste page.

## Fallbacks

- **Paste.** For Google Lens and TinEye, or when a Bing or Yandex upload fails,
  the overlay copies the selected area to the clipboard and opens the engine's
  page:
  `https://www.google.com/?olud` (Lens upload box), `https://www.bing.com/images`,
  `https://yandex.com/images/` or `https://tineye.com/`. The user then pastes with
  Ctrl+V; a notification says so. On Wayland the clipboard stays available
  while Ranslator runs; it keeps running in the tray. TinEye may first show a
  Cloudflare check in the browser; the image stays on the clipboard meanwhile.
- **Search text.** This uses the existing OCR settings (Tesseract, or Apple Vision on
  macOS) to read the selected area. It then opens
  `https://www.google.com/search?q=`, `https://www.bing.com/search?q=`,
  `https://duckduckgo.com/?q=`, `https://yandex.com/search/?text=` or a custom
  `http(s)` template that contains `{query}`. Whitespace is collapsed, and the
  query is cut at a word boundary after 400 bytes.
- **Results link.** If no browser can be opened, the results link is copied
  instead.

## Privacy

Nothing leaves the computer until the user has selected an area and chosen a
search. The one exception is the opt-in setting "After selecting → Search the
image". With it, the first selection is searched immediately. In the results panel
the engine's page also loads its own scripts and sets its cookies in Ranslator's own
profile, as in a browser; the selected area is the only image sent. While "Keep
translation history" is on, History keeps a copy of each searched area of at most
512 px (see [Search history](#search-history)); with history off nothing is kept.

The selection is scaled down to at most 2048 px on its longer side and written
as a PNG to Ranslator's temporary directory. The Rust worker deletes it as
soon as it has read it for the upload or for text recognition (for Google Lens
and TinEye at once, unread), also after an error or a cancel, and the directory
itself is removed on quit. Only that PNG goes to the chosen engine. For Google
Lens and TinEye the app sends nothing: the image goes to the clipboard, and the
browser uploads it when the user pastes it. Settings → Modes names the engine that
receives the image, and the tooltip on Search image names it too. Search text
sends only the recognized text to the chosen text search engine.

## Interaction

- The overlay shows a frozen, dimmed copy of the monitor where the shortcut was
  used. Like Snapshot, it uses `Capture::showOnScreen` so the Wayland surface is
  bound to that output.
- Dragging selects a rectangle. A stroke much longer than its span (a scribble
  or circle) selects the bounding box of the stroke, plus 10 px.
- After selecting:
  - An animated gradient ring and an outer glow surround the area. Reduced
    motion keeps the ring static.
  - Corner brackets and side handles resize the area, and dragging inside
    moves it.
  - The floating action bar can be dragged by its grip or background. It starts with
    the capture-mode switcher (see
    [One selection across the capture modes](#one-selection-across-the-capture-modes)) and
    offers **Search image** with an engine dropdown, **Search text**, **Translate** (see
    [Translate in place](#translate-in-place)), **Copy image**, **Save…** and **Close**.
  - The engine chosen in the dropdown is Settings → Modes → Image search, one
    saved value: it is saved at once (`ui_state`), used by the next overlay and
    after a restart, and an open Settings dialog shows it unless its own choice
    was changed there.
- Keys and mouse:
  - Enter runs the default action: search, or translate in place when "After
    selecting" is set to translate.
  - Ctrl+C copies the area; Ctrl+S saves it.
  - Esc closes an open menu, then the results panel, then the card of a QR code, then the
    translation, then the overlay. A right click cancels. Closing the overlay also cancels its requests in
    flight.
- QR codes in the area are found on this computer and shown in a card beside it; **Scan QR
  codes** and the … menu scan the whole screen. See [QR codes](qr-scan.md).
- After an upload error, the bar shows the error and a **Paste on <engine>**
  button.

## Translate in place

**Translate** translates the selected area on the frozen screen, like Translate screen but
only inside the selection. It is Translate screen's rendering
(`ScreenTranslate::AreaTranslation`, `native/screen_translate.hpp`): the overlay writes the
area (enlarged twice on 1x screens) and its light-text pass, and sends
`screen_translate_request` with a session of its own; the blocks come back in pixels of that
area and are painted over it (rebuilt background, sampled glyph colour, fitted size). The
overlay, the selection and the action bar stay. A small result bar, on the side of the
selection away from the toolbar, shows the progress ("Translating 1 of 3…", then "3 of 3
translated · EN → RU", or the error) and offers:

- **Copy**: the translation, block after block in reading order.
- **Open in translator**: the recognized text and its translation in the translator, as a
  finished translation (`Modes::Host::showTranslation`, no new request); the overlay
  closes. This is what Translate did before it translated in place.
- **×** (or Esc): the original again; the selection stays.

Moving or resizing the selection, or selecting another area, drops the translation and
cancels it while it runs. The target language is Translate screen's
(`modes.screen_translate.target`, "auto" by default). "After selecting → Translate the
text" translates the first selection in place.

## One selection across the capture modes

Snapshot, Translate screen and Search area are one frozen screen with one selection. The
mode switcher on each toolbar changes what happens to the selection; it never takes a new
screenshot and never drops the selection. The next mode opens over the same image
(`Modes::captured(id, image, screen, selection)`, the selection in image pixels):

| From → to | With a selection | Without one |
| --- | --- | --- |
| Search area → Translate screen | Only the area is read and translated, the rest of the screen dimmed; **Whole screen** on its toolbar extends it to the whole screen | The whole screen, as from its shortcut |
| Search area → Snapshot | Snapshot over the same image (`Modes::Host::snapshot`); the area becomes its first card at once (read and translated as a region selected with Shift) | Snapshot over the same image |
| Snapshot → Search area, Translate screen | The chosen words (or the active card's words), with 8 px around them; a card that came from another mode keeps that area exactly, so switching back and forth never moves or grows it | No selection |
| Translate screen → Search area, Snapshot | The translated area, or the block clicked last | No selection |

The switcher's tooltips say what each mode does with or without a selection
(`Modes::captureTip`), for example "Translate this area in place; Whole screen extends it"
or "Translate the whole screen in place".

Why: in 0.2 the Search area toolbar offered **Translate** (which opened the translator
window), **Translate screen** (which dropped the selection and translated the whole screen)
and **Snapshot** (which took a new screenshot and dropped the selection). Users read them as
three overlapping, inconsistent ways to do one thing.

## Protocol

| Direction | Message | Fields |
| --- | --- | --- |
| native → Rust | `visual_search_upload` | `id`, `path`, `engine` (the results panel's ids are strings, `results-<n>`; the overlay's are numbers) |
| native → Rust | `visual_search_ocr` | `id`, `path`, `purpose` (`search`; `translate` is still answered, but the overlay now translates in place with `screen_translate_request`, see [Translate in place](#translate-in-place)) |
| native → Rust | `visual_search_qr` | `id`, `path`; answered with `visual_search_qr_codes` (see [QR codes](qr-scan.md#protocol)) |
| native → Rust | `visual_search_cancel` | `id` (without one: every request) |
| native → Rust | `ui_state` | `modes`: `{"visual_search": {"engine": …}}`, the engine chosen on the bar (saved as the Image search setting) |
| Rust → native | `visual_search_url` | `id`, `engine`, `url`, `paste` (true for Google Lens and TinEye: copy the image, open `url`, the user pastes) |
| Rust → native | `visual_search_text` | `id`, `text`, `url` (text search), `purpose` |
| Rust → native | `visual_search_error` | `id`, `text`; for uploads also `engine`, `fallback_url` and `kind` (`network`: not reached in time; `unavailable`: answered without results) |
| native → Rust | `history_search` | `path` (a PNG in the temporary directory, moved into History), `engine`, `url` (Bing and Yandex only), `session` (the panel's session id; kept when it is a valid id) |
| native → Rust | `history_list` / `history_delete` | with `kind: "searches"`: the saved image searches; replies `history_items` `{kind, items: [{id, time, engine, url, session, image}]}` |

Uploads run on a worker thread with a 20 s timeout. OCR uses the configured
timeout and can be cancelled. Requests are independent, so the panel can upload for
several results at once; a request reusing the id of one in flight replaces it, and
late or stale replies are dropped on both sides.

## Options (`modes.visual_search`)

| Key | Values | Default |
| --- | --- | --- |
| `enabled` | bool | `true` |
| `engine` | `google`, `bing`, `yandex`, `tineye` | `google` |
| `text_engine` | `google`, `bing`, `duckduckgo`, `yandex`, `custom` | `google` |
| `custom_text_url` | `http(s)` URL with `{query}`; required for `custom` | empty |
| `action_after_select` | `ask`, `search`, `translate` | `ask` |
| `results_in_app` | bool: "Show results in Ranslator" (builds with WebEngine) | `true` |
| `results_size` | `[width, height]` of the 0.2 results window; still read, no longer used | `[560, 820]` |

## Limitations

- These upload endpoints are undocumented, and the engines can change them. A
  change shows up as "did not return a results page", which offers the paste
  fallback.
- Without the results panel, Google Lens and TinEye always need the paste step
  (Ctrl+V on the opened page). Uploading from a generated local page was tried for
  Google and fails in the EU; see the table above.
- In the panel, TinEye's Cloudflare check must be passed by hand before its upload
  box appears, and engines may show their own cookie banners over the results.
- The panel lives in the overlay: a search history entry reopens it over a fresh
  capture of the screen, not over the screen the search was made on.
- Search covers only the monitor where the shortcut was used, as Snapshot does.
