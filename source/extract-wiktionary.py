#!/usr/bin/env python3
"""Lists English Wiktionary entries, for make-phrase-index.

  bzcat enwiktionary-latest-pages-articles.xml.bz2 \\
    | python3 extract-wiktionary.py | make-phrase-index -w 5 wikt

Prints the title of every main-namespace page with an "English" section
(words, inflected forms, idioms, phrasal verbs, proverbs...), skipping pages
for other languages only and entries that are only listed as misspellings.
Reads the XML line by line, which is much faster than a full XML parser.
"""

import html
import re
import sys

TITLE = re.compile(r"\s*<title>(.*)</title>")
NS = re.compile(r"\s*<ns>(\d+)</ns>")


def main():
    title, ns = None, None
    in_english = False
    has_english = False
    definitions = misspellings = 0
    pages = kept = 0

    def finish():
        nonlocal kept
        if ns == "0" and has_english and title and definitions > misspellings:
            sys.stdout.write(html.unescape(title).replace("\t", " ") + "\n")
            kept += 1

    for line in sys.stdin:
        if line.lstrip().startswith("<page>"):
            title, ns = None, None
            in_english = has_english = False
            definitions = misspellings = 0
            continue
        if line.lstrip().startswith("</page>"):
            pages += 1
            finish()
            continue
        if title is None:
            m = TITLE.match(line)
            if m:
                title = m.group(1)
                continue
        if ns is None:
            m = NS.match(line)
            if m:
                ns = m.group(1)
                continue
        if ns != "0":
            continue
        if "<text" in line and ">" in line:
            line = line.split(">", 1)[1]  # wikitext starts on the tag's line

        # Level-2 headings ("==English==") start a language section.
        stripped = line.strip()
        if stripped.startswith("==") and not stripped.startswith("==="):
            in_english = stripped.replace(" ", "") == "==English=="
            has_english = has_english or in_english
            continue
        if in_english and line.startswith("# "):
            definitions += 1
            if "misspelling of" in line:
                misspellings += 1

    sys.stderr.write(f"{pages} pages, {kept} English entries\n")


if __name__ == "__main__":
    main()
