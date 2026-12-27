# Ranslator: техническое устройство

Технический спутник к [OVERVIEW.ru.md](OVERVIEW.ru.md). Описывает состояние коммита `44bad14`
(ветка `claude/ranslator-design-modes-search-bc7fba`, версия `0.2.0`); всё о словах
(`src/pronounce`, `src/vocab`, `native/words.*`, `native/vocabulary.*`) — ветку
`feat/ultimate-vocab-tts`. Всё, что ниже названо
фактом, взято из кода или документации репозитория со ссылкой; оценки помечены как
**оценка**, а то, что не удалось проверить, — как **не проверено**.

Содержание:

1. [Общая схема](#общая-схема)
2. [Протокол Rust ↔ Qt](#протокол-rust--qt)
3. [Процессы и потоки](#процессы-и-потоки)
4. [Один экземпляр, перезапуск, сигналы](#один-экземпляр-перезапуск-сигналы)
5. [Внешние зависимости](#внешние-зависимости)
6. [Потоки данных по функциям](#потоки-данных-по-функциям)
7. [Где лежат данные](#где-лежат-данные)
8. [Тесты и проверки](#тесты-и-проверки)
9. [Что можно сделать быстрее / лучше](#что-можно-сделать-быстрее--лучше)
10. [Глоссарий](#глоссарий)

## Общая схема

Ranslator — **один процесс** `ranslator`. Это Rust-бинарник, в который статически влинкована
C++/Qt-библиотека `ranslator_ui` ([build.rs](../build.rs) собирает её через CMake и линкует
`libranslator_ui.a` плюс Qt/KDE-библиотеки по списку `link-libraries.txt`, который пишет
[native/CMakeLists.txt](../native/CMakeLists.txt)). `RANSLATOR_CORE_ONLY=1` собирает ядро без
интерфейса (`cfg(core_only)`).

```
┌──────────────────────── процесс ranslator ───────────────────────────┐
│ главный поток: Qt event loop (native/ui.cpp и др.)                    │
│   окна, трей, оверлеи, сочетания, захват экрана, запись микрофона,    │
│   WebEngine-панель                                                    │
│        │ send(JSON) → callback on_ui_event          ▲ ranslator_ui_emit│
│        ▼                                            │ (QueuedConnection)│
│ поток controller (src/controller.rs): mpsc-цикл событий               │
│   настройки, маршрутизация, очереди, отмена, сочетания (счёт нажатий) │
│        │ std::thread::spawn                                           │
│        ▼                                                              │
│ рабочие потоки: перевод, OCR, карточки Snapshot, режимы, история,     │
│   скачивание пакетов, прогрев Ollama, наблюдатели Wayland,            │
│   голос и транскрипция, отправка сохранённых слов                     │
└───────────────────────────────────────────────────────────────────────┘
   внешние процессы: tesseract, spectacle, flatpak-spawn, pw-record/parecord/arecord,
   voxtype/whisper-cli/ffmpeg, CLI-рантаймы (codex, claude, opencode, agy), espeak-ng,
   piper-tts, spd-say, проигрыватель (pw-play и др.), xdg-open, QtWebEngineProcess (сборки с
   WebEngine, начиная с первого поиска)
```

### Что принадлежит Rust-ядру (`src/`)

| Область | Файлы |
| --- | --- |
| Загрузка/валидация/атомарное сохранение настроек (0600), профили провайдеров, сочетания | [config.rs](../src/config.rs) |
| Цикл событий, очереди перевода и OCR, поколения и отмена, счёт нажатий сочетаний, слушатель выделения | [controller.rs](../src/controller.rs), [state.rs](../src/state.rs) |
| Провайдеры, Automatic-цепочка, кэш 32 результатов, блокировки, Ollama keep-alive/прогрев | [provider.rs](../src/provider.rs), [provider/](../src/provider/) |
| Определение языка (whatlang + isolang) | [language.rs](../src/language.rs) |
| OCR через процесс `tesseract` (или Apple Vision через `--vision-ocr`), слияние проходов | [ocr.rs](../src/ocr.rs) |
| Каталог и установка OCR-пакетов с SHA-256 | [packs.rs](../src/packs.rs) |
| Очередь карточек Snapshot (≤ 2 активных, ≤ 32 всего) | [snapshot.rs](../src/snapshot.rs) |
| Режимы: Translate screen, Search area, Dictate | [modes/](../src/modes/) |
| История переводов и поисков, лимиты | [history.rs](../src/history.rs) |
| Словарные карточки | [dictionary.rs](../src/dictionary.rs) |
| Произношение: движки, кэш звуков, транскрипция (IPA), проверка сказанного | [pronounce/](../src/pronounce/) |
| Сохранённые слова: база SQLite, очередь отправки, синхронизация со Study | [vocab/](../src/vocab/) |
| Секреты в отдельных файлах 0600 рядом с `config.json` (`vocabulary-key`, `speech-key`) | [keyfile.rs](../src/keyfile.rs) |
| Запуск внешних программ: лимиты вывода 4 MiB, таймауты, kill группы процессов, мост во Flatpak-хост | [process.rs](../src/process.rs), [host.rs](../src/host.rs), [runtimes.rs](../src/runtimes.rs) |
| Wayland: data-control (PRIMARY/буфер), KWin keystate (модификаторы) | [platform/linux.rs](../src/platform/linux.rs) |
| Очистка брошенных папок со скриншотами | [tempdirs.rs](../src/tempdirs.rs) |
| Очередь запросов списка моделей (≤ 2, только последний важен) | [discovery.rs](../src/discovery.rs) |

### Что принадлежит Qt-интерфейсу (`native/`)

| Область | Файлы |
| --- | --- |
| Главное окно, попап, Snapshot (оверлей, карточки, панель), Settings, трей, регистрация сочетаний, C ABI, единственный экземпляр, перезапуск, сигналы | [ui.cpp](../native/ui.cpp) (≈7300 строк) |
| Общий материал, шрифты, тема, акцент, анимации | [design.cpp](../native/design.cpp), [appearance_linux.cpp](../native/appearance_linux.cpp) |
| Захват: KWin ScreenShot2, Spectacle, X11, выбор монитора, выбор области | [capture.cpp](../native/capture.cpp), [kwin_screenshot.cpp](../native/kwin_screenshot.cpp) |
| Фоновые задачи интерфейса (масштабирование и запись картинок для OCR) | [background.hpp](../native/background.hpp) |
| Порталы: Screenshot, GlobalShortcuts, Background, FileChooser | [portal.cpp](../native/portal.cpp) |
| Диалоги файлов (Open image, сохранение области Search area, модель whisper.cpp): на Linux — портал FileChooser поверх окна-родителя, иначе диалог Qt со своей непрозрачной таблицей стилей (стиль приложения прозрачен) | [file_chooser.cpp](../native/file_chooser.cpp) |
| Сочетания X11 (xcb, XInput) | [x11.cpp](../native/x11.cpp) |
| Компаньон GNOME Shell | [gnome.cpp](../native/gnome.cpp), [integrations/gnome](../integrations/gnome/README.md) |
| AT-SPI / AX выделение | [accessibility.cpp](../native/accessibility.cpp), `accessibility_macos.mm` |
| Позиция попапа (KWin-скрипт, LayerShellQt) | [placement.cpp](../native/placement.cpp) |
| Активация окон (xdg-activation токены) | [activation.cpp](../native/activation.cpp) |
| Запуск программ хоста из бандла (восстановление `PATH`/`LD_LIBRARY_PATH`) | [desktop.cpp](../native/desktop.cpp) |
| Режимы: контракт и маршрутизация | [modes.hpp](../native/modes.hpp), [modes.cpp](../native/modes.cpp) |
| Translate screen и общий `BlockCanvas` | [screen_translate.cpp](../native/screen_translate.cpp) |
| Search area: оверлей, панель результатов, WebEngine (на Linux — встроенный модуль, загружается при первом поиске) | [visual_search.cpp](../native/visual_search.cpp), [search_panel.cpp](../native/search_panel.cpp), [search_view.cpp](../native/search_view.cpp), [search_view_loader.cpp](../native/search_view_loader.cpp) |
| Диктовка: рекордер, пилюля, уровень, тишина, WAV | [dictate.cpp](../native/dictate.cpp) |
| Строка слова (транскрипция, Listen, 0.7×, Say it), кнопка Save, страница Settings → Words | [words.cpp](../native/words.cpp), [vocabulary.cpp](../native/vocabulary.cpp) |
| История, словарь, выбор языка | [history.cpp](../native/history.cpp), [dictionary.cpp](../native/dictionary.cpp), [language_picker.cpp](../native/language_picker.cpp) |
| Перевод интерфейса и сообщений ядра | [i18n.cpp](../native/i18n.cpp), [backend_messages.cpp](../native/backend_messages.cpp), `rust_messages.cpp` (генерируется) |
| Автозапуск | [autostart.cpp](../native/autostart.cpp) |
| macOS-адаптеры | `macos.mm`, `vision_macos.mm`, `accessibility_macos.mm` |

## Протокол Rust ↔ Qt

### C ABI

Три функции ([main.rs](../src/main.rs), [ui.cpp](../native/ui.cpp)):

- `ranslator_ui_run(config_json, callback, background, smoke_path) -> i32` — Rust вызывает её
  из главного потока; она создаёт `QApplication` и крутит event loop до выхода.
- `callback(const char *json)` — Qt → Rust. `send()` в `ui.cpp` сериализует `QJsonObject`,
  Rust-сторона (`on_ui_event`) разбирает JSON и кладёт `Event::Ui` в канал `mpsc` контроллера.
  Буфер «одолжен» только на время вызова.
- `ranslator_ui_emit(const char *json)` — Rust → Qt, из любого потока. Данные копируются и
  доставляются в главный поток через `QMetaObject::invokeMethod(..., Qt::QueuedConnection)`,
  затем проходят `BackendMessages::translate` (перевод строк статуса/ошибок ядра на язык
  интерфейса) и `Window::receive`.

Каждое сообщение — JSON-объект с полем `type`. Стартовый JSON — это сериализованный `Config`
плюс служебные поля `_arguments`, `_restart_after`, `_action`, `_word`, `_image`, `_window`,
`_settings`, `_quit`, `_design_preview`.

### Маршрутизация

- Сообщения `history_*` → `history::handle` (в отдельном потоке).
- Сообщения с префиксом `screen_translate_`, `visual_search_`, `dictate_` → `modes::handle`
  ([modes/mod.rs](../src/modes/mod.rs)); ответы с тем же префиксом получает
  `<Mode>::receive` на стороне Qt ([modes.hpp](../native/modes.hpp)).
- Сообщения `pronounce_*` → `pronounce::handle`, `vocab_*` → `vocab::handle`; ответы получают
  `Words::receive` и `Vocabulary::receive` (через `Modes::receive`,
  [modes.cpp](../native/modes.cpp)). Каждый запрос строки слова несёт номер `id`, который
  возвращается в ответе: опоздавший ответ о прежнем слове отбрасывается.
- Остальное — в большом `match` в `controller::run`.

### Примеры типов сообщений

| Направление | Тип | Смысл |
| --- | --- | --- |
| Qt → Rust | `ready` | интерфейс поднят: определить Automatic (в фоне), прогреть Ollama/Vision, запустить наблюдатель модификаторов KWin |
| Qt → Rust | `shortcut {action}` / `action {action}` | сработало сочетание (считаются 1–3 нажатия) / нажата кнопка или пункт трея |
| Qt → Rust | `translate {text, source, target, request_id}` | перевести текст из окна/попапа |
| Qt → Rust | `selection {text, generation}` | выделение от AT-SPI или X11 (Wayland читает само ядро) |
| Qt → Rust | `ocr {path}` / `ocr_selected {text}` | распознать снимок / перевести выбранные слова Snapshot |
| Qt → Rust | `snapshot_start`, `snapshot_request`, `snapshot_cancel_region`, `snapshot_end` | жизненный цикл карточек Snapshot |
| Qt → Rust | `save_config {config}`, `ui_state {...}` | сохранить настройки / запомнить состояние интерфейса (язык, движок поиска, приветствие) |
| Qt → Rust | `list_models`, `list_runtimes`, `list_packs`, `install_packs`, `cancel_packs` | страница Settings |
| Qt → Rust | `focus {active}`, `translator_shown`, `dismiss_popup`, `cancel`, `quit` | состояние окон |
| Rust → Qt | `translation {text, source, target, provider, notice?, request_id}` / `error` / `busy` | результат перевода |
| Rust → Qt | `selected`, `listening {mode, generation, accessibility}`, `read_selection`, `selection_missing` | выделение |
| Rust → Qt | `capture`, `mode {mode}`, `mode_disabled {mode}`, `show_window`, `translate_clipboard` | запуск действий, принадлежащих интерфейсу |
| Rust → Qt | `ocr {path, words}`, `snapshot_region {session, id, phase, …}` | слова OCR / фазы карточки (`source`, `translation`, `error`) |
| Rust → Qt | `config_saved`, `config_error`, `provider`, `capability`, `models`, `runtimes`, `packs_*` | настройки и диагностика |
| Rust → Qt | `dictionary_entry`, `history_items`, `history_changed`, `history_usage` | словарь, история |
| Rust → Qt | `look_up_word` | открыть попап с полем ввода |
| Qt → Rust | `pronounce_describe {id, text, language}` → `pronounce_described {id, text, language, ipa, speech, reason}` | транскрипция и можно ли произнести |
| Qt → Rust | `pronounce_speak {id, text, language, slow}` → `pronounce_playing {id, slow, phase}` или `pronounce_error {id, reason, text}`; `pronounce_stop` | произнести; новый звук останавливает прежний |
| Qt → Rust | `pronounce_check {id, path, text, language}` → `pronounce_checked {id, verdict, heard, heard_ipa, ipa, parts}` | проверка записи: `match`, `close`, `different`, `unheard` |
| Qt → Rust | `pronounce_engines` → `pronounce_engines {available, active, engines, player, …}`; `pronounce_key {key}` | что умеет говорить; ключ речевого сервера |
| Qt → Rust | `vocab_find`, `vocab_save {id, word}`, `vocab_edit`, `vocab_again`, `vocab_remove`, `vocab_restore` → `vocab_word {id, saved, word_id, …}` или `vocab_error {id, text}` | сохранённое слово |
| Qt → Rust | `vocab_translate {id, term, source, target}` → `vocab_translation` | перевод одного слова из переведённого текста, без записи в историю |
| Qt → Rust | `vocab_complete {word_id, term, source, target}` | слово сохранили раньше, чем пришёл перевод, и окно закрыли: ядро переводит его и дополняет; ответа нет |
| Qt → Rust | `vocab_status`, `vocab_connect {text}`, `vocab_disconnect`, `vocab_sync` → `vocab_connection {connected, address, state, waiting, words, …}` | соединение со Study; само приходит при каждом изменении; ключа в сообщении нет |

Протоколы режимов полностью описаны в [screen-translate.md](design/screen-translate.md#protocol),
[visual-search.md](design/visual-search.md#protocol) и [dictation.md](design/dictation.md#protocol);
сообщения о словах — в начале [pronounce/mod.rs](../src/pronounce/mod.rs) и
[vocab/mod.rs](../src/vocab/mod.rs).

## Процессы и потоки

### Запуск ([main.rs](../src/main.rs))

1. Снимается переменная `RANSLATOR_RESTART_AFTER` (она принадлежит только этому процессу).
2. Разбираются аргументы. `--help`, `--doctor`, `--translate`, `--pronounce`, `--ocr` и (на macOS)
   `--vision-ocr` работают без интерфейса и сразу выходят.
3. `Config::load()`; формируется стартовый JSON.
4. `tempdirs::clean_up_at_startup()` — удаляет брошенные `ranslator-snapshot-XXXXXX`, если
   другой `ranslator` этого пользователя не запущен (проверка по `/proc/*/comm`); пропускается
   во Flatpak и для `--smoke-test`, `--design-preview`, `--quit`.
5. Стартует поток `controller::run` (он сразу активирует историю и применяет её лимиты).
6. Главный поток вызывает `ranslator_ui_run`: `Placement::prepareApplication()`
   (`AA_DontCreateNativeWidgetSiblings`, `AA_ShareOpenGLContexts` в сборках с WebEngine) →
   `QApplication` → `I18n::install` → блокировка единственного экземпляра → обработчики
   сигналов → `Design::initialize()` (стиль Fusion, регистрация встроенных шрифтов) →
   `Window` → `ready` в ядро.
7. После выхода из event loop Rust шлёт себе `quit`, дожидается контроллера и выходит.

### Потоки ядра

| Что | Как | Ограничение |
| --- | --- | --- |
| Цикл контроллера | `mpsc::Receiver`, `recv_timeout` до дедлайна «устоявшегося» выделения (без поллинга) | один поток |
| Перевод (`jobs`) | `Jobs`: поток на запрос, одна ожидающая задача; новая отменяет старую (`generation`) и стартует сразу, не дожидаясь её; ответ отменённой отбрасывается (`Jobs::finish`) | до 3 потоков на провайдера (`TRANSLATION_WORKERS`, считая ещё не ответившие отменённые); новый запрос ждёт, только если все 3 заняты |
| OCR снимка (`ocr_jobs`) | то же, отдельная очередь (процесс Tesseract при отмене убивается) | 1 |
| Карточки Snapshot (`regions`) | `snapshot::Queue` | 2 активных + до 2 закрытых, ещё ждущих ответа; 32 всего |
| Список моделей, поиск рантаймов | `discovery::Queue`; `list_runtimes` — `std::thread::spawn` на запрос | модели: 2 активных, важен только последний |
| Определение Automatic | фоновый поток на `ready`/`save_config` и повторная проверка при переводе в Automatic, если прошлая старше 60 с (`AUTOMATIC_RECHECK`); результат — `Event::Resolved` | одна одновременно; устаревшая (после новых настроек) отбрасывается |
| Режимы | `std::thread::spawn` на запрос; Translate screen — 4 воркера перевода в `thread::scope` и 2 параллельных процесса Tesseract | новая сессия Translate screen отменяет старую |
| История | поток на каждое `history_*` и на `enforce_limits`; запись — в потоке перевода | `Mutex` внутри процесса + `flock` на `history.jsonl.lock`/`searches.jsonl.lock` между процессами (ожидание ≤ 2 с) |
| Голос | рабочий поток: движок пишет звук в файл (слова — в кэш, длинный текст — кусками во временную папку), затем его играет внешний проигрыватель | один звук одновременно; новый останавливает прежний |
| Сохранённые слова | запись в SQLite — до ответа интерфейсу; отправка — в своём фоновом потоке: через 2 с после изменения, раз в 15 минут, при выходе; после ошибки паузы 30 с, 1, 2, 5, 15 минут, час | один запрос одновременно, не больше 100 слов |
| Наблюдатели Wayland | `wl-clipboard-rs` `Watcher` в своём потоке; KWin keystate в своём | — |
| Прогрев Ollama / Vision | отдельный поток, одновременно не больше одного (`AtomicBool`) | — |

Отмена — `Arc<AtomicBool>` (`process::Cancellation`). Внешние процессы запускаются в своей
группе (`process_group(0)`) и при отмене/таймауте убиваются всей группой; вывод ограничен
4 MiB, stderr — 16 КБ ([process.rs](../src/process.rs)). HTTP-запрос `ureq` прервать нельзя:
отмена проверяется между чанками, повторами и шагами цепочки. Ollama отвечает потоком
(`stream: true`), и отмена проверяется между его кусками: отменённый запрос закрывает
соединение, и Ollama перестаёт генерировать. Остальные отменённые HTTP-запросы дорабатывают в
фоне (до своего таймаута), но новый запрос их не ждёт.

### Внешние процессы

| Процесс | Кто запускает | Когда |
| --- | --- | --- |
| `tesseract … stdout --psm 11 -c tessedit_create_tsv=1`, `OMP_THREAD_LIMIT=2` | [ocr.rs](../src/ocr.rs) | каждый OCR; модели подставляются симлинками во временную папку |
| `spectacle --background --new-instance --nonotify --delay 0 --current/--fullscreen/--region --output …` | [capture.cpp](../native/capture.cpp) | снимок области на KDE; текущий монитор и весь стол — только если KWin ScreenShot2 недоступен (во Flatpak — всегда, через `flatpak-spawn --host --watch-bus`) |
| `pw-record`/`parecord`/`arecord` | [dictate.cpp](../native/dictate.cpp) | запись диктовки и **Test microphone** |
| `voxtype`, `whisper-cli`, своя команда, `ffmpeg` | [modes/dictate.rs](../src/modes/dictate.rs) через `host::run` | расшифровка (таймаут 180 с) |
| `codex`, `claude`, `opencode`, `agy`, своя CLI | [runtimes.rs](../src/runtimes.rs) | провайдер `cli` |
| `/bin/sh -c 'command -v …'` | `host::find_programs` | поиск рантаймов и движков диктовки; порядок см. ниже |
| `espeak-ng`, `piper-tts`, `spd-say` | [pronounce/](../src/pronounce/) | Listen и 0.7×; `espeak-ng` — ещё и транскрипция |
| `pw-play`, `paplay`, `aplay`, `ffplay`, `mpv`, на macOS `afplay` | [pronounce/](../src/pronounce/) | проиграть готовый звук; не смог один — играет следующий |
| `xdg-open` (в бандлах) / `QDesktopServices` | [desktop.cpp](../native/desktop.cpp) | открыть ссылку в браузере |
| `ranslator --vision-ocr` (macOS) | [ocr.rs](../src/ocr.rs) | Vision в дочернем процессе, чтобы работали таймаут и отмена |

Какую программу означает имя, одинаково для поиска и запуска ([host.rs](../src/host.rs)):
абсолютный путь из настроек используется как есть (своих установок программ у Ranslator нет);
иначе — первое совпадение в `PATH` сессии, перед которым ставятся недостающие в нём
пользовательские каталоги (`~/.local/bin`, `~/.npm-global/bin`, `~/.bun/bin`, `~/.cargo/bin`,
shims Volta/asdf/mise, Nix, Homebrew, `/usr/local/bin`). Каталог, который `PATH` уже
содержит, остаётся на своём месте. Так `~/.local/bin/voxtype` побеждает `/usr/bin/voxtype`,
как в терминале пользователя; раньше всегда находился `/usr/bin/voxtype`: вспомогательный
`/bin/sh` ставил `/bin` (на Arch это ссылка на `/usr/bin`) первым в `PATH`. Файлы профиля
оболочки не исполняются, версии не сравниваются.

## Один экземпляр, перезапуск, сигналы

### Единственный экземпляр ([ui.cpp](../native/ui.cpp), `instancePath`, `sendToInstance`)

- Блокировка `QLockFile` и сокет `QLocalServer` (`UserAccessOption`) лежат в
  `$XDG_RUNTIME_DIR` и называются `ranslator-<display>.lock` / `.socket`, где `<display>` —
  `WAYLAND_DISPLAY` или `DISPLAY` (очищенный; длиннее 24 символов — 16 hex SHA-256). Так у
  второй графической сессии или тестовой сессии свой экземпляр. Без runtime-каталога —
  временная папка и имя пользователя.
- Второй запуск (`ranslator --snapshot` из настроек сочетаний рабочего стола, пункт меню и
  т.п.) не получает блокировку и отправляет одну строку JSON
  `{_image, _action, _word, _quit, _settings, _window, _activation_token?, _startup_id?}` в сокет
  (3 попытки, ожидание соединения до 1 с), после чего выходит с кодом 0. Токен активации
  пересылается, чтобы работающий экземпляр мог взять фокус на Wayland
  ([activation.hpp](../native/activation.hpp)).

### Перезапуск (Settings → Restart now)

1. Старый процесс сохраняет настройки и запускает новый с теми же аргументами плюс
   `--settings` и `RANSLATOR_RESTART_AFTER=<pid старого>`.
2. Новый процесс (`main.rs` снимает переменную и передаёт `_restart_after`) отправляет
   старому `{"_restarted": true}` и ждёт до 30 с, пока старый PID завершится (опрос
   `/proc/<pid>/stat` каждые 50 мс, зомби считается завершённым), и только потом берёт
   блокировку.
3. Старый, получив `_restarted`, шлёт ядру `quit` и выходит. Если новый не отозвался за 15 с —
   старый остаётся работать и показывает ошибку.

Ожидание выхода старого (а не только сокета) гарантирует, что его захваты сочетаний, иконка в
трее, сессия портала и запись настроек завершены. Покрыто [tests/restart.rs](../tests/restart.rs).
Внутри Flatpak кнопка не предлагается.

### Сигналы

`SIGTERM`, `SIGINT`, `SIGHUP` обрабатываются как **Quit** в трее: обработчик пишет байт в
`socketpair`, `QSocketNotifier` в event loop отправляет ядру `quit` и закрывает приложение.
Сигнал, проигнорированный запустившим (`nohup`), остаётся проигнорированным; второй сигнал во
время выхода завершает процесс сразу. При `quit` ядро останавливает очереди, отменяет
скачивание пакетов и выгружает модели Ollama, которые держались «до выхода» (`keep_alive: 0`).

## Внешние зависимости

Обозначения: **сист.** — берётся из системы; **в пакете** — внутри бандла; **—** — не
используется. «Arch (исходники)» — `scripts/install.sh`/`cargo build`; «AUR» — рецепт
[ranslator-bin](../packaging/aur/ranslator-bin/PKGBUILD), который переупаковывает portable-архив
в `/usr/lib/ranslator`; «Portable/AppImage» — [portable-сборка](../packaging/portable/README.md)
в Ubuntu 22.04; «Flatpak» — обёртка того же AppDir; «macOS» — `scripts/package-macos.sh`.

### Библиотеки, слинкованные с бинарником

| Компонент | Для чего | Arch (исходники) | AUR / Portable / AppImage | Flatpak | macOS | Обяз.? | Если нет |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Qt 6 Widgets, Gui, Core (≥ 6.4) | весь интерфейс | сист. (`qt6-base`) | в пакете, Qt 6.12.0 собирается из исходников ([sources.json](../packaging/portable/sources.json)) | в пакете (тот же AppDir) | Homebrew Qt, `macdeployqt` | да | сборка невозможна |
| Qt Network | только `QLocalServer`/`QLocalSocket` (единственный экземпляр); HTTP идёт через Rust | сист. | в пакете | в пакете | в пакете | да | — |
| Qt DBus | порталы, KWin, KGlobalAccel, AT-SPI, GNOME-компаньон | сист. | в пакете | в пакете | — | да на Linux | — |
| Qt Wayland (плагин платформы) | работа как Wayland-клиент | сист. (`qt6-wayland`), не линкуется | в пакете (плагины `wayland-*`) | в пакете | — | на Wayland | XWayland через `xcb` |
| Qt Svg (плагины `qsvg`, `qsvgicon`) | SVG-иконки (приложение, трей, галочки) | сист. (`qt6-svg`), не линкуется | в пакете | в пакете | в пакете | желательно | **не проверено**: вероятно, пустые иконки |
| Qt WebEngine (Widgets + Core) | панель результатов Search area | опционально (`qt6-webengine`), `RANSLATOR_WEBENGINE` по умолчанию ON; на Linux не линкуется с бинарником: модуль `ranslator_search_view` встроен в него и загружается при первом поиске | **выключен** (`RANSLATOR_WEBENGINE=0`) | выключен | выключен | нет | результаты открываются в браузере |
| Qt Multimedia | альтернативный рекордер диктовки | только с `-DRANSLATOR_QT_MULTIMEDIA=ON` | — | — | — | нет | `pw-record`/`parecord`/`arecord` |
| KF6 GlobalAccel | глобальные сочетания на KDE | сист. (`kglobalaccel`), опционально | в пакете, обязателен для релиза | в пакете | — | нет | X11-захваты, GNOME-компаньон, портал GlobalShortcuts, команды рабочего стола |
| KF6 WindowSystem | размытие/контраст фона от KWin | сист. (`kwindowsystem`), опционально | в пакете, обязателен | в пакете | — | нет | непрозрачный материал |
| LayerShellQt | попап и пилюля диктовки как layer-shell у указателя на Plasma Wayland | сист. (`layer-shell-qt`), ON если найден | **выключен** в portable (`RANSLATOR_REQUIRE_LINUX_INTEGRATIONS` ⇒ OFF) | выключен | — | нет | обычное окно, позицию выбирает KWin |
| xcb, xcb-keysyms, xcb-xinput, xkbcommon | сочетания и модификаторы на X11 | сист., опционально | в пакете, обязательны | в пакете | — | нет | портал/команды |
| Qt accessibility + AT-SPI мост | доступность собственного интерфейса | сист. | обязательны для релиза | в пакете | AX | для релиза | — |
| ICU (через QtCore) | `QCollator` в выборе языка и пр. | сист. | в пакете (`libicudata.so.70` и др., ~35 МБ) | в пакете | Homebrew | да (как собрано) | — |
| OpenSSL `libcrypto` (через QtCore/QtNetwork) | `QT_FEATURE_openssl_linked=ON` в portable Qt; сам интерфейс TLS не использует | сист. | в пакете (~4,5 МБ) | в пакете | — | нет по сути | — |
| Шрифты Inter Variable 4.1 и Noto (CJK, Arabic, Devanagari, Hebrew, Bengali, Thai) | единый вид и глифы для письменностей | **встроены в бинарник** (Qt-ресурсы, [resources.qrc](../native/resources.qrc)) | встроены | встроены | встроены (плюс системные SF/PingFang) | да | — |
| macOS-фреймворки AppKit, ApplicationServices, Carbon, CoreText, ImageIO, ScreenCaptureKit, QuartzCore, ServiceManagement, Vision | адаптеры macOS | — | — | — | сист. | на macOS | — |

### Rust-крейты ([Cargo.toml](../Cargo.toml), всего 256 пакетов в `Cargo.lock`)

| Крейт | Для чего | Примечание |
| --- | --- | --- |
| `ureq` 3.4 (+ `rustls`, `ring`, `webpki-roots`) | весь HTTP: провайдеры, загрузки Search area, пакеты OCR, Ollama | корневые сертификаты встроены (`webpki-roots`), системное хранилище не используется |
| `serde`, `serde_json` | настройки, протокол | — |
| `whatlang` 0.18, `isolang` 2 | определение и коды языков | — |
| `wl-clipboard-rs` 0.9.4, `wayland-client`/`backend`/`scanner` | data-control (PRIMARY/буфер), протокол KWin keystate (вендорный [keystate.xml](../assets/protocols/keystate.xml)) | только Linux |
| `sha2` | проверка OCR-пакетов | — |
| `rusqlite` 0.37 с `bundled` | сохранённые слова ([vocab/](../src/vocab/)) | исходник SQLite 3.50.2 (общественное достояние) компилируется в бинарник; нужен только компилятор C, системный `libsqlite3` не используется |
| `unicode-normalization` 0.1 | одинаковые слова в разном написании — одно слово (NFKC) | MIT или Apache-2.0, таблицы — Unicode-3.0 |
| `getrandom` 0.4, `time` 0.3 | номера слов (UUID); время с миллисекундами в UTC | MIT или Apache-2.0 |
| `tempfile`, `libc`, `anyhow` | временные файлы, getuid/poll, ошибки | — |
| `cmake` (build) | сборка `native/` | — |

### Внешние программы и сервисы (во время работы)

| Компонент | Для чего | Arch (исходники) | AUR / Portable / AppImage | Flatpak | macOS | Обяз.? | Если нет |
| --- | --- | --- | --- | --- | --- | --- | --- |
| Tesseract | OCR | сист. (`tesseract`, на этой машине 5.5.5) | **в пакете**: бинарник из Ubuntu 22.04 (`libtesseract.so.4`, т.е. ветка 4.1) | в пакете | в `.app/Contents/Helpers` (Homebrew) | да для OCR (на macOS по умолчанию Vision) | ошибка «Could not start executable…»; `--doctor` показывает |
| Модель `eng.traineddata` (tessdata_fast) | английский OCR | `~/.local/share/ranslator/tessdata` (install.sh) или `/usr/share/tessdata` | `usr/share/ranslator/tessdata` (`RANSLATOR_TESSDATA`) | `/app/share/ranslator/tessdata` | `Resources/tessdata` | да | — |
| Остальные модели OCR | другие языки | пакеты дистрибутива или Language packs | Language packs в `$XDG_DATA_HOME/ranslator/tessdata` | то же в приватном каталоге | то же | нет | ошибка «OCR model 'xxx' is missing» с подсказкой |
| Spectacle | прямой снимок области на KDE; текущего монитора и всего стола — если KWin ScreenShot2 недоступен | сист., опционально | `optdepends` в AUR; хоста | через `flatpak-spawn --host` | — | нет | портал Screenshot |
| xdg-desktop-portal (Screenshot, GlobalShortcuts, Background, Settings) | снимок, сочетания, автозапуск во Flatpak, тема/акцент | сист. | `optdepends` в AUR | сист. | — | нет | X11-захват, сочетания KDE/X11, Qt-палитра |
| KWin (D-Bus `org.kde.KWin`, Scripting, keystate v5, `org.kde.KWin.ScreenShot2`) | активный монитор, позиция указателя, модификаторные сочетания, снимок текущего монитора и всего стола без Spectacle (не во Flatpak; `RANSLATOR_KWIN_SCREENSHOT=0` выключает) | сист. | сист. | `--talk-name=org.kde.KWin` | — | нет | монитор под курсором, обычное размещение, только обычные аккорды, снимок через Spectacle |
| Wayland data-control (ext/wlr) | чтение PRIMARY, копирование в фоне | композитор | композитор | композитор | — | нет | AT-SPI; при копировании из фона — ошибка с советом |
| AT-SPI (`at-spi2-core`) | выделение без data-control | сист. | `optdepends` | `--talk-name=org.a11y.Bus` | AX | нет | Snapshot |
| GNOME-компаньон | снимки/сочетания/PRIMARY на GNOME | ставится явно | в пакете `install-ranslator-gnome-integration` | — | — | нет | портал + AT-SPI |
| Ollama (`127.0.0.1:11434`) | локальный перевод, Automatic | ставится отдельно | `optdepends` в AUR | доступ к localhost хоста | ставится отдельно | нет | Automatic идёт онлайн |
| `pw-record` / `parecord` / `arecord` | запись диктовки | сист. (PipeWire и т.д.) | хоста | хоста через `flatpak-spawn` | Qt Multimedia — только если собрано | нет | пилюля «Dictation needs setup» |
| Voxtype / `whisper-cli` + ggml-модель / своя команда | распознавание речи | ставится отдельно | хоста | хоста | — | нет | «Dictation needs setup» |
| `ffmpeg` | конвертация нестандартной записи | опционально | хоста | хоста | — | нет | ошибка с советом установить |
| `espeak-ng` | голос и транскрипция | опционально (`espeak-ng`) | хоста | хоста через `flatpak-spawn` | Homebrew | нет | нет транскрипции; говорит другой движок, а без него кнопок Listen нет |
| Piper (`piper-tts`) и голос `*.onnx` | естественный голос | опционально (AUR `piper-tts` или `pipx`) | хоста | хоста; голоса — в `~/.var/app/…/data/piper-voices` | `pipx` | нет | говорит espeak-ng |
| `spd-say` (speech-dispatcher) | запасной голос | опционально | хоста | хоста | — | нет | говорит espeak-ng |
| Проигрыватель: `pw-play`, `paplay`, `aplay`, `ffplay`, `mpv` | Listen | сист. (PipeWire и т.д.) | хоста | хоста | `afplay` | для Listen | Settings → Words называет, чего нет |
| Речевой сервер (`/audio/speech`) | голос с сервера | по желанию | по желанию | `--share=network` | по желанию | нет | — |
| Сервер Study (`/api/vocab/sync`) | слова на других устройствах | по желанию | по желанию | `--share=network` | по желанию | нет | слова остаются на компьютере |
| `flatpak-spawn` | запуск программ хоста из Flatpak | — | — | рантайм, `--talk-name=org.freedesktop.Flatpak` | — | во Flatpak | ошибка о запрещённом доступе |
| CLI-рантаймы (Codex, Claude Code, OpenCode, `agy`) | провайдер `cli` | ставятся отдельно | хоста | хоста | — | нет | провайдер недоступен |
| Онлайн-сервисы | Google, Yandex, MyMemory, DeepL, Lingva, LibreTranslate, Bing/Yandex/Google Lens/TinEye, `raw.githubusercontent.com` (пакеты) | — | — | `--share=network` | — | по выбору | ошибки/цепочка Automatic |

Замечания:

- **LayerShellQt в «нативном» AppImage.** [scripts/package-appimage.sh](../scripts/package-appimage.sh)
  вне контейнера не задаёт `RANSLATOR_REQUIRE_LINUX_INTEGRATIONS`, поэтому по
  [CMakeLists.txt](../native/CMakeLists.txt) LayerShellQt подключится, если найден на машине
  сборки. [USER_GUIDE](USER_GUIDE.md#use) утверждает, что AppImage собирается без него —
  **стоит проверить**, какой артефакт имеется в виду (portable — точно без).
- **AppRun** ([packaging/appimage/AppRun](../packaging/appimage/AppRun)) направляет `PATH`,
  `LD_LIBRARY_PATH`, плагины Qt в бандл и запоминает старые значения как
  `RANSLATOR_HOST_*`; программы хоста (Spectacle, браузер, рекордеры, CLI) запускаются с
  восстановленным окружением ([desktop.cpp](../native/desktop.cpp), [host.rs](../src/host.rs)),
  иначе старый `libsystemd` бандла ломает системный `libmount`.
- **Portable-бандл** проверяется на glibc ≤ 2.35 и не содержит EGL/GLX/Mesa; C++-рантайм
  берётся у хоста ([packaging/portable/README.md](../packaging/portable/README.md)).

## Потоки данных по функциям

Ниже — шаги с файлами. Общее начало для всех действий по сочетанию: на KDE `KGlobalAccel`
вызывает `QAction` → `Window::dispatchShortcut` → `{"type":"shortcut","action":id}` →
`App::shortcut` считает нажатия (`TapCounter`, окно `tap_window_ms`) → `App::action`.
Модификаторные сочетания на KWin приходят напрямую в ядро из `watch_modifiers`
(`Event::Modifier`). Альтернативы: `x11.cpp`, `gnome.cpp`, `portal.cpp` (GlobalShortcuts), или
второй процесс `ranslator --…`.

### Translate selection (Wayland, KDE)

1. `App::action("translate_selection")` → `read_selection()` → поток
   `platform::linux::read_primary()` (data-control, до 2 с).
2. `selection_read {text}` → `App::selected` → `{"type":"selected"}` в интерфейс и
   `jobs.submit(Work::Translation{source:"auto", target: last_target, request_id:"selection-N"})`.
3. Поток перевода: `translate_selection_aware` → `provider::translate_preferring` (если текст уже
   на запомненном целевом языке — правило preferred/fallback) → `translate` → `chain` →
   `cached` → `fetch` у провайдера.
4. Там же: `history::record(origin="selection")`, затем `dictionary::Request::run` (после
   отправки перевода).
5. `Event::Completed` → если поколение актуально, `translation` уходит в интерфейс →
   `Window::receive` показывает попап (или заполняет открытое окно); `Placement` узнаёт
   указатель KWin-скриптом и ставит layer-shell поверхность.

Без data-control ядро отвечает `read_selection_fallback`/`read_selection`, и интерфейс читает
выделение через AT-SPI ([accessibility.cpp](../native/accessibility.cpp)). На X11 интерфейс
слушает `QClipboard::selectionChanged` и шлёт `selection`.

### Translate next selection / Auto translate

`App::arm(Once|Continuous)` создаёт `SelectionWatch` (`wl-clipboard-rs` `Watcher` в отдельном
потоке; первое, уже существующее выделение пропускается). Каждое изменение →
`Event::Selection` → `SelectionState::offer`; цикл контроллера ждёт `recv_timeout` до дедлайна
`selection_delay_ms`; `settle` отдаёт текст → `selected`. Пока фокус у окна Ranslator
(`focus`), выделения игнорируются. Ошибка наблюдателя переключает на AT-SPI.

Ожидание `Once` ограничено `select_timeout_seconds` (5 с по умолчанию, 0 — без ограничения):
`SelectionState::arm_at` запоминает момент начала (перезапуск наблюдателя на другом канале его
сохраняет), `expiry` даёт срок, пока ничего не «устаивается», и цикл просыпается в ближайший из
двух дедлайнов. По истечении `App::expire_wait` делает `arm(Off)` (новое поколение — поздние
события старого наблюдателя отбрасываются) и шлёт `listen_expired {seconds}`. Сообщение
`listening` в режиме `once` несёт `expires_in_ms`; интерфейс ведёт по нему обратный отсчёт в
строке состояния (`QDeadlineTimer`, тик 250 мс), не затирая другие сообщения.

### Snapshot

1. `action("snapshot")` → ядро останавливает слушатель и очереди, шлёт `capture`.
2. `Window::capture` ([ui.cpp](../native/ui.cpp)): `Capture::invocationScreen` (на KDE
   спрашивает `org.kde.KWin.activeOutputName`, 250 мс), прячет свои окна.
3. Снимок. На Plasma Wayland (не во Flatpak) текущий монитор и весь стол снимает KWin
   ([kwin_screenshot.cpp](../native/kwin_screenshot.cpp)): `org.kde.KWin.ScreenShot2`
   `CaptureScreen`/`CaptureWorkspace` пишет сырые пиксели в pipe, который читается в фоновом
   потоке, и картинка собирается без копирования. KWin сам не включает в снимок окна
   Ranslator, поэтому пауза 120 мс на их уход с экрана на этом пути не нужна. При любой
   ошибке — запасной путь; отказ или отсутствие интерфейса запоминаются до выхода. Иначе
   Spectacle (`captureWithSpectacle`, а для выбора области — всегда он) →
   `Capture::waitForImage` смотрит файл сразу и затем каждые 10 мс; PNG готов, когда записан
   его последний чанк `IEND`, другой формат — когда размер не меняется 50 мс. Дальше портал
   (`portal.cpp`), X11 (`grabWindow`), GNOME-компаньон, ScreenCaptureKit.
4. `loadImage` декодирует файл (`QImageReader`) только для Spectacle и портала; снимки в
   памяти (KWin, X11, GNOME, macOS, переход из другого режима) сразу идут в `showImage`.
   Проверка ≤ 120 Мп, разрезка по мониторам (`desktopCrops`), `snapshot_start {session}`, по
   `SnapshotView` на монитор. Картинка для OCR в приватной папке `shots` — копия файла
   Spectacle или BMP, записанный в фоновом потоке (`recognizeLater`); затем `ocr {path}`.
5. Ядро: `ocr_jobs` → `ocr::recognize` → процесс `tesseract` → TSV → слова (уверенность ≥ 20) →
   `{"type":"ocr","words":…}`; интерфейс обводит слова.
6. Выделение слов: одиночный режим → `ocr_selected {text}` → как выделение (попап). Режим
   карточек → `snapshot_request {session, id, text | path+rect+offset, source, target}`; если
   OCR ещё не готов, интерфейс сохраняет вырезку BMP и шлёт её путь.
7. `snapshot::run`: при необходимости OCR вырезки → фаза `source` → `translate_preferring` →
   `history::record(origin="snapshot")` → фаза `translation`. Поздние ответы закрытых
   карточек отбрасываются (`Queue::accepts`).
8. `Esc`/Cancel → `snapshot_end` отменяет всё для сессии.

### Translate screen

1. `action("screen_translate")` → `mode {screen_translate}` → `captureModeAction` → тот же
   захват, но `loadImage` вызывает `Modes::captured("screen_translate", shot, screen)`.
2. Оверлей ([screen_translate.cpp](../native/screen_translate.cpp)) появляется сразу со
   статусом ожидания; `prepareOcrImages` работает в фоновом пуле интерфейса
   ([background.hpp](../native/background.hpp), 2 потока): на экранах 1× увеличение ×2,
   несжатый BMP, плюс второй «тёмный» образ (светлый текст на тёмном → тёмный на белом), если
   такие области есть. Результат, пришедший после закрытия оверлея, смены режима или области,
   отбрасывается, а его файлы удаляются. Замер во вложенном KWin 1600×1000 (медианы): от
   начала захвата до запроса — 60 мс через KWin; было 450 мс со Spectacle и подготовкой в
   главном потоке (см. [пункты 1–4](#1-подготовка-картинок-для-ocr-вне-главного-потока-и-без-сжатия)).
3. `screen_translate_request {session, path, dark_path?, target}` → поток
   ([modes/screen_translate.rs](../src/modes/screen_translate.rs)): `ocr::recognize_passes`
   (два процесса Tesseract параллельно, слияние `merge_passes` по IoU ≥ 0,3 / вложению 60 %) →
   фильтр `plausible` → `group_lines` → `group_blocks` → `screen_translate_blocks` (геометрия
   сразу) → маршрутизация по языку → пакеты `[n]` → 4 воркера → `screen_translate_block` на
   каждый блок → `screen_translate_done {ocr_ms, translate_ms}`.
4. `BlockCanvas` рисует блоки: патч Кунса фона, цвет глифов, подбор кегля, «мерцание»
   ожидания. История не пишется. Последние распознанные блоки кэшируются по пути файла:
   повторный запрос с тем же файлом (например, с другим целевым языком) не запускает OCR
   снова.

### Search area: от сочетания до записи в истории

1. `action("visual_search")` → `mode` → захват → `Modes::captured("visual_search", …)` →
   оверлей ([visual_search.cpp](../native/visual_search.cpp), `Capture::showOnScreen`).
2. Пользователь выделяет область; **Search image**:
   - **Bing/Yandex**: область ≤ 2048 px пишется PNG во временную папку →
     `visual_search_upload {id, path, engine}` → поток в
     [modes/visual_search.rs](../src/modes/visual_search.rs): чтение и **немедленное удаление**
     файла → multipart-POST с браузерным User-Agent, без следования редиректам, таймаут 20 с →
     проверка, что URL на домене движка → `visual_search_url {url}`.
   - **Google Lens/TinEye без панели**: ядро ничего не загружает (`PASTE_ENGINES`), отвечает
     `visual_search_url {paste:true}`; интерфейс копирует картинку в буфер и открывает страницу
     движка в браузере (`Desktop::openUrl`, в бандлах `xdg-open` с окружением хоста).
3. **С панелью** (сборка с WebEngine, `results_in_app`): `SearchPanel::Panel::search` создаёт
   чип и (лениво, при первом поиске) профиль `ranslator-search`
   ([search_view.cpp](../native/search_view.cpp)); на Linux перед этим из памяти загружается
   встроенный модуль WebEngine ([search_view_loader.cpp](../native/search_view_loader.cpp),
   ≈ 33 мс), а если он не загрузился, этот поиск предлагает браузер, а следующие сразу идут
   туда:
   - Bing/Yandex: как выше, затем панель грузит URL результатов;
   - Google Lens: страница WebEngine сама делает `QWebEngineHttpRequest` POST
     `multipart/form-data` с `encoded_image` на `lens.google.com/upload?ep=ccm…`
     ([search_panel.cpp](../native/search_panel.cpp), `lensUpload`); для «свежего» профиля
     сначала открывается `google.com`, чтобы cookie-диалог появился до отправки;
   - TinEye: открывается `tineye.com`, картинка вставляется в `input[type=file]` через
     `DataTransfer` скриптом.
   Каждая стадия под таймаутом 20 с; проба на cookie-диалог/капчу запускается после каждой
   загрузки и каждые 700 мс, пока такой диалог открыт; страница показывается при 60 %
   загрузки. Навигации вне домена движка уходят в браузер
   (`SearchPanel::navigation`, `newWindow`).
4. Когда результаты показаны (или браузерный поток открыл страницу), `SearchPanel::remember()`
   пишет миниатюру ≤ 512 px во временную папку и шлёт
   `history_search {path, engine, url (только Bing/Yandex), session}`.
5. [history.rs](../src/history.rs): картинка перемещается в
   `$XDG_DATA_HOME/ranslator/searches/<id>.png`, строка дописывается в `searches.jsonl`,
   применяются лимиты; если история выключена — картинка удаляется.
6. **Search text**: `visual_search_ocr` → OCR → `visual_search_text {text, url}` → браузер.
   **Translate**: `ScreenTranslate::AreaTranslation` с собственной сессией
   `screen_translate_request` (тот же воркер, что и Translate screen).

### Диктовка

1. Кнопка микрофона/сочетание/трей → `Modes::action("dictate")` ([dictate.cpp](../native/dictate.cpp)).
   Готовность: `dictate_engines` (не чаще раза в минуту, при смене настроек и **Check again**) →
   ядро ищет `voxtype`/`whisper-cli` через `/bin/sh` и ggml-модели в известных папках.
2. Рекордер `QProcess` (`pw-record --raw --rate 16000 --channels 1 --format s16 -`, во Flatpak
   через `flatpak-spawn --host`) → интерфейс читает PCM, считает уровень и тишину, при
   остановке пишет WAV в папку `shots`.
3. `dictate_transcribe {id, path, language}` → поток: выбор движка (`plan`), копирование и
   нормализация в 16 кГц моно WAV в рабочей папке хоста (`host::workspace`; `ffmpeg` для
   прочих форматов) → `host::run` движка → очистка вывода → `dictate_text`.
4. Интерфейс вставляет текст в переводчик и шлёт обычный `translate`, или в попап, или
   `dictate_copy` (копирование через data-control в ядре), или `dictate_translate` →
   `dictate_translation` (история с origin `dictation`).

### Слово: звук, транскрипция, проверка, сохранение

1. `Words::Row` ([words.cpp](../native/words.cpp)) стоит в попапе и под оригиналом в переводчике.
   Как только известен текст, она шлёт `pronounce_describe` и `vocab_find`; при наборе — после
   короткой паузы. Ответы сопоставляются по `id`.
2. **Listen**: `pronounce_speak` → движок (Automatic: голос Piper для языка → espeak-ng →
   speech-dispatcher; сервер — только если выбран) → файл в кэше → проигрыватель хоста. В начале
   файла короткая тишина: проснувшийся звуковой выход съедает первую десятую секунды. `0.7×`
   espeak-ng и Piper произносят медленнее сами; звук с сервера растягивается здесь, без изменения
   высоты.
3. **Say it**: запись одного слова (до паузы или 6 с) → `pronounce_check` → распознаватель диктовки →
   сравнение текста, затем звуков (омофоны равны) → `pronounce_checked`.
4. **Save**: `vocab_save` → строка в `vocabulary.sqlite` и ответ интерфейсу → фоновый поток отправляет
   очередь: `POST …/api/vocab/sync`, до 100 слов, с `cursor` прошлого ответа. Строка очереди живёт,
   пока сервер не ответил именно на неё. Слова из ответа записываются раньше нового `cursor`: сбой
   между ними только повторит запрос. `401` останавливает отправку до нового ключа, очередь остаётся.
   `send_all: true` в ответе значит, что сервер восстановлен из копии: все слова, и удалённые тоже,
   снова встают в очередь целиком и с прежними временами.

### Перевод через провайдера (общая часть)

`provider::translate` ([provider.rs](../src/provider.rs)): проверка размера (≤ 64 KiB) →
`resolve_auto` (для уже разрешённого конфига — просто копия; пока первое фоновое определение
Automatic не закончилось, поток перевода сам смотрит `/api/tags`, ≤ 5 с) → текст без букв возвращается
без запроса → `chain` (Automatic без локальной модели: google → yandex → mymemory, с
пропуском заблокированных 5 мин) → `cached` (32 записи, только машинный перевод) →
`translate_with` → `fetch`:

- Ollama: `POST /api/chat`, системный промпт, `temperature 0.1`, `num_predict 4096`,
  `think:false`, `keep_alive` из настройки, `stream: true` (куски NDJSON склеиваются; отмена —
  между кусками);
- compatible: `POST {base}/chat/completions`;
- Google: form-POST `translate_a/single?client=gtx`, чанки ≤ 4500 символов;
- Yandex: GET эндпоинта Яндекс.Браузера, строки по одной, ≤ 1500 байт исходника;
- DeepL, MyMemory, Lingva, LibreTranslate — по [providers.md](design/providers.md);
- `cli`: процесс через `host::run`, текст на stdin.

Все HTTP-провайдеры (и список моделей, прогрев, выгрузка) идут через один `ureq::Agent`
([provider/http.rs](../src/provider/http.rs)): соединения переиспользуются (простаивающее
живёт 60 с), подключение ≤ 10 с, общий таймаут запроса — из настройки провайдера, без
редиректов. Один повтор через 300 мс для 500/502/503 и разорванного соединения; таймауты не
повторяются.

### Настройки

`save_config {config}` → `Config` валидируется и атомарно сохраняется (0600) → слушатель и
очереди останавливаются, счётчики нажатий сбрасываются → лимиты истории → `config_saved`
(интерфейс перерегистрирует сочетания и применяет тему) → определение Automatic в фоне
(`Event::Resolved` → строка провайдера, прогрев Ollama) → прогрев Vision. Состояние интерфейса (последний целевой язык, недавние языки, движок
поиска, приветствие) сохраняется отдельно сообщением `ui_state`, без перезапуска работы.

## Где лежат данные

| Что | Путь | Права | Когда удаляется |
| --- | --- | --- | --- |
| Настройки | `$XDG_CONFIG_HOME/ranslator/config.json` (`RANSLATOR_CONFIG` переопределяет); во Flatpak — приватный конфиг | 0600, атомарная замена | никогда автоматически; `scripts/uninstall.sh` сохраняет |
| История переводов | `$XDG_DATA_HOME/ranslator/history.jsonl` | 0600 | по лимитам (возраст/количество/объём) при старте, сохранении настроек и каждой новой записи; **Clear all** |
| Поиски по картинке | `$XDG_DATA_HOME/ranslator/searches.jsonl`, `…/searches/<id>.png` (≤ 512 px) | файл 0600, папка 0700 | ≤ 200 поисков, лимиты истории; очистка истории; удаление записи удаляет картинку |
| Блокировки истории между процессами | `…/history.jsonl.lock`, `…/searches.jsonl.lock` (пустые, `flock`) | 0600 | никогда (удалять занятый файл блокировки небезопасно) |
| Сохранённые слова и очередь отправки | `$XDG_DATA_HOME/ranslator/vocabulary.sqlite` | 0600 | вручную; удалённое слово — при запуске через 60 дней, если его удаление уже отправлено |
| Соединение со Study (адрес и ключ) | `vocabulary-key` рядом с `config.json` | 0600 | **Settings → Words → Disconnect** |
| Ключ речевого сервера | `speech-key` рядом с `config.json` | 0600 | когда ключ стёрт в Settings → Words |
| Звуки отдельных слов | `$XDG_CACHE_HOME/ranslator/speech/`, имя файла — хеш | папка 0700, файлы 0600 | самые старые — при превышении размера; можно удалить в любой момент |
| Модели OCR (Language packs) | `$XDG_DATA_HOME/ranslator/tessdata/` (+ `LICENSE`) | обычные | только вручную |
| Профиль WebEngine | `$XDG_DATA_HOME/ranslator/web` (cookies, история, разрешения), `$XDG_CACHE_HOME/ranslator/web` (HTTP-кэш до 64 МБ) | — | **Settings → Modes → Clear search data** |
| Скриншоты, вырезки, OCR-картинки Translate screen, PNG для загрузки, WAV диктовки | `QTemporaryDir` `/tmp/ranslator-snapshot-XXXXXX` (во Flatpak — `$XDG_CACHE_HOME/…/snapshot-XXXXXX`) | 0700 | файлы — сразу после чтения/загрузки/расшифровки; папка — при выходе; брошенные папки — при следующем старте (пустые или не менявшиеся сутки) |
| Временный tessdata-вид | `tempfile::tempdir()` с симлинками моделей на каждый вызов Tesseract | — | после вызова |
| Рабочая папка CLI/диктовки | `tempfile` во `/tmp`; во Flatpak `$XDG_CACHE_HOME/ranslator/runtime/job-*` | — | после задачи |
| KWin-скрипты позиционирования | `/tmp/ranslator-kwin-XXXXXX` | — | при выходе |
| Блокировка и сокет экземпляра | `$XDG_RUNTIME_DIR/ranslator-<display>.lock/.socket` | сокет только для пользователя | при выходе |
| Автозапуск | `$XDG_CONFIG_HOME/autostart/io.github.ranslator.Ranslator.desktop` (нативно/AppImage); Flatpak — через портал Background | — | при выключении переключателя |
| Сочетания на KDE | в KGlobalAccel (`kglobalshortcutsrc`, компонент `ranslator`) | — | управляет KDE |
| В памяти | кэш 32 переводов, список блокировок сервисов, ID сессии Yandex, кэш 64 словарных статей | — | при выходе |

Переводы не кэшируются на диске. Переведённый текст записывается в двух местах: в истории и среди
слов, которые пользователь сохранил сам ([USER_GUIDE](USER_GUIDE.md#configuration-and-maintenance)).

## Тесты и проверки

### `scripts/check-build.sh`

[scripts/check-build.sh](../scripts/check-build.sh) последовательно запускает
(одновременно не больше `RANSLATOR_BUILD_JOBS` компиляторов, и для Rust, и для C++, и столько же
процессов с тестами интерфейса; по умолчанию это половина процессоров, но не больше 6):

1. `scripts/verify-fonts.py` — целостность и лицензии встроенных шрифтов;
2. `scripts/update-translations.py check` и `tests/test_translations.py` — каталоги
   интерфейса; при наличии Qt 6 `lupdate`/`lrelease` — `check --fresh` и тесты загрузчика
   каталогов;
3. `cargo fmt --check`, `cargo clippy --all-targets -D warnings`, `cargo test --all-targets`;
4. CMake с `RANSLATOR_UI_TESTS`, `RANSLATOR_FONT_TESTS`, на Linux также `PORTAL`,
   `ACCESSIBILITY`, `X11`, `GNOME`, `AUTOSTART` тесты; WebEngine по `RANSLATOR_WEBENGINE`;
   `ctest`, а затем `ui_tests` в нескольких процессах
   ([run-ui-tests.py](../scripts/run-ui-tests.py)): у каждого свои каталоги, тест, упавший рядом с
   другими, повторяется один;
5. `cargo build --release` и `--smoke-test` в `QT_QPA_PLATFORM=offscreen`.

Двум копиям репозитория (клонам или worktree) нельзя давать одну `CARGO_TARGET_DIR`: Cargo считает их
одним пакетом и может без пересборки запустить программу, собранную из исходников другой копии.

### Наборы тестов

| Набор | Что | Объём |
| --- | --- | --- |
| Rust unit (в `src/`) | группировка блоков, пакеты `[n]`, очереди, история, WAV, движки диктовки, очистка tmp, голос и транскрипция, база слов и синхронизация и т.д. | ≈ 245 `#[test]` |
| `tests/core.rs` | сочетания, состояние выделения, конфиг | 43 |
| `tests/providers.rs`, `provider_failures.rs` | провайдеры на локальных mock-серверах | 46 + 8 |
| `tests/dictionary.rs`, `visual_search.rs`, `host_runtime.rs`, `history.rs`, `restart.rs` | словарь, загрузки, хост-процессы (и внутри Flatpak), история, перезапуск реальными процессами | 10, 6, 13, 1, 2 |
| `tests/vocab_sync.rs` | сохранение и синхронизация слов «снаружи»: ядро в отдельных процессах против поддельного сервера ([server.rs](../tests/fixtures/vocab/server.rs)), который держит правила контракта и отказывает в том, что он запрещает | 5 проверок самого сервера, 30 сценариев |
| `tests/pronounce_cli.rs` | `--pronounce`, `--look-up`, `--doctor` с поддельными `espeak-ng`, Piper и проигрывателем | 7 |
| `words`, `vocabulary` (`tests/words.cpp`, `tests/vocabulary.cpp`) | строка слова и кнопка Save offscreen, поле ключа в настройках | 34 и 5 |
| `native_interactions` (`tests/ui.cpp`) | взаимодействие виджетов offscreen; также прогон на русском каталоге для узких поверхностей | ≈ 180 слотов |
| `dictation`, `host_programs`, `desktop_appearance`, `screenshot_portal`, `kwin_screenshot` (поддельный KWin ScreenShot2), `search_view_module` (загрузка встроенного модуля WebEngine), `accessible_selection`, `x11_integration`, `shortcut_capture_x11`, `gnome_companion_protocol`, `autostart_registration`, `bundled_font_rendering`, `ui_catalogs` | отдельные исполняемые тесты на приватной D-Bus-сессии, Xvfb, offscreen | 2–23 слота каждый |

Сетевые тесты используют локальные mock-серверы; «живые» тесты (`--ignored`, например
загрузки в Bing/Yandex) запускаются вручную. Интеграционные скрипты для настоящих
окружений (`check-desktop-ui.py` — headless KWin с двумя выходами, `check-multi-snapshot.py`,
`check-wlroots-integration.py`, `check-portable-distros.py`, `check-flatpak-install.py` и др.)
перечислены в [PORTABILITY.md](PORTABILITY.md).

### Инструменты перевода интерфейса

[TRANSLATING.md](TRANSLATING.md): `scripts/update-translations.py` (`update`, `check`,
`compile`), `scripts/extract-rust-messages.py` (генерирует `native/rust_messages.cpp` из
`bail!`/`context`/`json!` ядра, контекст `Messages`), `scripts/fill-translations.py`
(экспорт/импорт недостающих строк в JSON). Каталоги: `translations/ranslator_en.ts` (шаблон),
`ranslator_ru.ts` (1386 сообщений, незавершённых нет). `.qm` встраиваются в бинарник при
сборке (нужен Qt 6 `lrelease`).

## Что можно сделать быстрее / лучше

Таблица — сводка; подробности ниже. Цифры без пометки взяты из репозитория или измерены
мной по файлам без сборки и запуска; **оценки** — это оценки, их надо подтвердить замером
по правилам [AGENT_GUIDE](AGENT_GUIDE.md#measure-optimizations).

Пункты 1–4, 9 и 10 **сделаны**; их цифры — замеры до и после, медианы нескольких запусков
(4–9) во вложенном KWin 6.8.3 (1600×1000, без сети, заглушка Google, журнал шагов
`RANSLATOR_TIMING=1`, release-сборка). Время считается от начала захвата (сочетания) или
запуска процесса; «блок UI» — самый долгий непрерывный блок главного потока за этот путь.
Абсолютные числа на другой машине будут другими, соотношения — ориентир.

| # | Что | Где | Выигрыш: ожидаемый или **измеренный** | Трудоёмкость | Риск |
| --- | --- | --- | --- | --- | --- |
| 1 | **Сделано:** OCR-картинки Translate screen/Search area готовятся в фоне, BMP вместо PNG | `prepareOcrImages`, [screen_translate.cpp](../native/screen_translate.cpp), [background.hpp](../native/background.hpp) | **измерено** (Spectacle): блок UI 133 → 12 мс; оверлей 449 → 321 мс, запрос 450 → 365 мс, готово 651 → 566 мс | низкая–средняя | низкий |
| 2 | **Сделано:** снимки в памяти идут в вид без PNG; картинки для OCR — BMP, в фоне | `showImage`, `loadCapturedImage`, `recognizeLater`, `openSnapshot`, [ui.cpp](../native/ui.cpp) | отдельно не измерено; нужен для пункта 4 (см. там) | низкая | низкий |
| 3 | **Сделано:** файл Spectacle проверяется сразу и каждые 10 мс, PNG готов по чанку `IEND` | `Capture::waitForImage`, [capture.cpp](../native/capture.cpp) | **измерено**: выход Spectacle → файл принят ≈ 98 → 0,2 мс; Snapshot через Spectacle показан 332 → 237 мс | низкая | низкий |
| 4 | **Сделано:** монитор и весь стол снимаются через KWin ScreenShot2, Spectacle — запасной путь | [kwin_screenshot.cpp](../native/kwin_screenshot.cpp), `captureWithKWin` в [ui.cpp](../native/ui.cpp) | **измерено**: запрос → пиксели ≈ 5 мс вместо ≈ 320 мс; Translate screen готово 651 → 261 мс; Snapshot показан 332 → 9 мс | средняя | средний |
| 5 | **Сделано.** Слот перевода ждал завершения устаревшего HTTP-запроса | `Jobs::dispatch`, [controller.rs](../src/controller.rs) | замер: новый перевод за спиной ответа в 3 с — 2,70 с → 0,54–0,66 мс | средняя | средний |
| 6 | **Сделано.** Новый `ureq::Agent` на каждый запрос (нет переиспользования TLS) | [provider/http.rs](../src/provider/http.rs) | **оценка** 1–2 RTT + TLS-рукопожатие на запрос DeepL/MyMemory/LibreTranslate/Lingva/compatible; **не измерено** | низкая | низкий |
| 7 | **Сделано.** Блокирующие вызовы в потоке контроллера | `ready`/`save_config` → `resolve_auto`; `list_runtimes` | замер: от старта до ответа на первый запрос при зависшем Ollama 5,12 с → 0,27 мс | низкая | низкий |
| 8 | OCR: процесс и загрузка модели на каждый вызов, 2 потока OpenMP | [ocr.rs](../src/ocr.rs) | полоски с перекрытием параллельно: **оценка** в разы на многоядерных; libtesseract: **оценка** −50…200 мс/вызов | средняя–высокая | средний |
| 9 | **Сделано:** WebEngine — модуль, встроенный в бинарник и загружаемый при первом поиске | [CMakeLists.txt](../native/CMakeLists.txt), [search_view_loader.cpp](../native/search_view_loader.cpp), [embed_module.cmake](../native/embed_module.cmake) | **измерено**: запуск → готов 105,5 → 82,5 мс; простой: RSS 176 → 135 МБ, PSS 101,7 → 82,2 МБ; первый поиск +12 мс | средняя | средний |
| 10 | **Сделано:** через минуту, когда панель никто не видит, остаётся только страница текущего результата | `idleRelease`, [search_panel.cpp](../native/search_panel.cpp) | **измерено** на заглушке Google: после 3 поисков 7 → 4 процесса, PSS 717 → 690 МБ; на настоящих страницах больше | низкая | низкий–средний |
| 11 | Встроенные шрифты (22,6 МБ) регистрируются целиком при старте | `Design::initialize`, [design.cpp](../native/design.cpp) | **оценка** до ~20 МБ RSS и время старта; бинарник −19,5 МБ, если CJK вынести файлом | низкая–средняя | низкий |
| 12 | Вторичный запуск (`ranslator --snapshot`) поднимает почти всё приложение | [main.rs](../src/main.rs), `ranslator_ui_run` | **оценка** десятки мс на сочетание через команду (гонка истории уже закрыта `flock`) | средняя | низкий–средний |
| 13 | Размер portable-бандла: ICU, OpenSSL, libarchive | [build-dependencies.py](../packaging/portable/build-dependencies.py) | −4,5 МБ (OpenSSL), до −35 МБ (ICU), ~−3 МБ (libarchive+libxml2) из 100 МБ `usr/lib` | средняя | средний (ICU) |
| 14 | История перечитывается и парсится дважды на каждый перевод | `Store::record` + `enforce`, [history.rs](../src/history.rs) | мс на запись; меньше I/O при наборе | низкая | низкий |
| 15 | **Сделано частично.** Automatic определялся только при старте/сохранении | `App::recheck`, [controller.rs](../src/controller.rs) | приватность и задержка, а не скорость | низкая | низкий |

### 1. Подготовка картинок для OCR вне главного потока и без сжатия

**Было.** `writeOcrImages` синхронно масштабировал область ×2 (на экранах 1×), считал «тёмный»
проход и писал два PNG прямо в event loop: рабочих потоков в `native/` не было. Замер из
[screen-translate.md](design/screen-translate.md#measurements-x86-64-32-hardware-threads-arch-linux-tesseract-555-engdeurus-debug-build):
230–320 мс «capture → request».
**Сделано.** `prepareOcrImages` выполняется в маленьком пуле интерфейса
([background.hpp](../native/background.hpp): `Background::run`, 2 потока, результат
возвращается в главный поток). Оверлей открывается сразу со статусом ожидания. Каждая
подготовка несёт свой номер: результат для закрытого оверлея, сменившегося режима или другой
области отбрасывается, а его файлы удаляются. Картинки пишутся несжатым BMP: Tesseract читает
те же пиксели (TSV на тестовых картинках совпал полностью), а запись и чтение намного быстрее
PNG.
**Замер** (Translate screen через Spectacle, медианы 7–8 запусков): захват → оверлей
449 → 321 мс, → запрос 450 → 365 мс, → готово 651 → 566 мс; самый долгий блок UI
133 → 12 мс.
**Риск** низкий: BMP крупнее PNG (кадр 4K — около 25 МБ на файл, арифметика), пока идёт OCR,
на tmpfs. Тест `screen_translate_prepares_its_images_off_the_interface_thread` в
`tests/ui.cpp`.

### 2. Лишние PNG в цепочке снимка

**Было** ([ui.cpp](../native/ui.cpp)): `loadCapturedImage` *кодировал* снимок в памяти (X11,
GNOME, macOS) в PNG только чтобы `loadImage` тут же его *декодировал*; `openSnapshot` (переход
из другого режима) снова кодировал весь кадр в PNG; вырезки карточек до готовности OCR
кодировались в PNG в главном потоке.
**Сделано.** Снимок в памяти (KWin, X11, GNOME, macOS, переход из другого режима) сразу идёт
в `showImage`; `loadImage` декодирует только файлы (Spectacle, портал). Картинка для OCR
Snapshot — BMP, записанный в фоне (`recognizeLater`; файл Spectacle по-прежнему просто
копируется), вырезки карточек — тоже BMP.
**Замер.** Отдельно не измерялся: главное здесь то, что снимок KWin (пункт 4) не проходит через
PNG; вместе с ним Snapshot показан через 9 мс вместо 332 мс. Тест
`snapshot_writes_its_text_recognition_image_off_the_interface_thread`.
**Риск** низкий.

### 3. Ожидание файла Spectacle

**Было.** `waitForImage` проверял файл раз в 50 мс и считал его готовым, только когда размер
*дважды подряд* не изменился: даже если Spectacle уже вышел и файл полон, +50–100 мс.
**Сделано.** Первая проверка — сразу (а запускается ожидание при выходе Spectacle), дальше
каждые 10 мс. PNG готов, как только заканчивается чанком `IEND` (Spectacle к выходу его уже
записал); другой формат — когда размер не меняется 50 мс; заголовок по-прежнему проверяет
`QImageReader`. Событий файловой системы не понадобилось: ожидание и так укладывается в первую
проверку.
**Замер** (Snapshot через Spectacle, `RANSLATOR_KWIN_SCREENSHOT=0`, медианы 8 запусков): выход
Spectacle → файл принят ≈ 98 → 0,2 мс; снимок показан 332 → 237 мс, слова обведены
432 → 336 мс.
**Риск** низкий. Тест `wait_for_image` проверяет, что недописанный PNG ждёт, а готовый файл
берётся с первой проверки.

### 4. Снимок без запуска Spectacle

**Было.** Каждый снимок на KDE запускал `spectacle --new-instance` (полноценное
KDE-приложение, ≈ 220 мс до готового PNG во вложенном KWin), который кодировал PNG, после чего
Ranslator его декодировал. Перед захватом, если окна Ranslator были видны, — ещё 120 мс, чтобы
они ушли с экрана.
**Сделано** ([kwin_screenshot.cpp](../native/kwin_screenshot.cpp), `captureWithKWin` в
[ui.cpp](../native/ui.cpp)). На Plasma Wayland вне Flatpak текущий монитор
(`CaptureScreen` по имени выхода, без имени — `CaptureActiveScreen`) и весь стол
(`CaptureWorkspace`) снимает `org.kde.KWin.ScreenShot2`: Ranslator передаёт конец pipe, KWin
пишет в него сырые пиксели и отвечает форматом и размером. Pipe читается в фоновом потоке
одновременно с вызовом (иначе вызов и запись ждут друг друга), картинка собирается из буфера
без копирования. KWin по умолчанию (`hide-caller-windows`) не включает в снимок окна
вызывающего процесса, поэтому 120 мс ожидания на этом пути нет; проверено снимком — окна
переводчика в кадре нет. Выбор области остаётся за Spectacle. Ошибка, тишина 4 с или неверный
ответ → Spectacle или портал (после 120 мс, если окна были видны); отказ доступа или отсутствие
интерфейса запоминаются до выхода. `RANSLATOR_KWIN_SCREENSHOT=0` выключает путь. В KWin 6.8.3
интерфейс доступен без `X-KDE-DBUS-Restricted-Interfaces`; где KWin откажет, сработает
запасной путь.
**Замер** (медианы 6–9 запусков): запрос → пиксели ≈ 5 мс вместо ≈ 220 мс Spectacle и ≈ 100 мс
ожидания файла. Translate screen: оверлей 321 → 9 мс, запрос 365 → 60 мс, готово
566 → 261 мс (до пунктов 1–4: 449, 450, 651 мс). С открытым окном переводчика: оверлей
597 → 10 мс, готово 811 → 261 мс. Snapshot: показан 332 → 9 мс, слова обведены 432 → 114 мс.
Режим «весь стол» и Search area проверены вручную во вложенном KWin.
**Риск** средний: другие версии KWin могут ограничить доступ или изменить формат ответа
(неизвестный формат → запасной путь). Тест `kwin_screenshot` на поддельном KWin: разбор ответа,
отказ, молчание, поздняя запись, короткие данные.

### 5. Устаревший HTTP-запрос держит слот перевода

**Что.** `Jobs::submit` отменяет текущую задачу, но `dispatch` не стартует новую, пока
`active` не сбросит `Event::Completed` — то есть пока поток старого запроса *не закончится*.
HTTP-вызов `ureq` прервать нельзя (отмена проверяется только между чанками), поэтому при
«переводе по мере набора» с медленным провайдером (LLM — секунды, в худшем случае таймаут
90 с) новая версия текста ждёт ответа на старую, которую всё равно выбросят. То же для
карточек Snapshot: [USER_GUIDE](USER_GUIDE.md#use) прямо говорит, что отправленный HTTP-запрос
держит слот до завершения или таймаута. **Как.** Для HTTP-провайдеров освобождать слот сразу
при отмене (результат и так отсекается по `generation`), ограничив число «висящих» потоков
(например, 2). **Выигрыш.** Задержка набора перестаёт зависеть от длины предыдущего ответа.
**Трудоёмкость** средняя. **Риск** средний: параллельные запросы к одному сервису (квоты,
очередь Ollama — она обрабатывает запросы последовательно, так что для локальной модели
выигрыш меньше).

**Сделано.** Каждый запрос — свой поток; `submit` отменяет прежний и стартует новый сразу,
`Jobs::finish` выбрасывает ответ отменённого. На провайдера — не больше 3 потоков
(`TRANSLATION_WORKERS`), считая ещё не ответившие отменённые; четвёртый запрос ждёт
ответа одного из них (строка статуса «Waiting for previous request to stop…»). Ollama
теперь отвечает потоком, и отменённый запрос закрывает соединение между кусками — Ollama
перестаёт генерировать, и следующая версия текста не стоит в его очереди. Карточки Snapshot:
закрытая карточка больше не занимает один из 2 слотов, но вместе с работающими допускается
не больше 2 закрытых, ещё ждущих ответа. Порядок цепочки Automatic и тексты статуса не
менялись. **Замер** (`measure_a_new_translation_behind_a_slow_one` в
[controller.rs](../src/controller.rs), `cargo test --release`, core-only, AMD Ryzen 9 9950X,
Arch, ядро 7.3): локальный LibreTranslate-сервер отвечает на первый запрос через 3 с, второй
приходит через 0,3 с после первого; время от второго `submit` до показа его перевода — до:
2,70 с (3 прогона, разброс < 1 мс), после: 0,54–0,66 мс. Тесты: зависающий сервер
(`a_new_translation_does_not_wait_for_a_replaced_hanging_request`), предел на провайдера,
Ollama, обслуживающий один запрос за раз, карточки Snapshot.

### 6. Переиспользование HTTP-соединений

**Что.** `fetch` создаёт `agent(timeout)` на каждый запрос; у Google и Yandex уже есть
статические агенты «чтобы переиспользовать TLS-соединение» (комментарий в
[google.rs](../src/provider/google.rs)), а у DeepL, MyMemory, LibreTranslate, Lingva и
OpenAI-совместимых API — нет. Каждый запрос — новое TCP+TLS-рукопожатие.
**Как.** Один статический `ureq::Agent` (или по одному на провайдера) с таймаутом на запрос,
как сделано для Google. **Выигрыш.** **Оценка**: 1–2 RTT + рукопожатие TLS на запрос
(десятки–сотни мс для удалённых серверов), заметно при наборе текста и в Translate screen.
**Трудоёмкость/риск** низкие (Ollama на localhost почти не выиграет).

**Сделано.** Один `ureq::Agent` на всё приложение ([provider/http.rs](../src/provider/http.rs)):
все провайдеры, список моделей, прогрев и выгрузка Ollama; простаивающее соединение живёт
60 с, подключение ≤ 10 с, общий таймаут — из настройки на каждый запрос, редиректы
выключены (как было). Выигрыш на удалённых серверах **не измерен**: тесты не ходят во
внешнюю сеть.

### 7. Не блокировать поток контроллера

**Что.** На `ready` и `save_config` вызывается `provider::resolve_auto`, который синхронно
делает `GET 127.0.0.1:11434/api/tags` с таймаутом 5 с. `list_runtimes` синхронно запускает
`/bin/sh` (таймаут 4 с; во Flatpak — через `flatpak-spawn`). Пока они идут, контроллер не
обрабатывает сочетания и сообщения. Обычно это миллисекунды (порт закрыт → отказ
мгновенный), но зависший или стартующий Ollama даёт до 5 с «глухого» приложения.
**Как.** Выполнять в потоке и присылать результат событием, как уже сделано для
`list_models`. **Трудоёмкость/риск** низкие.

**Сделано.** `ready` и `save_config` запускают определение Automatic в фоне
(`App::detect`); результат приходит `Event::Resolved` и применяется, как при сохранении
настроек (строка провайдера, прогрев), если настройки с тех пор не сменились. Пока первое
определение идёт, Automatic не уходит онлайн «на всякий случай»: поток перевода сам
проверяет Ollama (≤ 5 с), и текст уходит в сеть, только если локальной модели нет.
`list_runtimes` работает в своём потоке. **Замер** (`measure_launch_until_the_controller_answers_its_first_request`,
та же машина и сборка, 5 прогонов): от старта контроллера через `ready` до ответа на первый
запрос интерфейса (`ui_state`) при Ollama, который принимает соединение и молчит, — до:
5,12 с (медиана), после: 0,27 мс; при закрытом порте — 0,27 мс и до, и после.

### 8. OCR

**Что** ([ocr.rs](../src/ocr.rs)): каждый вызов — новый процесс `tesseract`, загрузка моделей,
`OMP_THREAD_LIMIT=2`; полный экран 1920×1080 — 0,33 с (1×) / 0,48 с (2×) на машине разработки
([screen-translate.md](design/screen-translate.md)); прогрев есть только для Apple Vision.
**Варианты.**
- *Параллельные полосы.* Резать кадр на горизонтальные полосы с перекрытием и распознавать
  несколькими процессами; дубликаты на стыках убирать уже существующей `merge_passes`/
  `same_place`. **Оценка**: на 32-поточной машине разработки — кратное сокращение времени
  OCR полного экрана; риск — разрезанные строки в зоне стыка (нужно перекрытие не меньше
  высоты строки).
- *libtesseract в процессе* с тёплым `TessBaseAPI` на набор языков. **Оценка** −50…200 мс на
  вызов (сильнее для нескольких языков); минусы — новая линкуемая зависимость и потеря
  изоляции падений.
- Дешёвое: прочитать файлы моделей при старте (прогрев page cache) — помогает только при
  холодном диске.

### 9. Ленивая загрузка Qt WebEngine

**Было.** В сборках из исходников `Qt6::WebEngineWidgets/Core` линковались в основной
бинарник, поэтому динамический загрузчик отображал и релоцировал `libQt6WebEngineCore` при
*каждом* старте, хотя профиль и представления создаются только при первом поиске
([visual-search.md](design/visual-search.md#results-in-the-overlay)). На этой машине
`libQt6WebEngineCore.so.6.140.0` — 204 МБ на диске, плюс 15 МБ `/usr/share/qt6/resources`.
**Сделано.** На Linux `search_view.cpp` собирается отдельным модулем `ranslator_search_view`
(`MODULE`, скрытые символы, `-z defs`; наружу — одна функция `ranslator_search_view_install`,
[search_view.hpp](../native/search_view.hpp)). Его байты встраиваются в исполняемый файл
([embed_module.cmake](../native/embed_module.cmake), `.incbin`, ≈ 250 КБ), так что ставить
рядом ничего не нужно и модуль всегда соответствует бинарнику; бандлы и пакеты не меняются (там
WebEngine выключен). При первом поиске
[search_view_loader.cpp](../native/search_view_loader.cpp) пишет его в анонимный файл в памяти
(`memfd_create`) и загружает `QLibrary` по `/proc/self/fd/N`; модуль получает от Ranslator
User-Agent, `Accept-Language` и язык интерфейса через таблицу функций. **Clear search data** до
первого поиска просто удаляет файлы, не загружая WebEngine. Если модуль не загрузился
(например, `qt6-webengine` удалили после сборки), этот поиск предлагает открыть браузер, а
следующие сразу идут туда. `AA_ShareOpenGLContexts` по-прежнему выставляется до `QApplication`
в сборках с WebEngine: WebEngine, загруженный после создания приложения, требует его заранее. На других ОС
WebEngine линкуется как раньше.
**Замер** (медианы 8 чередующихся запусков; процесс без дочерних): запуск → готов
105,5 → 82,5 мс; в простое RSS 176 → 135 МБ, PSS 101,7 → 82,2 МБ; в `DT_NEEDED` бинарника
WebEngine больше нет. Первый поиск на заглушке Google (до показа результатов, медианы 4 запусков
со свежим процессом): 535 → 547 мс (+12 мс), из них загрузка модуля — 33 мс с блоком UI ≈ 30 мс;
самый долгий блок UI за первый поиск 354 → 393 мс. Память после поиска та же (≈ 687 МБ PSS
вместе с процессами WebEngine).
**Риск** средний: загрузка из `memfd` — только Linux; если она не удалась, результаты уходят в
браузер, а в журнал пишется причина. Тест `search_view_module`: до первого вида WebEngine не
загружен (по `/proc/self/maps`), очистка данных работает без него и через модуль.

### 10. Память после поиска в панели

**Было.** После первого поиска профиль WebEngine живёт до выхода (так задумано), а это
процессы Chromium (GPU, сеть, рендереры). Когда ссылка уходит в браузер, оверлей
«отходит в сторону» и **скрытым** держит кадр экрана в полном разрешении и до 4 живых
страниц, пока не начнут новый Search area ([visual_search.cpp](../native/visual_search.cpp),
`stepAside`/`conceal`; `livePages` в [search_panel.hpp](../native/search_panel.hpp)).
**Сделано.** Когда панель скрыта (закрыта или её оверлей отошёл в сторону), запускается таймер
`SearchPanel::idleRelease` (60 с); по нему страницы всех результатов, кроме текущего,
освобождаются (`dropView`), как при вытеснении сверх `livePages`. Показ панели таймер
останавливает. Текущая страница остаётся, так что возврат к последнему результату — без
повторной загрузки; к старому чипу — загрузка заново (для Google Lens/TinEye это повторная
отправка картинки). Профиль и кадр экрана не тронуты.
**Замер** (заглушка Google, 3 поиска в одном оверлее): 7 процессов WebEngine, PSS всего дерева
717 МБ; через 67 с после закрытия панели — 4 процесса, 690 МБ (−27,5 МБ PSS, ушли 3
рендерера; сумма RSS −634 МБ, но она многократно считает общие страницы). Страницы заглушки
крошечные, на настоящих Google/Yandex выигрыш больше.
**Риск** низкий–средний: повторные загрузки и, возможно, капчи при возврате к старому чипу
после минуты простоя. Тесты `search_panel_keeps_only_the_current_page_while_nobody_sees_it` и
`search_panel_without_a_web_view_points_to_the_browser`.

### 11. Встроенные шрифты

**Что.** В [resources.qrc](../native/resources.qrc) встроены Inter (0,88 МБ) и Noto (21,8 МБ, из
них `NotoSansCJK-Regular.ttc` — 19,5 МБ); все регистрируются `addApplicationFont` в
`Design::initialize()` при старте. CJK-коллекция сжимается gzip лишь до 79 % (измерено), что
выше порога `rcc` (70 %), — и в установленном бинарнике 0.2 её имена шрифтов видны открытым
текстом, т.е. она лежит несжатой. Насколько я знаю реализацию Qt, шрифт из ресурса читается
в `QByteArray` целиком — **оценка** ~20 МБ кучи и время на разбор всех начертаний коллекции
при каждом старте (проверить `heaptrack`). **Как.** Регистрировать CJK (и другие письменности)
лениво — когда целевой язык или текст требует их; или ставить шрифты файлами в
`share/ranslator/fonts` и отдавать путь (Qt/fontconfig сможет отображать файл); на Arch чаще
всего уже есть системный `noto-fonts-cjk`. **Выигрыш** **оценка** до ~20 МБ RSS, бинарник
−19,5 МБ (общий размер пакета тот же). **Риск** низкий: тест `bundled_font_rendering`
уже проверяет отрисовку.

### 12. Быстрый путь для вторичного запуска

**Что.** `ranslator --snapshot` из сочетаний GNOME/других окружений: [main.rs](../src/main.rs)
загружает конфиг, сканирует `/proc` (`tempdirs::other_instance_running`), **запускает
контроллер** (а тот — `history::activate` и `enforce_limits` в потоке), затем
`ranslator_ui_run` создаёт `QApplication` (подключение к Wayland) и ставит перевод
интерфейса — и только потом обнаруживает занятую блокировку и пересылает строку в сокет.
Кроме лишней работы, вторичный процесс может применить лимиты к `history.jsonl`
одновременно с основным: `Mutex` истории работает только внутри процесса.
**Как.** До старта контроллера и `QApplication` попробовать подключиться к сокету
экземпляра (путь вычисляется так же, как `instancePath`) и, если он отвечает, переслать
команду и выйти; не активировать историю во вторичном процессе. **Выигрыш** **оценка**
десятки мс на нажатие + устранение гонки. **Трудоёмкость** средняя (логику пути и токенов
активации придётся держать в одном месте). **Риск** низкий–средний.

**Гонка истории закрыта отдельно.** Чтение-изменение-запись `history.jsonl` и
`searches.jsonl` (запись, звёздочка, удаление, лимиты) держит, кроме `Mutex`, `flock` на
`history.jsonl.lock`/`searches.jsonl.lock` рядом с ними, в том же порядке, что и `Mutex`
(сначала переводы, потом поиски). Ожидание ограничено 2 с: остановленный процесс не задержит
перевод (запись идёт до показа результата); после этого действует только `Mutex`. Тест —
два `Store` на одном файле (отдельные дескрипторы ведут себя как разные процессы): без
`flock` из 151 записи оставались 2–4, с ним — все. Быстрый путь (лишняя работа вторичного
процесса) не сделан.

### 13. Размер переносимого бандла

Измерено на установленной 0.2 (`~/.local/opt/ranslator`, распакованный portable): 139 МБ,
из них `usr/lib` — 100 МБ (78 библиотек), бинарник `ranslator` — 28,4 МБ (включая ~22 МБ
шрифтов), `usr/share` — 9,2 МБ. Крупнейшие: `libicudata.so.70` 28,8 МБ (+ `libicui18n` 3,8 и
`libicuuc` 2,2 МБ), `libQt6Gui` 11,9, `libQt6Widgets` 9,9, `libQt6Core` 8,5, `libcrypto.so.3`
4,5, `libtesseract.so.4` 3,3, `liblept` 2,8 МБ. По `readelf -d`: ICU и `libcrypto` нужны
`libQt6Core`/`libQt6Network`; `libarchive` → `libxml2` тянет Tesseract.
**Варианты.** (а) Собрать portable Qt без OpenSSL (`QT_FEATURE_openssl_linked=OFF`) — интерфейс
не использует TLS (сетевые запросы идут через Rust/rustls; Qt Network нужен только для
локального сокета): −4,5 МБ, риск низкий. (б) Qt без ICU: до −35 МБ, но `QCollator` в
[language_picker.cpp](../native/language_picker.cpp) перейдёт на сортировку libc — риск
средний, нужна проверка порядка языков. (в) Tesseract без `libarchive` (своя сборка) — ~−3 МБ.

### 14. История: меньше перечитываний

**Что.** `Store::record` читает и парсит весь `history.jsonl` (до 2 МБ, до 5000 записей), а
затем `enforce` перечитывает и его, и `searches.jsonl` и делает `stat` до 200 картинок — на
каждый успешный перевод. При наборе текста запись ещё и переписывает файл целиком
(слияние «уточняющих» записей). **Как.** Держать в памяти счётчики размера/количества и
последнюю запись; полный `enforce` — только при превышении лимита или по таймеру.
**Выигрыш** миллисекунды и меньше записи на SSD; приоритет низкий.

### 15. Автоматический режим, который замечает Ollama

**Что.** `resolve_auto` вызывается только на `ready` и `save_config`. Запущенный позже Ollama
не будет использован (текст продолжит уходить онлайн), а остановленный — даст ошибки.
**Как.** Переопределять Automatic при `translator_shown` и после ошибки соединения с
Ollama (в фоне, см. п. 7), сообщать о смене движка в строке статуса. **Выигрыш** —
приватность и предсказуемость. **Риск** низкий.

**Сделано частично.** Когда в Automatic начинается перевод (окно, выделение, Snapshot,
Translate screen, диктовка) или открывается переводчик, а прошлая проверка старше 60 с
(`AUTOMATIC_RECHECK`), Ollama проверяется снова в фоне; сам перевод не ждёт. Найденная
локальная модель применяется: обновляется строка провайдера, модель прогревается. Обратно —
с локальной модели в онлайн — повторная проверка не переключает никогда: текст, который
должен был остаться на устройстве, сам в сеть не уходит; остановленный Ollama, как и раньше,
даёт ошибку, а онлайн-цепочка выбирается при старте или сохранении настроек. Отдельного
сообщения о смене движка в строке статуса нет, переопределения после ошибки соединения —
тоже.

### Упрощения кода

- [ui.cpp](../native/ui.cpp) — ≈ 7300 строк: Snapshot (`SnapshotView`, `SnapshotCard`,
  панель), `QuickPopup`, `SettingsDialog`/страницы и `Window` в одном файле. Разделение по
  файлам, как уже сделано для режимов, упростит ревью и сборку.
- `modes.visual_search.results_size` и ответ `visual_search_ocr` с `purpose: translate` остались
  от 0.2 и больше не используются ([visual-search.md](design/visual-search.md#options-modesvisual_search)).
- В [modes/visual_search.rs](../src/modes/visual_search.rs) своя реализация base64, хотя крейт
  `base64` уже есть в дереве зависимостей (через `ureq`).
- Профиль релиза `opt-level = "s"` оптимизирует размер; горячие пути ядра в основном во внешних
  процессах (Tesseract, HTTP), так что менять это без замера смысла нет.

## Глоссарий

| Имя | Значение |
| --- | --- |
| `translate_selection`, `once`, `continuous` | действия: перевести текущее выделение / следующее выделение (Translate next selection) / Auto translate; `ListenMode::{Off, Once, Continuous}` в [state.rs](../src/state.rs) |
| `snapshot`, `show_window`, `translate_clipboard` | действия: Snapshot, показать/скрыть переводчик, перевести буфер |
| `look_up_word` | действие: попап с полем ввода (Look up a word); `request_id` таких переводов начинается с `lookup-` |
| `screen_translate`, `visual_search`, `dictate` | id режимов (`modes::IDS`): Translate screen, Search area, Dictate; префиксы их сообщений и ключи `modes.*` |
| `auto`, `ollama`, `compatible`, `google`, `yandex`, `deepl`, `lingva`, `libretranslate`, `mymemory`, `cli` | id провайдеров (`provider::PROVIDERS`) |
| `resolved` | копия конфига, где `auto` заменён реальным провайдером (`resolve_auto`); флаг `automatic` разрешает онлайн-цепочку |
| `AUTOMATIC_ONLINE` | цепочка `google → yandex → mymemory` |
| `BLOCK_PAUSE` | 5 минут пропуска сервиса, заблокировавшего сеть |
| `request_id` | `selection-N`, `dictate-…`, прочее → источник записи в истории (`selection`, `dictation`, `window`; у карточек — `snapshot`) |
| `generation` | номер поколения задачи/слушателя; устаревшие ответы отбрасываются |
| `session` | id сессии Snapshot / Translate screen / набора результатов Search area |
| `PASTE_ENGINES` | `google`, `tineye`: вне панели изображение не загружается ядром, пользователь вставляет его сам |
| `livePages` / `maxResults` / `stageTimeout` | 4 живые страницы / 50 чипов / 20 с на стадию в панели результатов |
| `preferred_language`, `fallback_language` | правило цели: текст на предпочтительном языке переводится на запасной |
| `last_target`, `recent_targets` | целевой язык, выбранный вручную, и чипы недавних языков (`ui_state`) |
| `popup_mode`, `translate_as_you_type` | компактный попап вместо окна; перевод по мере набора |
| `selection_delay_ms`, `tap_window_ms`, `watch_clipboard` | пауза «устоявшегося» выделения (500), окно многократного нажатия (450), следить и за буфером |
| `select_timeout_seconds` | сколько Translate next selection ждёт выделения (5 с; 0 — без ограничения, не больше 60) |
| `capture_mode` | `auto` (текущий монитор), `desktop`, `region`, `picker` (системный выбор) |
| `ocr_languages`, `ocr_engine`, `tessdata_dir` | строка Tesseract `eng+deu`, `auto`/`tesseract` (Vision на macOS), своя папка моделей |
| `ollama_keep_alive` | `5m`, `30m` (по умолчанию), `2h`, `quit` (= `-1`, выгрузка при выходе) |
| `history.*` | `enabled`, `save_translations`, `save_searches`, `keep_days`, `max_entries`, `max_megabytes` |
| `dictionary.*` | `enabled`, `online_lookup` |
| `modes.visual_search.*` | `engine`, `text_engine`, `custom_text_url`, `action_after_select`, `results_in_app` |
| `modes.dictate.*` | `engine`, `model_path`, `custom_command`, `language`, `auto_translate`, `stop_on_silence`, `silence_seconds`, `max_seconds`, `after` |
| `modes.screen_translate.*` | `enabled`, `target`, `show_original_on_hover` |
| `pronunciation.*` | `enabled`, `engine` (`auto`, `espeak-ng`, `piper`, `server`, `speech-dispatcher`), `english` (`british`, `american`), `slow` (0.5–0.9), `speak_lookups`, `piper_voices`, `server_url`, `server_model`, `server_voice`, `server_key_env` |
| `vocabulary.*` | `enabled`, `save_context` (сохранять ли предложение) |
| `cursor` | место, до которого устройство уже получило изменения с сервера Study |
| `provider_profiles` | сохранённые черновики настроек по id провайдера или `cli/<runtime>` |
| `RANSLATOR_CONFIG`, `RANSLATOR_API_KEY`, `RANSLATOR_UI_LANGUAGE`, `RANSLATOR_LAYER_SHELL`, `RANSLATOR_TESSDATA`, `RANSLATOR_RESTART_AFTER`, `RANSLATOR_HOST_*` | переменные окружения: путь конфига, ключ API, язык интерфейса, отключение layer-shell, папка моделей бандла, рукопожатие перезапуска, исходное окружение хоста в бандле |
| `STUDY_VOCAB_URL`, `STUDY_VOCAB_TOKEN`, `RANSLATOR_SPEECH_KEY` | соединение со Study и ключ речевого сервера; переменные важнее файлов |
| `RANSLATOR_BUILD_JOBS` | сколько компиляторов и процессов с тестами интерфейса запускает `check-build.sh` одновременно |
| `RANSLATOR_WEBENGINE`, `RANSLATOR_QT_MULTIMEDIA`, `RANSLATOR_LAYER_SHELL`, `RANSLATOR_REQUIRE_LINUX_INTEGRATIONS`, `RANSLATOR_CORE_ONLY` | переключатели сборки |
| `BlockCanvas`, `AreaTranslation` | общая отрисовка переведённых блоков для Translate screen и Translate в Search area |
| `Modes::Host`, `Modes::captured` | сервисы главного окна для режимов; передача снимка и выделения между режимами |
