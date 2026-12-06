# Translate screen

"Translate screen" freezes the current monitor, reads every block of text and paints the
translation over the original in place, in the spirit of Google Lens / Circle to Search
"Translate", the Google Translate camera and Yandex image translation.

## What the reference products do

| Aspect | Google Lens / Circle to Search, Translate camera | Yandex image translation |
| --- | --- | --- |
| Unit of translation | Paragraph-like *blocks*: OCR lines merged by proximity, similar text height and alignment. Lines are joined into one sentence stream so that the translation is grammatical, then reflowed back into the block. | Same idea; very short UI labels are translated alone, which gives poor results for single words but keeps the layout. |
| Erasing the original | The block region is "inpainted": early versions filled a rectangle with the dominant background color; current versions blur/inpaint the text pixels so gradients and photos survive. | A flat fill with the sampled background color, slightly rounded. |
| Text color | Sampled from the original glyph pixels; falls back to black/white for contrast. | Sampled glyph color. |
| Font size | Fitted per block: the largest size at which the wrapped translation fits the block, allowed to grow a little; translated text is usually longer than English (German +30 %). | Shrink to fit, never grow. |
| Original vs translation | A toggle at the bottom switches between "Translated" and "Original"; screenshots keep both. | Toggle plus a side panel with the full text. |
| Interaction | Tap a block → the block is selected, its text can be copied, listened to or opened in Translate; the original appears on long-press. "Copy text" copies everything. | Clicking a block shows the original in a tooltip. |
| Languages | Source auto-detected per image; mixed-language screens are handled per block. Blocks already in the target language are left untouched. | Same. |
| Progress | A sweeping shimmer over detected text while translation runs; blocks fade in as they finish. | Spinner. |

## Scope for Ranslator (this iteration)

Done well within one sitting:

1. **Rust worker** (`src/modes/screen_translate.rs`): OCR the frozen monitor with the existing
   Tesseract pipeline, group words into lines (vertical overlap, similar height, horizontal gap
   below ~1.6 × text height) and lines into blocks (small vertical gap, similar height,
   horizontal overlap/alignment). Paragraph blocks join lines with spaces (de-hyphenating);
   list-like blocks (short ragged lines such as menus) keep line breaks. Alignment (left /
   centre) is estimated for painting.
2. **Per-block language routing** with whatlang. With the target "auto": the screen target is
   the preferred language, blocks already in it are shown unchanged. When *every* reliably
   detected block is already in the preferred language, the existing app rule applies and the
   whole screen goes to the fallback language. Blocks too short for reliable detection are skipped
   when the best guess is the target language (interface labels), otherwise sent with `source =
   auto`; a translation identical to the original counts as unchanged.
3. **Batched translation**: blocks with the same (source, target) are packed into batches
   (≤ 12 blocks, ≤ 1800 characters) using numbered `[n]` markers, translated by at most four
   concurrent workers. If a provider damages the markers, that batch falls back to one call per
   block. Cancellation stops queued work and drops late results.
4. **Streaming protocol** so the overlay shows geometry immediately and fills blocks in as they
   arrive.
5. **Native overlay** (`native/screen_translate.cpp`): frozen screenshot, shimmer over pending
   blocks (static tint with reduced motion), flat inpainting with the median border colour,
   glyph colour sampled from the block with a contrast fallback, largest-fitting font size with
   wrapping (slight growth allowed), a draggable glass toolbar (target language, Show original,
   Copy all, Close), Space to peek at the original, click a block to copy its translation and
   see the original in a bubble.

Out of scope now (documented as limitations): real inpainting of photos/gradients, rotated or
vertical text, word-level hand-over to Snapshot selection, per-block retry, text-to-speech.

## Iteration 2

1. **Light text on dark backgrounds.** Tesseract thresholds the whole screen at once, so white
   text on a blue header, a red button or a dark footer becomes part of a solid blob. The
   overlay now writes a second image (`dark_path`): dark regions (grey < 170, ≥ 1200 px, ≥ 30 %
   solid) are found as connected components, and they and the light text they enclose are
   inverted and stretched to dark text on white; everything else is blank. Rust reads both
   images in parallel (`ocr::recognize_passes`) and merges them with cross-pass non-maximum
   suppression: words overlapping by IoU ≥ 0.3 or 60 % containment keep the reading with the
   higher confidence plus 2 points per letter (fragments such as "Im" lose to "Impressum").
   No dark region means no second image and no extra cost. Apple Vision reads only the first
   image.
2. **Background patch.** The flat median fill is replaced by a Coons patch between the four
   sides, each sampled in a 3 px band just outside the block (median across the band, running
   median and box filter along it). It reproduces flat fills and linear gradients exactly; a
   side that runs through neighbouring glyphs falls back to the line between the top and
   bottom bands' ends; the band's own grain (median absolute deviation, ≤ 14) is added back
   so patches on photos do not look like plastic.
3. **Interaction.** Hover washes the block; double-click (or Enter on a focused block) hands
   its original to the translator and closes the overlay; right-click on a block opens Copy
   translation / Copy original / Open in translator (right-click elsewhere still closes);
   Tab / Shift+Tab walk the blocks in reading order and show each original; Ctrl+C copies the
   focused block or, with none, everything; Esc first leaves the block, then the overlay.
4. **Toolbar.** The snapshot toolbar's style: translucent at rest, solid under the pointer,
   while dragged or holding focus; a ⋮⋮ grip (double-click resets); the position is kept for
   the session as fractions of the free space. Until moved, it sits at whichever of bottom
   centre, top centre or a corner covers the least text. A progress line runs along its
   bottom edge and the status reads "Translating 7/20…".
5. **Fixes from end-to-end QA.** Blocks without a reliably detected language are sent one per
   request (a batch makes the provider detect one language for all of them, which left
   Italian labels half translated among Spanish ones); a weak target-language guess skips a
   block only with whatlang confidence ≥ 0.15; OCR words below 45 confidence, and tokens of
   ≤ 3 characters below 75 or with jumbled case ("gO" from icons), are dropped; a heading
   ≥ 1.17× its paragraph's size is a separate block; x-height-only words ("am") stay on the
   line of taller words; bold is the mean horizontal glyph run ≥ 0.16 em (regular Noto Sans
   0.11–0.13, bold 0.19–0.21 at 13–40 px).

### Measurements (x86-64, 32 hardware threads, Arch Linux, Tesseract 5.5.5, `eng+deu+rus`, debug build)

Synthetic 1920×1080 German page with 26 blocks: blue header, dark card, gradient banner,
noisy photo with a caption, orange/green buttons, dark footer. OCR at 2× (3840×2160).

| Step | v1 | Now |
| --- | --- | --- |
| Tesseract, screen image, 1× / 2× | 0.33 s / 0.48 s | same |
| Dark-region image pass (parallel) | — | 0.23 s alone; wall clock of both 0.45–0.65 s |
| Truth tokens recognised | 126 / 149 (2×) | 140 / 149 |
| Overlay: dark image + both PNGs (capture → request) | — | 230–320 ms |
| Translation, Google, 25 blocks | — | 2.6 s (unknown-language blocks one by one, 4 workers) |

Upscaling stays 2× on 1× screens: it costs about 0.15 s of OCR and recognises more small text.
The images are now prepared on a small worker pool (`native/background.hpp`) while the overlay
already shows its busy status, and written as uncompressed BMP, which Tesseract reads to the same
TSV as the PNGs. Measured later in a nested KWin (1600×1000, release build, medians of 7–9 runs,
`RANSLATOR_TIMING=1`), from the start of the capture: through Spectacle the request went out
after 365 ms instead of 450 ms and the interface thread was blocked for at most 12 ms instead of
133 ms; through KWin's ScreenShot2 the request goes out after 60 ms and the whole screen is
translated (no-network provider) after 261 ms instead of 651 ms. A preparation whose overlay
closed, or whose mode or area changed, is dropped and its files removed.

Remaining limitations: text Tesseract does not read at all stays (a word below confidence 20
leaves a gap that splits a line; text on mid-tone gradients such as a yellow-to-blue banner is
partly missed); a patch can clip a neighbouring glyph that OCR missed; sending unknown-language
blocks one by one roughly doubles provider time with batching-friendly providers.

## One area

Translate screen can translate one area instead of the whole screen. It opens like that from
another capture mode with a selection (Search area's switcher, or the words chosen in
Snapshot; see [visual-search.md](visual-search.md#one-selection-across-the-capture-modes)):
`ScreenTranslate::captured(image, screen, area)`. Only the area is written for OCR (an
`OcrImages` pair: the area enlarged twice on 1x screens, and its light-text pass), so it is
read faster and nothing outside it is translated; block geometry comes back in pixels of that
image and is mapped with the area's offset. The rest of the screen is dimmed and the area
outlined, as around a selection. **Whole screen** on the toolbar ("Translate the whole
screen") writes the whole screen's images, drops the area's and asks again with a new session.

Search area's **Translate** uses the same rendering without this view:
`ScreenTranslate::AreaTranslation` (`native/screen_translate.hpp`) reads the selected area and
paints the blocks on the Search area overlay itself (see
[Translate in place](visual-search.md#translate-in-place)). Both share `BlockCanvas` in
`native/screen_translate.cpp`: colour sampling, the background patch, typesetting, the pending
shimmer and the status marks. Each area translation has its own session, so
`ScreenTranslate::receive` routes its replies to it; the Rust worker is unchanged (a new
request still replaces earlier work: only one capture overlay is open at a time).

## Protocol

Native → Rust

| Message | Fields |
| --- | --- |
| `screen_translate_request` | `session`, `path` (PNG of the monitor, or of one area of it; may be upscaled), optional `dark_path` (same size: light-on-dark regions as dark text on white), `target` (`"auto"` or a code) |
| `screen_translate_cancel` | `session` |

Rust → native

| Message | Fields |
| --- | --- |
| `screen_translate_blocks` | `session`, `target`, `blocks: [{id, rect:[x,y,w,h], lines:[[x,y,w,h]…], text, source, align, translate}]` (image pixels of `path`) |
| `screen_translate_block` | `session`, `id`, `text`, `source`, `target`, `unchanged` or `error` |
| `screen_translate_done` | `session`, `translated`, `unchanged`, `failed`, `ocr_ms`, `translate_ms` |
| `screen_translate_error` | `session`, `text` |

## Options (`modes.screen_translate`)

| Key | Default | Meaning |
| --- | --- | --- |
| `enabled` | `true` | Offer the mode. |
| `target` | `"auto"` | `"auto"` = preferred language (fallback when the whole screen is already in it). |
| `show_original_on_hover` | `false` | Show the original text bubble while hovering a block (otherwise on click). |

## Validation

- `cargo test --lib screen_translate` covers grouping, typography estimates, language routing,
  batching and marker recovery with synthetic word boxes.
- The native test `screen_translate_overlay_paints_translations_over_blocks` drives the overlay
  offscreen; set `RANSLATOR_SCREEN_TRANSLATE_PROBE=<dir>` to save its renders.
- End to end without capturing a real screen: record a session over the probe's synthetic
  `screen-translate-input.png` (upscaled 2×, as the overlay does on 1× screens) with
  `RANSLATOR_SCREEN_TRANSLATE_IMAGE=… RANSLATOR_SCREEN_TRANSLATE_RECORD=session.json
  RANSLATOR_TEST_PROVIDER=mymemory cargo test --lib records_a_session -- --ignored`, then replay
  it with `RANSLATOR_SCREEN_TRANSLATE_REPLAY=session.json
  RANSLATOR_SCREEN_TRANSLATE_REPLAY_IMAGE=screen-translate-input.png
  RANSLATOR_SCREEN_TRANSLATE_PROBE=<dir> ui_tests screen_translate_replays_a_recorded_session`.
