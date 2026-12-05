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

## Protocol

Native → Rust

| Message | Fields |
| --- | --- |
| `screen_translate_request` | `session`, `path` (PNG of the monitor; may be upscaled), `target` (`"auto"` or a code) |
| `screen_translate_cancel` | `session` |

Rust → native

| Message | Fields |
| --- | --- |
| `screen_translate_blocks` | `session`, `target`, `blocks: [{id, rect:[x,y,w,h], lines:[[x,y,w,h]…], text, source, align, translate}]` (image pixels of `path`) |
| `screen_translate_block` | `session`, `id`, `text`, `source`, `target`, `unchanged` or `error` |
| `screen_translate_done` | `session`, `translated`, `unchanged`, `failed` |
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
