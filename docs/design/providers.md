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
  rate-limited; the error says so and suggests another provider.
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
- **bing / yandex**: not added. Their free web paths need scraped, frequently
  rotated tokens (`IG`/`IID`, `sid`); official APIs need keys plus regions.
  Microsoft Translator with a key can be added later as a separate provider.
- **Automatic** uses local Ollama when a model is installed, and otherwise the
  online chain Google → MyMemory. Text that Automatic mode sends to a local
  model never moves online: an Ollama failure is reported with a hint to choose
  Google or MyMemory explicitly. In the online chain, any failure except
  cancellation tries the next engine, and the result reports which provider
  produced it (`Translation.provider`, shown in the widget's provider label).
  Explicitly chosen providers never fall back; their errors name alternatives.
- **Retries**: one retry after 300 ms for HTTP 500/502/503 and connection
  reset/abort/EOF. Timeouts are not retried. Cancellation is checked before
  every request, between chunks, between retries and between chain steps.
- **Chunk joining**: each chunk's leading/trailing whitespace is kept from the
  source, so paragraph breaks survive chunked translation.
- **Config**: new `formality` and `email` fields (top level and `ProviderProfile`); serde
  defaults keep old files valid. Lingva and DeepL reuse `endpoint`/`api_key`.
  Built-in service URLs can be replaced only through the non-persisted
  `Config::service_endpoints` map (tests), so stale saved URLs from old
  single-endpoint settings can never redirect Google or MyMemory traffic.
