#!/usr/bin/env python3
"""Says which entry files make each list, for make-list:

  combine-lists.py lists-src itemdb-src/lists > lists.tsv
  while IFS=$'\\t' read -r name a b; do
    cat "$a" ${b:+"$b"} | build/make-list lists/$name.list
  done < lists.tsv

printing "name<TAB>file[<TAB>file]" for each list. The first directory is
make-lists.py's (Wiktionary), the second make-itemdb.py's (Wikidata). A
name in both is one list of both, as @bird is Wiktionary's birds and
Wikidata's, except that:

  - words "related to" a topic (Wiktionary's "Film": "gaffer", "dolly")
    aren't things of that name (Wikidata's films), so they're NAMEterms
    (@filmterms) when Wikidata has a list by that name, and
  - the short lists written out in make-lists.py (FIXED) are those and
    nothing else (@planet is the eight planets).

What each Wiktionary list is comes from topics.tsv in its directory.
"""

import os
import sys


def names(d):
    return {f[:-4] for f in os.listdir(d) if f.endswith(".txt")}


def main():
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    wikt_dir, wd_dir = sys.argv[1], sys.argv[2]
    kinds = {}
    path = os.path.join(wikt_dir, "topics.tsv")
    if os.path.exists(path):
        with open(path, encoding="utf-8") as f:
            for line in f:
                name, _, kind = line.rstrip("\n").partition("\t")
                kinds[name] = kind
    wikt, wd = names(wikt_dir), names(wd_dir)
    files = {}  # list name -> [files]
    def add(name, path):
        files.setdefault(name, []).append(path)
    for name in sorted(wikt | wd):
        w = os.path.join(wikt_dir, name + ".txt")
        d = os.path.join(wd_dir, name + ".txt")
        if name not in wd:
            add(name, w)
        elif name not in wikt:
            add(name, d)
        elif kinds.get(name) == "fixed":
            add(name, w)
        elif kinds.get(name) == "related":
            add(name + "terms", w)
            add(name, d)
        else:
            add(name, w)
            add(name, d)
    for name in sorted(files):
        print("\t".join([name] + files[name]))
    print("%d lists" % len(files), file=sys.stderr)


if __name__ == "__main__":
    main()
