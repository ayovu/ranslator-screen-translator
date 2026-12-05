#!/usr/bin/env python3
"""Export untranslated catalog entries to JSON, or fill a catalog from such a JSON file.

Useful for topping up a language after `update-translations.py update` adds strings:

    python3 scripts/fill-translations.py export ru missing.json
    # Translate the values in missing.json (keep the keys; a plural entry is a list
    # with one string per plural form of the language, e.g. three for Russian).
    python3 scripts/fill-translations.py import ru missing.json
    python3 scripts/update-translations.py update   # normalizes the catalog layout
    python3 scripts/update-translations.py check --fresh

The JSON maps context name -> source text -> translation. Entries that are empty or
left equal to null are skipped. Existing finished translations are only replaced
with --overwrite. Placeholders are validated by update-translations.py check.
"""
import argparse
import json
import re
from pathlib import Path
import xml.etree.ElementTree as ET

ROOT = Path(__file__).resolve().parent.parent
HEADER = '<?xml version="1.0" encoding="utf-8"?>\n<!DOCTYPE TS>\n'


def catalog(language):
    if not re.fullmatch(r"[a-z]{2,3}(?:_[A-Za-z0-9]{2,4}){0,2}", language):
        raise SystemExit("Use a locale such as ru, pt_BR or zh_Hant.")
    path = ROOT / "translations" / f"ranslator_{language}.ts"
    if not path.exists():
        raise SystemExit(f"{path} does not exist; run update-translations.py update --language {language}")
    return path


def active(root):
    for context in root.findall("context"):
        for message in context.findall("message"):
            translation = message.find("translation")
            if translation is None:
                translation = ET.SubElement(message, "translation", type="unfinished")
            if translation.get("type") in {"vanished", "obsolete"}:
                continue
            yield context.findtext("name"), message, translation


def export(language, output):
    root = ET.parse(catalog(language)).getroot()
    missing = {}
    for context, message, translation in active(root):
        if translation.get("type") != "unfinished":
            continue
        plural = message.get("numerus") == "yes"
        missing.setdefault(context, {})[message.findtext("source")] = [] if plural else ""
    Path(output).write_text(json.dumps(missing, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    print(f"Exported {sum(map(len, missing.values()))} untranslated entries to {output}.")


def fill(language, source, overwrite):
    path = catalog(language)
    tree = ET.parse(path)
    entries = json.loads(Path(source).read_text(encoding="utf-8"))
    filled = 0
    for context, message, translation in active(tree.getroot()):
        value = entries.get(context, {}).get(message.findtext("source"))
        if not value or (translation.get("type") != "unfinished" and not overwrite):
            continue
        plural = message.get("numerus") == "yes"
        if plural != isinstance(value, list):
            raise SystemExit(f"{context}: {message.findtext('source')!r} needs "
                             f"{'a list of plural forms' if plural else 'a string'}")
        translation.attrib.pop("type", None)
        translation.text = None
        for child in list(translation):
            translation.remove(child)
        if plural:
            for form in value:
                ET.SubElement(translation, "numerusform").text = form
        else:
            translation.text = value
        filled += 1
    tree.write(path, encoding="unicode", xml_declaration=False)
    path.write_text(HEADER + path.read_text(encoding="utf-8") + "\n", encoding="utf-8")
    remaining = sum(1 for _, _, t in active(ET.parse(path).getroot()) if t.get("type") == "unfinished")
    print(f"Filled {filled} entries in {path.name}; {remaining} remain unfinished.")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="command", required=True)
    out = sub.add_parser("export", help="Write untranslated entries to a JSON file")
    out.add_argument("language")
    out.add_argument("output")
    into = sub.add_parser("import", help="Fill translations from a JSON file")
    into.add_argument("language")
    into.add_argument("source")
    into.add_argument("--overwrite", action="store_true", help="Also replace finished translations")
    args = parser.parse_args()
    if args.command == "export":
        export(args.language, args.output)
    else:
        fill(args.language, args.source, args.overwrite)


if __name__ == "__main__":
    main()
