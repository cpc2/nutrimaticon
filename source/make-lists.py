#!/usr/bin/env python3
"""Writes the entries of the word lists for "@name" in patterns, as text
files (one entry per line) for make-list:

  make-lists.py --wiktionary kaikki.org-dictionary-English.jsonl.gz \\
                --wikidata wikidata-classes.tsv OUTDIR
  for f in OUTDIR/*.txt; do make-list lists/$(basename $f .txt).list < $f; done

Word types (@noun, @verb, @adj, ...) come from the English Wiktionary as
extracted by kaikki.org, with inflected forms ("mice", "running") counted
as their headword's type. Categories (@film, @person, @country, ...) come
from Wikidata (extract-wikidata -c): an item is in a category if it's an
instance of the category's class or of any subclass of it, or for
occupations (@actor, ...) if it has that occupation or a more specific one.
Every English name and alias of the item is an entry.
"""

import argparse
import collections
import gzip
import json
import os
import re
import importlib.util
import sys

# (Normalization and sorting are shared with make-itemdb.py.)
_spec = importlib.util.spec_from_file_location(
    "itemdb", os.path.join(os.path.dirname(os.path.abspath(__file__)), "make-itemdb.py"))
itemdb = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(itemdb)

# Wiktionary parts of speech -> list names. "word" gets every entry.
POS_LISTS = {
    "noun": "noun", "verb": "verb", "adj": "adj", "adv": "adv",
    "name": "name", "prep": "prep", "pron": "pron", "conj": "conj",
    "det": "det", "intj": "intj", "num": "num",
    "phrase": "phrase", "proverb": "phrase", "prep_phrase": "phrase",
}
NOT_WORDS = {"prefix", "suffix", "infix", "interfix", "circumfix", "affix",
             "symbol", "character", "punct", "romanization"}
# Inflected forms worth adding, by the headword's part of speech.
FORM_TAGS = {
    "noun": {"plural"},
    "verb": {"past", "participle", "present", "third-person", "gerund"},
    "adj": {"comparative", "superlative"},
    "adv": {"comparative", "superlative"},
}
SKIP_FORM_TAGS = {"table-tags", "inflection-template", "romanization",
                  "class", "obsolete", "archaic", "misspelling"}

# Wikidata categories: list name -> classes (instance of, with subclasses).
CLASSES = {
    "person": ["Q5"],
    "character": ["Q95074"],
    "film": ["Q11424"],
    "tvseries": ["Q5398426"],
    "book": ["Q7725634", "Q571"],
    "album": ["Q482994"],
    "song": ["Q7366", "Q134556"],
    "band": ["Q215380"],
    "videogame": ["Q7889"],
    "boardgame": ["Q131436"],
    "painting": ["Q3305213"],
    "country": ["Q6256", "Q3624078", "Q3024240"],
    "city": ["Q515", "Q1549591"],
    "river": ["Q4022"],
    "mountain": ["Q8502"],
    "lake": ["Q23397"],
    "island": ["Q23442"],
    "element": ["Q11344"],
    "language": ["Q34770"],
    "company": ["Q4830453", "Q783794"],
    "brand": ["Q431289"],
    "sportsteam": ["Q12973014"],
    "deity": ["Q178885"],
    "food": ["Q2095", "Q746549"],
    "constellation": ["Q8928"],
}
# Lists of direct instances only: Wikidata's subclasses of "country" reach
# odd places (a former settlement in California).
DIRECT = {"country"}

# Items need Wikipedia articles in this many languages (default 2), which
# keeps out obscure films and people that would crowd the results.
MIN_SITELINKS = {name: 1 for name in (
    "country", "city", "element", "language", "deity", "constellation")}

# Occupations (P106, with more specific occupations).
OCCUPATIONS = {
    "actor": ["Q33999"],
    "singer": ["Q177220"],
    "musician": ["Q639669"],
    "composer": ["Q36834"],
    "writer": ["Q36180"],
    "poet": ["Q49757"],
    "painter": ["Q1028181"],
    "politician": ["Q82955"],
    "scientist": ["Q901"],
    "athlete": ["Q2066131"],
    "footballer": ["Q937857"],
    "comedian": ["Q245068"],
    "director": ["Q2526255"],
}


# Wiktionary's topical categories ("Birds", "Cheeses", "Dances") become
# lists too, named like "birds"; these words mark its other categories.
NOT_TOPICS = re.compile(
    r"English|[Ee]ntries|[Tt]erms|[Pp]ages|[Rr]equests|translation|etymon|"
    r"[Ee]tymolog|[Ll]anguage|Rhymes|[Qq]uotation|Wikipedia|Wiktionary|lemmas|"
    r"Templates|IPA|audio|Hyphenation|spellings|forms\b|[Ww]ords|[Dd]erived|"
    r"[Bb]orrowed|[Ii]nherited|suffixed|prefixed|compounds|senses|usage|[Cc]heck|"
    r"redlinks|headword|[Pp]ronunciation|[Cc]oordinat|[Ll]ink|[Mm]ainten|[Ss]ort|"
    r"[Ee]xamples|[Ss]yllab|homophone|pages|[Ee]ponym|[Cc]alque|[Ss]emantic|"
    r"[Rr]eferences|[Hh]idden|[Ii]nflect|[Ss]pell")


def wiktionary_lists(path, out):
    lists = collections.defaultdict(set)
    topics = collections.defaultdict(set)
    opener = gzip.open if path.endswith(".gz") else open
    entries = 0
    # The definitions, for the web page's "what is this" (lookup-wikt.tsv:
    # "normalized word<TAB>word<TAB>part of speech<TAB>first definition").
    lookup_path = os.path.join(out, "lookup-wikt.unsorted")
    lookup = open(lookup_path, "w", encoding="utf-8")
    with opener(path, "rt", encoding="utf-8") as f:
        for line in f:
            entry = json.loads(line)
            if entry.get("lang_code", "en") != "en":
                continue
            entries += 1
            word, pos = entry.get("word"), entry.get("pos")
            if not word or pos in NOT_WORDS:
                continue
            senses = entry.get("senses") or []
            if senses and all("misspelling" in (s.get("tags") or []) for s in senses):
                continue
            gloss = ""
            for sense in senses:
                for g in sense.get("glosses") or []:
                    gloss = gloss or g
                for c in sense.get("categories") or []:
                    name = c.get("name") if isinstance(c, dict) else None
                    if name and not NOT_TOPICS.search(name) and len(name) <= 40:
                        topics[name].add(word)
            norm = itemdb.normalize(word)
            if norm:
                clean = lambda t: " ".join(t.split())[:200]
                lookup.write("%s\t%s\t%s\t%s\n" % (norm, clean(word), pos, clean(gloss)))
            lists["word"].add(word)
            name = POS_LISTS.get(pos)
            if name is None:
                continue
            lists[name].add(word)
            wanted = FORM_TAGS.get(pos)
            if not wanted:
                continue
            for form in entry.get("forms") or []:
                tags = set(form.get("tags") or [])
                text = form.get("form")
                if not text or not (tags & wanted) or (tags & SKIP_FORM_TAGS):
                    continue
                lists[name].add(text)
                lists["word"].add(text)
    lookup.close()
    itemdb.sort_file(lookup_path, os.path.join(out, "lookup-wikt.tsv"), out)
    os.remove(lookup_path)
    print("wiktionary: %d English entries" % entries, file=sys.stderr)
    # Topical categories with enough words, unless the name is taken.
    kept = 0
    for name, words in topics.items():
        list_name = itemdb.squash(name)
        if len(words) < 15 or not list_name.isalnum() or list_name in lists:
            continue
        write(out, list_name, words)
        kept += 1
    print("wiktionary: %d topical categories" % kept, file=sys.stderr)
    # Function words have rare noun or adjective senses too ("no ifs, ands or
    # buts"), which would make "@adj @noun" match "and other"; leave them
    # out of the open word classes.
    # (Case doesn't matter: "AND", the logic gate, is a noun.)
    function_words = {w.lower() for name in ("conj", "det", "prep", "pron")
                      for w in lists[name]}
    for name in ("noun", "verb", "adj", "adv"):
        lists[name] = {w for w in lists[name] if w.lower() not in function_words}
    for name, words in lists.items():
        write(out, name, words)


def descendants(children, roots):
    seen = set(roots)
    stack = list(roots)
    while stack:
        for kid in children.get(stack.pop(), ()):
            if kid not in seen:
                seen.add(kid)
                stack.append(kid)
    return seen


def wikidata_lists(path, out, common_words):
    # First pass: the class tree (subclass of), as parent -> children.
    children = collections.defaultdict(list)
    with open(path, encoding="utf-8") as f:
        for line in f:
            if line.startswith("S\t"):
                _, qid, parents = line.rstrip("\n").split("\t")
                for parent in parents.split(","):
                    children[parent].append(qid)
    classes = {name: set(roots) if name in DIRECT else descendants(children, roots)
               for name, roots in CLASSES.items()}
    jobs = {name: descendants(children, roots) for name, roots in OCCUPATIONS.items()}
    del children
    for name in sorted(classes):
        print("wikidata: @%s has %d classes" % (name, len(classes[name])), file=sys.stderr)
    # Which lists each class or occupation puts an item in.
    by_class = collections.defaultdict(list)
    for name, qids in classes.items():
        for q in qids:
            by_class[q].append(name)
    by_job = collections.defaultdict(list)
    for name, qids in jobs.items():
        for q in qids:
            by_job[q].append(name)

    lists = collections.defaultdict(set)
    with open(path, encoding="utf-8") as f:
        for line in f:
            if not line.startswith("I\t"):
                continue
            _, qid, sitelinks, instance_of, occupations, names = line.rstrip("\n").split("\t")
            targets = set()
            for q in instance_of.split(","):
                targets.update(by_class.get(q, ()))
            for q in occupations.split(","):
                targets.update(by_job.get(q, ()))
            sitelinks = int(sitelinks)
            targets = {t for t in targets if sitelinks >= MIN_SITELINKS.get(t, 2)}
            if not targets:
                continue
            # The first name is the label; the rest are aliases, which are
            # left out when they're just an ordinary word ("King", "Land").
            names = [n for n in names.split("|") if n]
            names = names[:1] + [n for n in names[1:]
                                 if " " in n or n.lower() not in common_words]
            for name in targets:
                lists[name].update(names)
    for name in list(CLASSES) + list(OCCUPATIONS):
        write(out, name, lists.get(name, set()))


# Entries with these become a different word when normalized ("A+" -> "a",
# "C++" -> "c"), so they're left out.
SYMBOLS = set("+#*=/\\@^~<>|%$\n")


def pronunciations(path, out):
    # pron.txt for @rhymes:, @sounds: and @syl: (find-expr reads it from the
    # list directory): "word PH ON EMES", words normalized like the index,
    # with "_" between the words of multi-word entries.
    count = 0
    with open(path, encoding="utf-8") as f, \
         open(os.path.join(out, "pron.txt.tmp"), "w", encoding="utf-8") as o:
        for line in f:
            line = line.split("#")[0].split()
            if len(line) < 2:
                continue
            word = re.sub(r"\(\d+\)$", "", line[0]).lower().replace("'", "")
            word = "_".join(re.findall(r"[a-z0-9]+", word))
            if word:
                o.write(word + " " + " ".join(line[1:]) + "\n")
                count += 1
    os.replace(os.path.join(out, "pron.txt.tmp"), os.path.join(out, "pron.txt"))
    print("pron.txt: %d pronunciations" % count, file=sys.stderr)


def write(out, name, words):
    path = os.path.join(out, name + ".txt")
    with open(path + ".tmp", "w", encoding="utf-8") as f:
        for w in sorted(words):
            if not SYMBOLS.intersection(w):
                f.write(w + "\n")
    os.replace(path + ".tmp", path)
    print("@%s: %d entries" % (name, len(words)), file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("--wiktionary", help="kaikki.org English JSONL(.gz)")
    parser.add_argument("--wikidata", help="output of extract-wikidata -c")
    parser.add_argument("--cmudict", help="CMU Pronouncing Dictionary "
                        "(cmudict.dict), for @rhymes:, @sounds: and @syl:")
    parser.add_argument("--words", help="word.txt from --wiktionary: aliases "
                        "that are just a word are left out of categories")
    parser.add_argument("outdir")
    args = parser.parse_args()
    os.makedirs(args.outdir, exist_ok=True)
    if args.wiktionary:
        wiktionary_lists(args.wiktionary, args.outdir)
    if args.cmudict:
        pronunciations(args.cmudict, args.outdir)
    if args.wikidata:
        common = set()
        if args.words:
            with open(args.words, encoding="utf-8") as f:
                common = {w.strip().lower() for w in f if " " not in w.strip()}
        wikidata_lists(args.wikidata, args.outdir, common)


if __name__ == "__main__":
    main()
