# Translation provider design

Status: implemented in `src/provider.rs` and `src/provider/*.rs`.

## Goals

Reliable translation with no account, plus the services people already pay
for. Correctness over provider count: no scraped session tokens.

## Prior art

| Project | Free Google | Others |
| --- | --- | --- |
| Crow Translate (QOnlineTranslator) | `translate.googleapis.com/translate_a/single?client=gtx`, ~5000 chars per request, splits on sentence/space | Yandex and Bing via scraped web tokens (break regularly) |
| Translate Shell | same endpoint (`client=gtx`, `dt=t`) | Bing/Yandex scraping, Apertium |
| Dialect (GNOME) | Google via a web RPC, Lingva, LibreTranslate | Bing, Yandex scraping |

Response of `translate_a/single?client=gtx&dt=t` (GET, or form POST with `q=`):
`[[["Привет, мир. ","Hello world. ",null,null,10],["Как вы?","How are you?",…]],null,"en",…]`.
The translation is the concatenation of `value[0][i][0]`; `value[2]` is the
detected source language (Google code, e.g. `zh-CN`).

## Decisions

- **google** (no key, default online engine): form POST to the `gtx`
  endpoint, so long text does not inflate the URL. Text is split into
  ≤ 4500-character chunks on paragraph, sentence, then whitespace boundaries.
  `sl=auto` is used unless the user picked a source; the detected language is
  reported back. `zh` is sent as `zh-CN`. HTTP 429 means the network is being
  rate-limited; the error says so and suggests another provider. A redirect to
  `/sorry/` (or that CAPTCHA page itself) is Google's "unusual traffic" block of the
  whole network, common behind VPNs and shared addresses; it gets its own message, and
  Automatic mode skips Google for 5 minutes (`http::BLOCK_PAUSE`) instead of extending
  the block with more requests.
- **yandex** (no key): the endpoint Yandex Browser uses to translate pages,
  `GET browser.translate.yandex.net/api/v1/tr.json/translate?srv=yabrowser&format=html&
  lang={source-}target&id={session}-0-0&text=…&text=…`. The session ID is random, made
  once per run as the browser does; nothing is scraped from a page. Only `format=html`
  works (`text`/`plain` answer 413, POST answers 405), so text is HTML-escaped, every
  line is its own `text` (line breaks survive; screen translation's `[n]` markers stay
  on their own lines) and pieces are ≤ 1500 source bytes because they travel in the URL.
  With only a target in `lang`, Yandex detects the source and reports the pair
  (`"lang":"en-ru"`). A CAPTCHA redirect (`showcaptcha`), 403/429, or code 401/402/403/429
  in the body is a block (same 5-minute skip as Google); 501 means an unsupported pair.
- **deepl** (API key): `api-free.deepl.com` when the key ends in `:fx`,
  otherwise `api.deepl.com`; an explicit Base URL overrides this (proxies).
  `Authorization: DeepL-Auth-Key …`, JSON body `{"text":[…],"target_lang":…}`.
  Optional formality uses `prefer_more` / `prefer_less`, which never fail on
  languages without formality support. 403 → key problem, 456 → quota used up.
- **lingva** (instance URL, default `https://lingva.ml`):
  `GET {instance}/api/v1/{source|auto}/{target}/{percent-encoded text}`,
  chunked to ≤ 1000 bytes so URLs stay short. Public instances are frequently
  down or behind bot checks (checked 2026-12: none of five tried answered), so
  Lingva is offered for people who host or trust an instance, never as an
  automatic fallback.
- **mymemory**: `langpair` never contains `auto` (the service rejects it); the
  source comes from the user or local detection, and `autodetect` (accepted,
  returns `responseData.detectedLanguage`) only when nothing could be
  detected. Text is chunked into ≤ 500-byte pieces (UTF-8 safe) and limited to
  6000 bytes overall, roughly the anonymous daily quota. In-body failures
  (`responseStatus` ≠ 200, which may be a string; `QUERY LENGTH LIMIT`;
  `MYMEMORY WARNING: YOU USED ALL AVAILABLE FREE TRANSLATIONS…`, whose
  "NEXT AVAILABLE IN …" interval is passed on; same or invalid language pair)
  become distinct, actionable errors instead of being shown as a translation.
  An optional `email` setting (empty by default, never prefilled, MyMemory
  only, not used by Automatic fallbacks) is sent as `de=` to raise the quota.
  Requests time out after 20 s.
- **Local detection** (reliability audit: whatlang reads "Save" as Turkish,
  "Hello world" as Dutch, "Настройки" as Bulgarian): a reliable whatlang guess
  is kept; an unreliable one is replaced by the best match among the user's
  preferred, fallback and OCR languages plus English
  (`language::detect_among`). ї/є/ґ mean Ukrainian. Text without letters is
  returned unchanged without a request. When a service reports that the text
  is already in the automatic target language, the request is repeated once
  into the fallback language.
- **Repeated requests**: the last 32 results of machine-translation services
  (not LLMs, so Retry still produces a new attempt) are kept in memory only,
  keyed without credentials, so Auto translate does not spend quota twice.
- **bing / microsoft**: not added. Microsoft's keyless Edge path
  (`edge.microsoft.com/translate/auth` → `api-edge.cognitive.microsofttranslator.com`)
  answered 404 for the token in 2026-12, and the API refuses requests without one (401).
  Bing's web translator still works, but only with `IG`, `IID`, `key` and `token`
  scraped from a 600 KB `bing.com/translator` page plus its cookies, which rotate and
  break; the official API needs a key and a region.
- **Keyless services checked 2026-12 from a VPN address that Google blocks** (≤ 10
  plain test requests each, no Google requests): Yandex Browser endpoint — works
  (`{"code":200,"lang":"en-ru","text":["Сегодня хорошая погода.",…]}`, also with
  Ranslator's own `ureq` user agent and with source detection); Bing web — works only
  with scraped tokens; Microsoft Edge token — 404; Lingva (`lingva.ml` 503,
  `lingva.lunar.icu` expired certificate, `translate.plausibility.cloud` 502,
  `lingva.garudalinux.org` Cloudflare check, `lingva.dialectapp.org` 500);
  SimplyTranslate (`simplytranslate.org` empty answer, three others with broken TLS or
  DNS); LibreTranslate (`libretranslate.com` needs a key, `libretranslate.de` redirects
  to a web page, `translate.terraprint.co` 502, `translate.fedilab.app` 403,
  `lt.vern.cc` bad certificate); MyMemory — anonymous daily quota used up.
- **Automatic** uses local Ollama when a model is installed, and otherwise the
  online chain Google → Yandex → MyMemory. Text that Automatic mode sends to a local
  model never moves online: an Ollama failure is reported with a hint to choose
  Google, Yandex or MyMemory explicitly. In the online chain, any failure except
  cancellation tries the next engine, and the result reports which provider
  produced it (`Translation.provider`, shown in the widget's provider label). When a
  fallback answered, the translation message carries a `notice`
  (`provider::fallback_notice`) for the status line: "Google Translate is limiting
  requests from this network — used Yandex Translate." when Google reported a block,
  otherwise "… could not translate this — used …". An engine that reported a block is
  skipped without a request for 5 minutes, so a blocked network costs one quick request
  per engine every 5 minutes. Lingva and LibreTranslate are not in the chain: no
  public instance answered (see above). Explicitly chosen providers never fall back;
  their errors name alternatives, and they are always asked, so Retry shows when a block
  is over.
- **Ollama keep-alive and warm-up**: the first translation after Ollama unloaded the
  model waits for it to load (Ollama's default `keep_alive` is 5 minutes). Measured
  2026-12 on the development machine (GPU, model files in the page cache), request to
  `/api/chat` with the translation prompt: `qwen2.5:3b` 1.99 s cold (1.85 s of it
  loading) vs 0.09 s loaded; `qwen3.5:4b` 1.86 s cold (1.65 s loading) vs 0.14 s.
  After a warm-up request at startup the first translation took 0.15 s / 0.21 s. On a
  CPU-only machine or with the model files not cached, loading takes several seconds
  to tens of seconds. Therefore every Ollama request sends `keep_alive` from the
  setting **Keep the model loaded** (`ollama_keep_alive`: `5m`, `30m` (default), `2h`, or
  `quit` = `-1`, until Ranslator quits). When Ranslator starts with Ollama (or Automatic
  resolving to it), after Settings are saved, and when the full translator opens, a
  background warm-up checks `/api/ps` and, if the model is not loaded, sends
  `/api/generate` with only `model` and `keep_alive` (no prompt: Ollama only loads the
  model). On quit, models kept "until Ranslator quits" are unloaded with `keep_alive: 0`;
  a signal (SIGTERM/SIGINT/SIGHUP) quits the same way. A model loaded at login stays in
  memory (VRAM) for the chosen time even if nothing is translated; choose 5 minutes to
  free it sooner.
- **Retries**: one retry after 300 ms for HTTP 500/502/503 and connection
  reset/abort/EOF. Timeouts are not retried. Cancellation is checked before
  every request, between chunks, between retries and between chain steps. Ollama chat
  requests use `"stream": true` and check it between streamed pieces: a cancelled request
  closes its connection, which makes Ollama stop generating.
- **Connections**: every HTTP request (providers, model lists, warm-up, unloading) goes
  through one shared `ureq::Agent` ([http.rs](../../src/provider/http.rs)) that keeps idle
  connections for 60 s and allows 10 s to connect; each request sets its own overall
  timeout. A replaced translation does not wait for an earlier request still in flight (at
  most three per provider run at once); its late answer is discarded.
- **Chunk joining**: each chunk's leading/trailing whitespace is kept from the
  source, so paragraph breaks survive chunked translation.
- **Config**: new `formality` and `email` fields (top level and `ProviderProfile`); serde
  defaults keep old files valid. Lingva and DeepL reuse `endpoint`/`api_key`.
  Built-in service URLs can be replaced only through the non-persisted
  `Config::service_endpoints` map (tests), so stale saved URLs from old
  single-endpoint settings can never redirect Google or MyMemory traffic.
