# Translate the interface

The interface ships in English and Russian (`translations/ranslator_ru.ts`).
This is separate from the languages you translate **content** between. Changing
an interface catalog never changes provider settings, preferred/fallback content
languages, or saved shortcuts.
OCR language packs are separate too: they let Tesseract read screen text, and do
not translate the application's controls.

Catalogs have three translation contexts. `Ranslator` holds the interface
labels, `Languages` the language names shown by the language picker (listed in
`native/language_names.cpp`), and `Messages` the errors and status lines that the
Rust core reports (see below). Contributors edit standard Qt Linguist `.ts` files;
they do not need to edit Rust or C++.
Missing and unfinished entries use the original English text. There is no
automatic catalog download or language-pack marketplace.

## Create or update a language

Install Qt **6** Linguist tools (`lupdate`, `lrelease`, and optionally the
`linguist` editor). On Arch these are in `qt6-tools`; Debian/Ubuntu provide
`qt6-l10n-tools` and the Linguist editor in `linguist-qt6`. Homebrew's `qt` includes
the tools. If they are outside `PATH`, set `LUPDATE` and `LRELEASE` to their
absolute executable paths (on Arch, `/usr/bin/lrelease` may be the Qt 5 tool;
Qt 6 installs `/usr/bin/lrelease6`). No Linguist tool is needed to run the
application, but building from source needs Qt 6 `lrelease`, because the Russian
catalog is compiled and embedded.

From the repository root:

```sh
python3 scripts/update-translations.py update --language fr
# Open translations/ranslator_fr.ts in Qt Linguist, or a UTF-8 XML editor.
python3 scripts/update-translations.py check --fresh
python3 scripts/update-translations.py compile
```

Use locale filenames such as `ranslator_fr.ts`, `ranslator_pt_BR.ts`, or
`ranslator_zh_Hant.ts`. `translations/ranslator_en.ts` is the generated source
template. `update` merges current marked strings into every catalog and retains
existing translations. Re-run it after changing UI text. Do not translate the
`<source>`, context names, source locations, or disambiguation comments.

Keep `%1`, `%2`, `%n`, `%L1` and literal CLI placeholders such as `{model}` intact;
their order can change. Complete every plural form shown by Linguist. Preserve
intentional line breaks, keyboard hints, and ampersand mnemonics. Do not introduce
HTML into plain labels. Leave an uncertain entry marked **unfinished**: compiled
catalogs omit it, so the app displays English rather than an incomplete label.

To top up a catalog after new strings arrive, export what is missing to JSON,
translate the values, and import them (plural entries are lists with one string
per plural form, three for Russian):

```sh
python3 scripts/update-translations.py update
python3 scripts/fill-translations.py export ru missing.json
python3 scripts/fill-translations.py import ru missing.json
python3 scripts/update-translations.py update
python3 scripts/update-translations.py check --fresh
```

## Messages from the Rust core

Errors and status lines from the Rust core (`bail!`, `anyhow!`, `.context(...)`,
JSON `"text"`/`"error"` fields) are written in English. The native side looks each
one up in the `Messages` context before showing it, through
`native/backend_messages.cpp`, for `error`, `busy`, `config_error`, `capability`,
`packs_progress` and mode error messages, plus any `error` field. Translations and
selected text are never looked up.

`native/rust_messages.cpp` lists these messages for lupdate. It is generated;
after changing user-facing Rust text, regenerate it and update the catalogs:

```sh
python3 scripts/extract-rust-messages.py
python3 scripts/update-translations.py update
```

Formatted Rust messages become Qt placeholders: `bail!("Could not reach {}. Retry.",
engine)` is listed as `Could not reach %1. Retry.`. At runtime an exact match is
tried first, then these patterns; the values are inserted unchanged, or translated
when they are themselves listed messages (for example a chained error). Keep every
`%1`/`%2` in the translation. Messages without at least two words of fixed text,
or with a literal `%`, are skipped, and so is CLI-only text in `src/main.rs`.
Constructs the script cannot see can be added to its `EXTRA` list. Text from the
operating system, Qt, providers or external tools stays in its original language.

## Preview safely

The compile command writes `.qm` files to ignored `build/translations/`.
Close another running Ranslator instance before previewing, or use the existing
isolated UI test workflows. A temporary configuration keeps saved preferences
separate:

```sh
cp config.example.json /tmp/ranslator-language-preview.json
RANSLATOR_CONFIG=/tmp/ranslator-language-preview.json \
RANSLATOR_UI_LANGUAGE=fr \
RANSLATOR_TRANSLATIONS_DIR="$PWD/build/translations" \
cargo run --locked -- --settings
```

Restart after replacing a catalog; live language switching is not implemented.
`RANSLATOR_UI_LANGUAGE=en` forces English. Without an override, the loader follows
the OS UI language preference and falls back from region/script variants to the
base language, then to English. `system` explicitly selects that behavior.

Catalogs are searched in this order:

1. `RANSLATOR_TRANSLATIONS_DIR`, when it is an explicit absolute directory.
2. The user's standard data directory plus `ranslator/translations/` (normally
   `~/.local/share/ranslator/translations/` on Linux;
   `~/Library/Application Support/ranslator/translations/` on macOS).
3. Catalogs embedded in the application.
4. `../share/ranslator/translations/` relative to the executable, and
   `Contents/Resources/translations/` in a macOS app bundle.

Flatpak uses its own app-data directory, normally
`~/.var/app/io.github.ranslator.Ranslator/data/ranslator/translations/`.
An external preview directory needs an explicit Flatpak filesystem grant;
ordinary installed catalogs need no new permission. The loader never searches
the working directory. Only install catalogs from trusted contributors: binary
QM files are parsed by Qt and can change the meaning of security-related labels.
The size/path checks do not make arbitrary downloaded catalogs trustworthy.

## Submit and validate

Submit the `.ts` file and any intentional source-template update; do not commit
generated `.qm` files. State the locale, whether a native speaker reviewed it,
and what remains unfinished. Check Settings, the tray menu, quick translation,
snapshot overlays, error hints, and narrow/resized windows. Attach screenshots
with synthetic text for clipping or right-to-left issues. A text catalog alone
does not prove every layout works in that language.

```sh
python3 -m unittest discover -s tests -p test_translations.py
cmake -S native -B build/i18n-tests -DRANSLATOR_I18N_TESTS=ON
cmake --build build/i18n-tests --target i18n_tests
ctest --test-dir build/i18n-tests --output-on-failure
```

New non-English catalogs are compiled with `lrelease -nounfinished` and embedded
by CMake. This makes native, AppImage, Flatpak and macOS builds use the same
catalogs; their builders must then provide Qt 6 `lrelease`. No runtime Linguist
dependency is added. The synthetic French catalog under `tests/fixtures/i18n/`
is a loader test, not a shipped language pack.

## When adding UI code

Include `i18n.hpp`; use `UiText::tr("Settings")` for visible literals and
`UiText::tr("%n items", nullptr, count)` for counts. Translate complete sentences
before `.arg(...)`, rather than joining translated fragments. Add `//:` translator
comments when a label needs context. The stable context survives widget refactors.

Do not wrap protocol/configuration keys, provider/model identifiers, executable
arguments, language codes, user text, or translated content. Rust-core messages
are translated as described above; diagnostics quoted from providers, tools or
the OS stay in their own language. Some toolkit/native dialog text comes from Qt
or the operating system.
