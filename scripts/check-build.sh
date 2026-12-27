#!/usr/bin/env bash
# Local equivalent of the repository's build/format/test checks; no hosted CI required.
# RANSLATOR_BUILD_JOBS says how many compilers, for Rust and C++ alike, and how many processes of
# the interface tests may run at once. By default it is half of the processors and at most 6, so
# that the computer stays usable: the largest C++ files take up to 1.6 GB of memory each.
set -euo pipefail
cd "$(dirname "$0")/.."
jobs="${RANSLATOR_BUILD_JOBS:-}"
if [[ -z "$jobs" ]]; then
    jobs=$(($(getconf _NPROCESSORS_ONLN) / 2))
    if ((jobs < 1)); then jobs=1; elif ((jobs > 6)); then jobs=6; fi
fi
# Cargo passes the same number on to CMake when it builds the interface.
export CARGO_BUILD_JOBS="$jobs"
python3 scripts/verify-fonts.py
python3 scripts/extract-rust-messages.py --check
python3 scripts/update-translations.py check
python3 -m unittest discover -s tests -p test_translations.py
# Catalog editing is optional for an English-only build. Exercise the complete
# extractor/loader checks when Qt 6 Linguist tools are available locally.
i18n_lrelease="$(python3 - <<'PY'
import importlib.util
spec = importlib.util.spec_from_file_location('translations', 'scripts/update-translations.py')
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
try:
    module.tool('lupdate')
    print(module.tool('lrelease'))
except (ValueError, OSError):
    pass
PY
)"
if [[ -n "$i18n_lrelease" ]]; then
    python3 scripts/update-translations.py check --fresh
else
    printf 'Skipping source extraction and native catalog tests: install Qt 6 Linguist tools to include them.\n'
fi
cargo fmt --check
cargo clippy --locked --all-targets -- -D warnings
cargo test --locked --all-targets
options=(-DRANSLATOR_UI_TESTS=ON -DRANSLATOR_FONT_TESTS=ON)
# RANSLATOR_WEBENGINE=0 checks the build without the Search area results panel, as Cargo does.
case "${RANSLATOR_WEBENGINE:-1}" in
    0 | [Oo][Ff][Ff] | [Nn][Oo] | [Ff][Aa][Ll][Ss][Ee]) options+=(-DRANSLATOR_WEBENGINE=OFF) ;;
    *) options+=(-DRANSLATOR_WEBENGINE=ON) ;;
esac
if [[ -n "$i18n_lrelease" ]]; then
    options+=(-DRANSLATOR_I18N_TESTS=ON "-DRANSLATOR_LRELEASE=$i18n_lrelease")
else
    options+=(-DRANSLATOR_I18N_TESTS=OFF)
fi
if [[ "$(uname -s)" == Linux ]]; then
    options+=(-DRANSLATOR_PORTAL_TESTS=ON -DRANSLATOR_ACCESSIBILITY_TESTS=ON -DRANSLATOR_X11_TESTS=ON -DRANSLATOR_GNOME_TESTS=ON -DRANSLATOR_AUTOSTART_TESTS=ON)
fi
cmake -S native -B build/native-checks "${options[@]}"
cmake --build build/native-checks --parallel "$jobs"
ctest --test-dir build/native-checks --output-on-failure --exclude-regex '^native_interactions$'
# The same test program in several processes, because it takes over a minute in one.
python3 scripts/run-ui-tests.py --processes "$jobs" build/native-checks/ui_tests
cargo build --release --locked
QT_QPA_PLATFORM=offscreen "${CARGO_TARGET_DIR:-target}/release/ranslator" --smoke-test build/widget.png
