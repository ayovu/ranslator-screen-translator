#!/usr/bin/env python3
"""Generate native/rust_messages.cpp from user-facing Rust messages (no network access).

The Rust core reports errors and status lines in English. This script collects the
string literals that reach the interface, so lupdate can offer them to translators in
the "Messages" context and the native side can translate them before display:

* the first literal of bail!(...), anyhow!(...), .context(...) and
  .with_context(|| ...), also when wrapped in format!(...);
* "text" and "error" fields of json!(...) messages, and Err("...") values;
* literals listed in EXTRA, for constructs the patterns above do not see.

Format strings become Qt placeholders: "Could not read {}: {e}" is stored as
"Could not read %1: %2". The native side (backend_messages.cpp) tries an exact
match first, then matches these patterns and inserts the original values (which
are themselves translated when they are known messages). Strings without letters
outside placeholders, debug/log output and CLI-only text are skipped.

Usage: python3 scripts/extract-rust-messages.py [--check]
"""
import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parent.parent
OUTPUT = ROOT / "native" / "rust_messages.cpp"

# Messages emitted through constructs the patterns cannot see (conditional json fields).
EXTRA = [
    "Waiting for previous request to stop…",
    "Working…",
    # provider::fallback_notice, the "notice" of translation messages.
    "%1 is limiting requests from this network — used %2.",
    "%1 could not translate this — used %2.",
]
# Files whose text never reaches the interface (CLI usage, diagnostics printed to a terminal).
SKIP_FILES = {"src/main.rs"}

STRING = re.compile(r'r(#*)"(.*?)"\1|"((?:[^"\\]|\\.)*)"', re.S)
LEAD = re.compile(
    r'(?:(?P<macro>(?:\banyhow::)?\b(?:bail|anyhow)!\s*\()|\.context\(|\.with_context\(\s*(?:move\s*)?\|\|'
    r'|"(?:text|error)"\s*:|\bErr\()\s*(?P<format>format!\(\s*)?\Z')
TESTS = re.compile(r"^#\[cfg\((?:test|all\(test,\s*[^)]*\))\)\]\s*mod (?:tests|standard_tests)\b.*", re.S | re.M)
PLACEHOLDER = re.compile(r"\{\{|\}\}|\{[^{}]*\}")


def unescape(body):
    body = re.sub(r"\\\n\s*", "", body)
    escapes = {"n": "\n", "t": "\t", "r": "\r", '"': '"', "'": "'", "\\": "\\", "0": "\0"}
    return re.sub(r"\\u\{([0-9a-fA-F]+)\}|\\(.)",
                  lambda m: chr(int(m.group(1), 16)) if m.group(1) else escapes.get(m.group(2), m.group(0)),
                  body)


def strip_comments(text):
    # Replace comments with spaces so offsets stay meaningful; keep string literals intact.
    result, i = [], 0
    token = re.compile(r'r(#*)".*?"\1|"(?:[^"\\]|\\.)*"|//[^\n]*|/\*.*?\*/|\'(?:[^\'\\]|\\.)\'', re.S)
    for match in token.finditer(text):
        result.append(text[i:match.start()])
        chunk = match.group(0)
        # A Rust character literal containing a double quote would otherwise unbalance
        # STRING and hide all subsequent messages, including pasted-key errors.
        result.append(re.sub(r"[^\n]", " ", chunk) if chunk.startswith(("/", "'")) else chunk)
        i = match.end()
    result.append(text[i:])
    return "".join(result)


def to_qt(text):
    count = 0

    def replace(match):
        nonlocal count
        if match.group(0) == "{{":
            return "{"
        if match.group(0) == "}}":
            return "}"
        count += 1
        return f"%{count}"

    return PLACEHOLDER.sub(replace, text), count


def useful(text):
    literal = re.sub(r"%[0-9]+", "", text)
    letters = re.findall(r"[A-Za-z]{2,}", literal)
    if len(letters) < 2:
        return False
    if text.startswith(("http://", "https://")) or "\n" in text.strip():
        return False
    return True


def collect():
    found = {}
    for path in sorted((ROOT / "src").rglob("*.rs")):
        relative = str(path.relative_to(ROOT))
        if relative in SKIP_FILES:
            continue
        source = TESTS.sub("", strip_comments(path.read_text(encoding="utf-8")))
        for match in STRING.finditer(source):
            lead = LEAD.search(source[max(0, match.start() - 80):match.start()])
            if not lead:
                continue
            body = match.group(2) if match.group(2) is not None else unescape(match.group(3))
            # Only format macros interpret {…}; plain literals such as .context("…") keep braces.
            text = to_qt(body)[0] if lead.group("macro") or lead.group("format") else body
            text = text.strip()
            if "%" in re.sub(r"%[0-9]+", "", text):
                continue  # A literal percent sign would be ambiguous for QString::arg.
            if useful(text):
                found.setdefault(text, f"{relative}:{source.count(chr(10), 0, match.start()) + 1}")
    for text in EXTRA:
        found.setdefault(text, "scripts/extract-rust-messages.py")
    return found


def cpp_string(text):
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n") + '"'


def render(found):
    lines = [
        "// Generated by scripts/extract-rust-messages.py; do not edit by hand.",
        "// User-facing messages produced by the Rust core, in the \"Messages\" translation context.",
        "// %1, %2… stand for values the Rust code formats into the message.",
        '#include "backend_messages.hpp"',
        "",
        "// clang-format off",
        "const char *const BackendMessages::sources[] = {",
    ]
    for text, origin in sorted(found.items(), key=lambda item: (item[1].split(":")[0], item[0])):
        lines.append(f"    //: {origin.split(':')[0]}")
        lines.append(f'    QT_TRANSLATE_NOOP("Messages", {cpp_string(text)}),')
    lines += ["};", "// clang-format on",
              "const int BackendMessages::count = int(sizeof sources / sizeof *sources);", ""]
    return "\n".join(lines)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--check", action="store_true", help="Fail when the generated file is stale")
    args = parser.parse_args()
    content = render(collect())
    if args.check:
        current = OUTPUT.read_text(encoding="utf-8") if OUTPUT.exists() else ""
        if current != content:
            sys.exit("native/rust_messages.cpp is stale; run scripts/extract-rust-messages.py")
        print("native/rust_messages.cpp is current.")
        return
    OUTPUT.write_text(content, encoding="utf-8")
    print(f"Wrote {OUTPUT.relative_to(ROOT)} with {content.count('QT_TRANSLATE_NOOP')} messages.")


if __name__ == "__main__":
    main()
