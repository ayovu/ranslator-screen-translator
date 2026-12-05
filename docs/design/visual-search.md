# Visual search ("Search screen area")

Circle to Search for the Linux desktop: press the `visual_search` shortcut
(default Ctrl+Alt+F), use the tray entry or run `ranslator --visual-search`, then
drag or circle part of the frozen screen. The selected area can be searched as an
image or as recognized text, translated, copied or saved.

## How an image reaches each engine

A desktop app cannot hand a file to a web page, so the engine must accept a
direct upload that answers with a results URL the default browser can open.
Research was checked on 2026-12-05 from a German IP. Every request used a
generated 320x240 PNG (red circle and the words "Hello Lens"), never a screenshot.

| Engine | Request | Response | Result |
| --- | --- | --- | --- |
| Google Lens | `POST https://lens.google.com/upload?ep=ccm&s=&st=<ms>`, multipart `encoded_image` | `302` to `https://www.google.com/search?vsrid=…&udm=26&lns_mode=un&gsessionid=…` | Works. The session is in the URL, so the browser does not need the app's cookies. The same as Chrome's "Search with Google Lens". |
| Google Lens (v3) | `POST https://lens.google.com/v3/upload`, `encoded_image` | `302` to `consent.google.com` in the EU | Rejected: the consent page would return to a POST-only URL. |
| Bing Visual Search | `POST https://www.bing.com/images/search?view=detailv2&iss=sbiupload&FORM=SBIHMP`, multipart text field `imageBin` = base64 | `302` to relative `/images/search?view=detailV2&insightsToken=bcid_…` | Works. Headless Chromium showed the results ("Flag Of Japan", 175,000 results). The stored image is at `/images/blob?bcid=…`. |
| Bing `kblob` | `POST /images/kblob`, `knowledgeRequest` + `imageBase64` | JSON `redirectUrl` to a text query | Not used: it returns a guessed text search, not visual matches. |
| Yandex Images | `POST https://yandex.com/images/search?rpt=imageview&format=json&request={"blocks":[{"block":"b-page_type_search-by-image__link"}]}`, multipart `upfile` | JSON `blocks[0].params.cbirId` (older answers: `params.url`) | Works. The results page is `/images/search?rpt=imageview&cbir_id=<id>`. Headless Chromium showed similar images and sites. |
| TinEye | `POST https://tineye.com/search`, multipart `image` | `403` Cloudflare challenge | Not possible without a browser. The page accepts a pasted image (Ctrl+V). |
| SauceNAO | `POST https://saucenao.com/search.php`, multipart `file` | HTML results in the POST response | Not offered: there is no results URL to open. |

Rendering the Google results in headless Chromium hit Google's "unusual traffic"
page. Google shows that page to headless browsers. A normal browser session
would not get it. Only the upload and redirect were verified for Google; the
results page was not checked visually. The repository's ignored live test
reproduces the three working uploads:
`RANSLATOR_LIVE_IMAGE=<synthetic.png> cargo test --test visual_search -- --ignored`.

Uploads use a desktop-browser `User-Agent`, because the upload endpoints are
built for browsers. Google answered `curl`'s default user agent the same way;
the browser user agent avoids differences between engines. Redirects are not
followed: the app needs only the `Location` header, and following it would load
the results page with the app's own cookies. The result is opened only if it is
on the engine's own domain (`*.google.com`, `*.bing.com`, `*.yandex.com`).
Consent pages are reported as errors.

`ep=ccm` appears to be the entry point that Chrome's context menu uses. Third-party
tools such as chrome-lens-py and the Spectacle or Flameshot scripts were not
re-checked within the research time box; the table above is based only on the
requests made here.

## Fallbacks

- **Paste.** For TinEye, or when an upload fails, the overlay copies the selected
  area to the clipboard and opens the engine's page:
  `https://www.google.com/?olud` (Lens upload box), `https://www.bing.com/images`,
  `https://yandex.com/images/` or `https://tineye.com/`. The user then pastes with
  Ctrl+V. On Wayland the clipboard stays available while Ranslator runs; it keeps
  running in the tray.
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
image". With it, the first selection is searched immediately.

The selection is scaled down to at most 2048 px on its longer side and written
as a PNG to Ranslator's temporary directory. The Rust worker deletes it as
soon as it has read it for the upload or for text recognition, also after an
error or a cancel, and the directory itself is removed on quit. Only that PNG
goes to the chosen engine. Settings → Modes names the engine that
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
| native → Rust | `visual_search_upload` | `id`, `path`, `engine` |
| native → Rust | `visual_search_ocr` | `id`, `path`, `purpose` (`search` or `translate`) |
| native → Rust | `visual_search_cancel` | `id` |
| Rust → native | `visual_search_url` | `id`, `engine`, `url`, `paste` (true: copy the image, the user pastes) |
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

## Limitations

- These upload endpoints are undocumented, and the engines can change them. A
  change shows up as "did not return a results page", which offers the paste
  fallback.
- TinEye always needs the paste step.
- Translate reads the text and hands it to the translator window. It does not
  translate the image in place; that is what Translate screen does.
- Search covers only the monitor where the shortcut was used, as Snapshot does.
