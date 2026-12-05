# Visual search ("Search screen area")

Circle to Search for the Linux desktop: press the `visual_search` shortcut
(default Ctrl+Alt+F), use the tray entry or run `ranslator --visual-search`, then
drag or circle part of the frozen screen. The selected area can be searched as an
image or as recognized text, translated, copied or saved. Builds with Qt WebEngine
show image search results in a Ranslator window (see
[Results in a Ranslator window](#results-in-a-ranslator-window)); the browser flows
below are what every other build, and that window's **Open in browser**, use.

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

## Results in a Ranslator window

A web view inside Ranslator is the client that uploads, so Google Lens and TinEye
results no longer need the paste step: their session belongs to the window. Search
image then closes the overlay and opens an ordinary, opaque window ("Results from
<engine>") beside the selection, where the platform lets applications place windows
(on Wayland the compositor places it). Its header shows the searched area, an engine
switcher that searches the same image again, **Back** (`Alt+Left`), **Reload**,
**Open in browser** and **Close** (`Esc`). The window remembers its size
(560 × 820 by default).

| Engine | In the window | Checked 2026-12-05 (nested KWin, German IP, synthetic Japanese flag) |
| --- | --- | --- |
| Google Lens | The page itself posts `encoded_image` to `https://lens.google.com/upload?ep=ccm&s=&st=<ms>`, as Lens's own form does. A profile that has never seen Google opens `https://www.google.com/` first, so its cookie dialog comes up before anything is sent. | Fresh profile: google.com showed the cookie dialog; the window waited and said so. After "Reject all" (clicked by hand in the throwaway profile) the window posted the image and Google showed the results ("Übersicht mit KI": the flag of Japan, Wikimedia and Wikipedia matches). Later searches posted at once. |
| Bing | Rust upload as before; the window loads the results URL. | "Flag Of Japan", 13,200 results. Bing's cookie banner was left alone. |
| Yandex | Rust upload as before; the window loads the results URL. | "Флаг Японии" with ru.wikipedia.org. Yandex's cookie banner was left alone. |
| TinEye | The window opens `https://tineye.com/`; once its upload box (`input[type=file]`) is there, the image goes into it through `DataTransfer` and a `change` event, as if chosen in a file dialog. | Cloudflare's "Verify you are human" check came up; it was left alone, as the window's header asked the user to complete it. The fill step is covered by the automated tests only. |

Rules for the page:

- **Consent and robot checks are the user's.** A probe script reads the page (Google's
  cookie dialog buttons `#W0wltc`/`#L2AGLb`, consent forms and frames, `consent.*` hosts,
  Google `/sorry`, Yandex `showcaptcha`, Cloudflare and reCAPTCHA markers) and the header
  names what is waiting. Nothing is clicked, solved or bypassed. The window looks again
  until it is gone, then continues: Google's upload is sent then, and sent again once if a
  consent page or check came between the upload and the results.
- **Links.** Main-frame navigations stay only on the engine's own site: `google.<tld>`,
  `www.google.<tld>`, `lens.google.com`, `consent.google.<tld>` (not `accounts.google.com`);
  `*.bing.com`; `yandex.<tld>` and its subdomains, `ya.ru`; `tineye.com`. Everything else,
  `target=_blank`, `window.open()`, Google's `/url?q=` (its target) and `/goto`, Bing's
  `/ck/` and Yandex's `/clck/` click trackers open in the default browser while the
  window keeps its page. Frames inside the page stay. `data:`, `file:`, `javascript:` and
  other schemes are refused. Downloads are cancelled and their `http(s)` URL goes to the
  browser. `SearchPanel::navigation()` and `newWindow()` are pure functions with unit
  tests.
- **History** starts again with each search, so **Back** never reaches another engine's
  page.
- **Open in browser**: Bing and Yandex results URLs open as they are. Google Lens and
  TinEye results cannot move to another client, so the button copies the image and opens
  the engine's paste page, as the browser flow does (its tooltip says so).

The profile is persistent and the window's own: cookies (a consent choice), cache and
history live in `$XDG_DATA_HOME/ranslator/web` and `$XDG_CACHE_HOME/ranslator/web`,
apart from any browser. Its user agent is Qt WebEngine's own without the
`QtWebEngine/…` token, so it reads as Chrome; its Accept-Language follows the interface
language, and pages get
no camera, location, notifications, plugins, PDF viewer or full screen. Settings → Modes
→ **Clear search data** deletes cookies, cache and visited links (or the two folders
when the window has not been used since Ranslator started).

Nothing of WebEngine runs before the first search: the profile and view are created
then, and the window, page and renderer go when it closes (the profile stays until
quit). Startup only sets `Qt::AA_ShareOpenGLContexts`, which WebEngine needs before the
application object exists (`Placement::prepareApplication()`). On quit the window and
then the profile are deleted while the engine still runs, so cookies reach the disk and
its threads stop before the process exits.

Builds: CMake option `RANSLATOR_WEBENGINE` (default on for source builds, used when
`Qt6::WebEngineWidgets` is found); `RANSLATOR_WEBENGINE=0` turns it off for `cargo build`.
Release bundles (AppImage, portable, Flatpak, macOS) set it off: WebEngine is about
280 MB. Without it Settings shows no window options and nothing changes.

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
image". With it, the first selection is searched immediately. In the results window
the engine's page also loads its own scripts and sets its cookies in the window's
profile, as in a browser; the selected area is the only image sent.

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
  - The floating action bar can be dragged by its grip or background. It offers
    **Search image** with an engine dropdown, **Search text**, **Translate**,
    **Copy image**, **Save…** and **Close**.
  - The engine chosen in the dropdown is Settings → Modes → Image search, one
    saved value: it is saved at once (`ui_state`), used by the next overlay and
    after a restart, and an open Settings dialog shows it unless its own choice
    was changed there.
- Keys and mouse:
  - Enter runs the default action: search, or translate when "After selecting"
    is set to translate.
  - Ctrl+C copies the area; Ctrl+S saves it.
  - Esc or a right click cancels. Cancelling also cancels a request in flight.
- After an upload error, the bar shows the error and a **Paste on <engine>**
  button.

## Protocol

| Direction | Message | Fields |
| --- | --- | --- |
| native → Rust | `visual_search_upload` | `id`, `path`, `engine` (the results window's ids are strings, `results-<n>`; the overlay's are numbers) |
| native → Rust | `visual_search_ocr` | `id`, `path`, `purpose` (`search` or `translate`) |
| native → Rust | `visual_search_cancel` | `id` |
| native → Rust | `ui_state` | `modes`: `{"visual_search": {"engine": …}}`, the engine chosen on the bar (saved as the Image search setting) |
| Rust → native | `visual_search_url` | `id`, `engine`, `url`, `paste` (true for Google Lens and TinEye: copy the image, open `url`, the user pastes) |
| Rust → native | `visual_search_text` | `id`, `text`, `url` (text search), `purpose` |
| Rust → native | `visual_search_error` | `id`, `text`, `engine`, `fallback_url` (uploads only) |

Uploads run on a worker thread with a 30 s timeout. OCR uses the configured
timeout and can be cancelled. A new request cancels the previous one, and late
or stale replies are dropped on both sides.

## Options (`modes.visual_search`)

| Key | Values | Default |
| --- | --- | --- |
| `enabled` | bool | `true` |
| `engine` | `google`, `bing`, `yandex`, `tineye` | `google` |
| `text_engine` | `google`, `bing`, `duckduckgo`, `yandex`, `custom` | `google` |
| `custom_text_url` | `http(s)` URL with `{query}`; required for `custom` | empty |
| `action_after_select` | `ask`, `search`, `translate` | `ask` |
| `results_in_app` | bool: "Show results in Ranslator" (builds with WebEngine) | `true` |
| `results_size` | `[width, height]` of the results window, saved through `ui_state` when it closes (320–8192 each) | `[560, 820]` |

## Limitations

- These upload endpoints are undocumented, and the engines can change them. A
  change shows up as "did not return a results page", which offers the paste
  fallback.
- Without the results window, Google Lens and TinEye always need the paste step
  (Ctrl+V on the opened page). Uploading from a generated local page was tried for
  Google and fails in the EU; see the table above.
- In the window, Google answered in German for a German IP even with an English
  Accept-Language (it offers "Change to English"); TinEye's Cloudflare check must be
  passed by hand before its upload box appears.
- Translate reads the text and hands it to the translator window. It does not
  translate the image in place; that is what Translate screen does.
- Search covers only the monitor where the shortcut was used, as Snapshot does.
