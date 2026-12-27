# QR codes

Search screen area reads QR codes, entirely on this computer. There is no separate window or
capture mode: scanning uses the overlay's frozen screen, selection and glass toolbar
([visual search](visual-search.md)).

| Part | Where |
| --- | --- |
| Decoder, payload parsing, web link check | `src/modes/qr.rs` |
| Request handling on a worker thread | `src/modes/visual_search.rs` |
| Overlay: scans, outlines, placement | `native/visual_search.cpp` |
| Result card | `native/qr_card.cpp` |
| Tests | `tests/qr.rs`, `qr_*` in `tests/ui.cpp` |

## Using it

- **Automatically.** 150 ms after an area is selected, moved or resized, it is scanned. A code
  found shows a card beside the area; nothing found shows nothing. The card does not take the
  keyboard: Enter still searches the area, and every toolbar action works as before.
- **When asked.** The `scan_qr` shortcut (`Ctrl+Alt+Q`), **Scan QR codes** under the instructions of
  an empty overlay, the tray entry, `ranslator --scan-qr`, and **… → Scan the whole screen for QR codes**
  scan the whole monitor. **… → Scan this area for QR codes** scans the selection. These also say
  when they find nothing, and put the keyboard on the card's Copy button.
- **Several codes** are outlined and numbered. The arrows on the card, or a click on a code, choose
  one; the accent colour marks it.
- **Esc** closes an open menu, the results panel, the card, the translation, then the overlay. With
  the keyboard on the card, Enter presses its button and Ctrl+C copies the code.

The shortcut, the tray entry and `--scan-qr` belong to Search screen area: there is no switch of
their own, and they are off when that mode is off. Older settings gain the default chord unless
another action uses it.

## What the card offers

| Content | Shown | Actions |
| --- | --- | --- |
| `http`, `https` | the real host first, its `xn--` form when it differs, then the full address | Open link, Copy |
| `WIFI:` | network, security, user name, hidden; password masked | Reveal, Copy password, Copy code |
| `otpauth:` | service and account; everything else masked | Reveal, Copy |
| `mailto:`, `tel:`, `sms:`, vCard, MeCard | the fields | Copy (just the number or address when that is all there is) |
| other schemes | the text, with a note that only web links open | Translate, Copy |
| text | the text | Translate, Copy |

## Safety

- Nothing opens by itself. Only `http` and `https` addresses with a host, and without spaces,
  backslashes, control or direction characters, get **Open link**. The core checks this
  (`qr::web_url`) and the native side again on receipt and right before the browser starts
  (`QrCard::webUrl`). No other scheme reaches the system's openers.
- An address is never shortened. Direction and control characters are spelled out (`[U+202E]`), so
  a text cannot look like another one.
- No network request, History entry or log line contains a code. `Debug` output of a code is
  redacted, and error messages do not quote it. **Translate** sends the text to the chosen
  translation engine, and from there it is handled like any other translated text; it is not offered
  for Wi-Fi and one-time password codes.
- Copies of Wi-Fi and one-time password codes carry `x-kde-passwordManagerHint`, which clipboard
  managers such as Klipper honour. Ranslator's own clipboard watcher skips them.
- The scanned pixels are a grayscale PGM in Ranslator's private temporary directory. The worker
  deletes it as soon as it is read, also after a cancel.

## Decoding

[`rqrr`](https://crates.io/crates/rqrr) 0.10.1 without default features: pure Rust, licensed
(MIT OR Apache-2.0) AND ISC, which is compatible with GPL-3.0-only. 0.11 needs a newer Rust than the
project's minimum. `scripts/collect-licenses.py` picks up the licence files of the crate and of its
dependencies. `qrcode` is used by the tests only.

- The area is taken from the screenshot's own pixels, so scaled desktops lose nothing, with a strip
  of an eighth of its longer side (at least 24 px) around it. Codes whose centre lies outside the
  selection are not reported.
- Each image is tried in both polarities, at its own size, enlarged 2 and 3 times (smaller images
  only) and halved, with a border in the background's brightness for tight crops. Very noisy large
  images are halved first, so no input stalls the worker.
- A new selection, Esc or closing the overlay cancels the scan between these steps. Late answers are
  dropped by their id. A panic in the decoder counts as "nothing found".

## Protocol

| Direction | Message | Fields |
| --- | --- | --- |
| native → Rust | `visual_search_qr` | `id` (`qr-<n>`), `path` (PGM) |
| native → Rust | `visual_search_cancel` | `id` |
| Rust → native | `visual_search_qr_codes` | `id`, `codes`: `[{kind, text, corners, fields, url?, password?, secret?}]`, empty when there is none |
| Rust → native | `visual_search_error` | `id`, `text` |

`kind` is `url`, `wifi`, `otp`, `contact`, `email`, `phone`, `sms`, `uri` or `text`. `corners` are
four `[x, y]` pixels of the sent image. `fields` are `{name, value}` pairs whose names the native
side translates.

## Limits

- A code needs about 2 screenshot pixels per module.
- QR codes only: no Micro QR, Data Matrix, Aztec or bar codes.
- Kanji mode (Shift-JIS) text is not converted; Japanese codes in UTF-8 are read.
- Selections are scanned in Search screen area. A Snapshot or Translate screen selection is scanned
  once the switcher carries it there.
