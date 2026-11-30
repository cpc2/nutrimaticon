#!/usr/bin/env python3
"""Writes Wiktionary's tree of topical categories, for make-lists.py --topics:

  fetch-wiktionary-topics.py > wiktionary-topics.tsv

as "label<TAB>types<TAB>parent|parent..." lines ("muscicapids<TAB>set<TAB>
perching birds"). Words are filed in the most specific category ("robin" is
in "Muscicapids", not "Birds"), and the kaikki.org extract doesn't say what
a category is part of, so without this @bird has no robins or sparrows.

The tree is in the Lua data modules "Module:category tree/topic/..." (about
30 pages, 450 KB), read with the MediaWiki API. Labels whose data isn't a
plain table (made in a loop, say) are left out.
"""

import json
import re
import sys
import time
import urllib.parse
import urllib.request

API = "https://en.wiktionary.org/w/api.php"
RAW = "https://en.wiktionary.org/w/index.php?action=raw&title="
PREFIX = "category tree/topic/"
NOT_DATA = {"data", "hierarchy", "utilities", "thesaurus data"}
AGENT = {"User-Agent": "nutrimatic-list-builder/1.0 (word lists for a search tool)"}


def get(url):
    for attempt in range(4):
        try:
            with urllib.request.urlopen(urllib.request.Request(url, headers=AGENT),
                                        timeout=60) as r:
                return r.read().decode("utf-8")
        except OSError:
            if attempt == 3:
                raise
            time.sleep(5 * (attempt + 1))


def modules():
    url = API + "?" + urllib.parse.urlencode({
        "action": "query", "list": "allpages", "apnamespace": 828,
        "apprefix": PREFIX, "aplimit": 500, "format": "json"})
    titles = [p["title"] for p in json.loads(get(url))["query"]["allpages"]]
    return [t for t in titles
            if not t.endswith("/doc") and t.split(PREFIX, 1)[1] not in NOT_DATA]


LABEL = re.compile(r'^labels\["((?:[^"\\]|\\.)*)"\]\s*=\s*\{', re.M)


def block(text, start):
    """The text from text[start] (an opening brace) to its closing brace,
    skipping braces in strings and comments."""
    depth, i, n = 0, start, len(text)
    while i < n:
        c = text[i]
        if c == '"' or c == "'":
            i += 1
            while i < n and text[i] != c:
                i += 2 if text[i] == "\\" else 1
        elif text.startswith("[[", i) or text.startswith("[=", i):
            m = re.match(r"\[(=*)\[", text[i:])
            if m:
                end = text.find("]" + m.group(1) + "]", i)
                i = n if end < 0 else end + len(m.group(0)) - 1
        elif text.startswith("--", i):
            end = text.find("\n", i)
            i = n if end < 0 else end
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
            if depth == 0:
                return text[start:i + 1]
        i += 1
    return None


def field(body, name):
    """The value of a top-level field of a Lua table body, as text."""
    depth, i = 0, 1
    while i < len(body) - 1:
        c = body[i]
        if c == '"':
            i += 1
            while i < len(body) and body[i] != '"':
                i += 2 if body[i] == "\\" else 1
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        elif depth == 0 and body.startswith(name, i) and not body[i - 1].isalnum() \
                and body[i - 1] != "_":
            m = re.match(re.escape(name) + r"\s*=\s*", body[i:])
            if m:
                j = i + m.end()
                if body[j] == "{":
                    return block(body, j)
                m2 = re.match(r'"((?:[^"\\]|\\.)*)"', body[j:])
                return m2.group(1) if m2 else None
        i += 1
    return None


def parents(text):
    # Entries are strings, or tables with name = "..." (and a sort key).
    out = []
    for m in re.finditer(r'\{[^{}]*?\bname\s*=\s*"([^"]*)"[^{}]*\}|"([^"]*)"', text[1:-1]):
        out.append(m.group(1) or m.group(2))
    return out


def main():
    count = 0
    for title in modules():
        text = get(RAW + urllib.parse.quote(title.replace(" ", "_")))
        for m in LABEL.finditer(text):
            body = block(text, m.end() - 1)
            if body is None:
                continue
            types = field(body, "type") or ""
            ps = field(body, "parents")
            ps = parents(ps) if ps and ps.startswith("{") else []
            label = m.group(1).replace('\\"', '"')
            print("%s\t%s\t%s" % (label, types, "|".join(p for p in ps if p)))
            count += 1
        time.sleep(0.5)  # (be gentle)
    print("%d topical categories" % count, file=sys.stderr)


if __name__ == "__main__":
    main()
