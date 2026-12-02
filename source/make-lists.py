#!/usr/bin/env python3
"""Writes the entries of the word lists for "@name" in patterns, as text
files (one entry per line) for make-list:

  make-lists.py --wiktionary kaikki.org-dictionary-English.jsonl.gz \\
                --wikidata wikidata-classes.tsv OUTDIR
  for f in OUTDIR/*.txt; do make-list lists/$(basename $f .txt).list < $f; done

Word types (@noun, @verb, @adj, ...) come from the English Wiktionary as
extracted by kaikki.org, with inflected forms ("mice", "running") counted
as their headword's type. Its topical categories (@bird, @cheese, ...)
are lists too, with the words of their subcategories when --topics gives
the category tree (from fetch-wiktionary-topics.py). Categories (@film, @person, @country, ...) come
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
# Lists of words by what their senses are tagged with: what kind of word
# (@abbreviation "NASA"), register (@slang, @archaic) and where it's used
# (@british "lorry"). A word is in one if any of its senses has the tag.
TAG_LISTS = {
    "abbreviation": "abbreviation", "initialism": "initialism", "acronym": "acronym",
    "slang": "slang", "Internet": "internetslang", "informal": "informal",
    "colloquial": "informal", "archaic": "archaic", "obsolete": "obsolete",
    "dated": "dated", "vulgar": "vulgar", "derogatory": "derogatory",
    "offensive": "derogatory", "humorous": "humorous", "euphemistic": "euphemistic",
    "poetic": "poetic", "literary": "literary", "dialectal": "dialectal",
    "US": "american", "UK": "british", "Australia": "australian",
    "Canada": "canadian", "Scotland": "scottish", "Ireland": "irish",
    "New-Zealand": "newzealand", "South-Africa": "southafrican",
    "India": "indianenglish",
}
ABBREVIATION_TAGS = {"abbreviation", "initialism"}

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
# lists too (@bird, @cooking); these words mark its other categories.
NOT_TOPICS = re.compile(
    r"English|[Ee]ntries|[Tt]erms|[Pp]ages|[Rr]equests|translation|etymon|"
    r"[Ee]tymolog|[Ll]anguage|Rhymes|[Qq]uotation|Wikipedia|Wiktionary|lemmas|"
    r"Templates|IPA|audio|Hyphenation|spellings|forms\b|[Ww]ords|[Dd]erived|"
    r"[Bb]orrowed|[Ii]nherited|suffixed|prefixed|compounds|senses|usage|[Cc]heck|"
    r"redlinks|headword|[Pp]ronunciation|[Cc]oordinat|[Ll]ink|[Mm]ainten|[Ss]ort|"
    r"[Ee]xamples|[Ss]yllab|homophone|pages|[Ee]ponym|[Cc]alque|[Ss]emantic|"
    r"[Rr]eferences|[Hh]idden|[Ii]nflect|[Ss]pell")


# Wiktionary categories that aren't in its topic tree but are good lists
# (most of the others are places in a county, county seats, and words about
# a country or its politics).
KEEP_TOPICS = re.compile(
    r"^(nationalcapitals|capitalcities|formercapitals|continentsandcontinentalregions|"
    r"valleys|peninsulas|bays|gulfs|hills|seas|straits|ports|bodiesofwater|forests|"
    r"deserts|headlands|capes|mountainpasses|beaches|atolls|plateaus|oceans|volcanoes|"
    r"airports|moonsof[a-z]+|nicknamesfor(cities|countries|places)|officialnamesofcountries|"
    r"browns|greens|reds|blues|yellows|greys|purples|pinks|whites|blacks|oranges|"
    r"(latin|greek|arabic|cyrillic|hebrew)letternames|biologists|linguists|zoologists|"
    r"chemists|physicists|mathematicians|psychologists|geologists|astronomers|botanists|"
    r"archaeologists|anthropologists|politicalparties|allotropes|paradoxes|fractals|"
    r"polynomials|hammers)$")


def _numbers():
    ones = ("zero one two three four five six seven eight nine ten eleven twelve "
            "thirteen fourteen fifteen sixteen seventeen eighteen nineteen").split()
    tens = "twenty thirty forty fifty sixty seventy eighty ninety".split()
    cardinal = ones + [t + ("-" + o if o != "zero" else "") for t in tens for o in ones[:10]]
    cardinal += ["hundred", "thousand", "million", "billion", "trillion"]
    first = {"one": "first", "two": "second", "three": "third", "five": "fifth",
             "eight": "eighth", "nine": "ninth", "twelve": "twelfth"}
    def ordinal(w):
        head, _, last = w.rpartition("-")
        if last in first:
            o = first[last]
        elif last.endswith("y"):
            o = last[:-1] + "ieth"
        else:
            o = last + "th"
        return (head + "-" if head else "") + o
    ordinals = [ordinal(w) for w in cardinal[1:]]
    return cardinal, ordinals


def _roman(n):
    out = ""
    for v, s in ((1000, "M"), (900, "CM"), (500, "D"), (400, "CD"), (100, "C"), (90, "XC"),
                 (50, "L"), (40, "XL"), (10, "X"), (9, "IX"), (5, "V"), (4, "IV"), (1, "I")):
        while n >= v:
            out += s
            n -= v
    return out


# Short exact lists, written out: things a puzzle counts on being complete
# and nothing else. Wiktionary's "Months" also has "Inktober" and "Black
# History Month", and its "Days of the week" is too small to be a list.
# These take the name over from any other list (@planet is the eight, not
# Wikidata's 4,000 exoplanets).
FIXED = {name: words.split("|") for name, words in {
    "month": "January|February|March|April|May|June|July|August|September|"
             "October|November|December",
    "day": "Monday|Tuesday|Wednesday|Thursday|Friday|Saturday|Sunday",
    "season": "spring|summer|autumn|fall|winter",
    "planet": "Mercury|Venus|Earth|Mars|Jupiter|Saturn|Uranus|Neptune",
    "dwarfplanet": "Ceres|Pluto|Haumea|Makemake|Eris",
    "continent": "Africa|Antarctica|Asia|Australia|Europe|North America|South America|Oceania",
    "ocean": "Atlantic|Pacific|Indian|Arctic|Southern",
    "natoalphabet": "Alfa|Alpha|Bravo|Charlie|Delta|Echo|Foxtrot|Golf|Hotel|India|"
                    "Juliett|Juliet|Kilo|Lima|Mike|November|Oscar|Papa|Quebec|Romeo|"
                    "Sierra|Tango|Uniform|Victor|Whiskey|Whisky|X-ray|Xray|Yankee|Zulu",
    "greekletter": "alpha|beta|gamma|delta|epsilon|zeta|eta|theta|iota|kappa|lambda|"
                   "mu|nu|xi|omicron|pi|rho|sigma|tau|upsilon|phi|chi|psi|omega",
    "hebrewletter": "aleph|bet|beth|gimel|dalet|daleth|he|vav|waw|zayin|het|heth|tet|"
                    "teth|yod|yodh|kaf|kaph|lamed|lamedh|mem|nun|samekh|ayin|pe|tsadi|"
                    "tsade|qof|qoph|resh|shin|tav|taw",
    "zodiacsign": "Aries|Taurus|Gemini|Cancer|Leo|Virgo|Libra|Scorpio|Sagittarius|"
                  "Capricorn|Aquarius|Pisces",
    "chinesezodiac": "rat|ox|tiger|rabbit|dragon|snake|horse|goat|sheep|monkey|"
                     "rooster|dog|pig",
    "chesspiece": "king|queen|rook|castle|bishop|knight|pawn",
    "cardsuit": "hearts|diamonds|clubs|spades|heart|diamond|club|spade",
    "cardrank": "ace|two|three|four|five|six|seven|eight|nine|ten|jack|knave|queen|king",
    "pokerhand": "high card|pair|two pair|three of a kind|straight|flush|full house|"
                 "four of a kind|straight flush|royal flush",
    "majorarcana": "The Fool|The Magician|The High Priestess|The Empress|The Emperor|"
                   "The Hierophant|The Lovers|The Chariot|Strength|The Hermit|"
                   "Wheel of Fortune|Justice|The Hanged Man|Death|Temperance|The Devil|"
                   "The Tower|The Star|The Moon|The Sun|Judgement|The World",
    "tarotsuit": "wands|cups|swords|pentacles|coins|batons|staves|wand|cup|sword|pentacle",
    "solfege": "do|re|mi|fa|sol|so|la|ti|si|doh|ray|me|fah|soh|lah|te",
    "note": "A|B|C|D|E|F|G",
    "rainbowcolor": "red|orange|yellow|green|blue|indigo|violet",
    "deadlysin": "pride|greed|wrath|envy|lust|gluttony|sloth",
    "virtue": "prudence|justice|temperance|fortitude|faith|hope|charity",
    "sevendwarfs": "Doc|Grumpy|Happy|Sleepy|Bashful|Sneezy|Dopey",
    "reindeer": "Dasher|Dancer|Prancer|Vixen|Comet|Cupid|Donner|Donder|Blitzen|Rudolph",
    "muse": "Calliope|Clio|Erato|Euterpe|Melpomene|Polyhymnia|Terpsichore|Thalia|Urania",
    "olympian": "Zeus|Hera|Poseidon|Demeter|Athena|Apollo|Artemis|Ares|Aphrodite|"
                "Hephaestus|Hermes|Dionysus|Hestia",
    "apostle": "Peter|Simon|Andrew|James|John|Philip|Bartholomew|Thomas|Matthew|"
               "Thaddeus|Jude|Judas|Judas Iscariot|Matthias|Paul",
    "beatle": "John|Paul|George|Ringo|Lennon|McCartney|Harrison|Starr",
    "sense": "sight|hearing|touch|taste|smell",
    "primarycolor": "red|yellow|blue|green",
}.items()}
FIXED["number"], FIXED["ordinal"] = _numbers()
FIXED["romannumeral"] = [_roman(n) for n in range(1, 4000)]

# Irregular plurals, for the names of Wiktionary's sets ("Birds" is @bird).
IRREGULAR = {"men": "man", "women": "woman", "children": "child", "mice": "mouse",
             "geese": "goose", "teeth": "tooth", "feet": "foot", "lice": "louse",
             "oxen": "ox", "dice": "die", "cacti": "cactus", "fungi": "fungus"}


ES_PLURALS = ("ches", "shes", "sses", "xes", "zes")


def singular(word, nouns):
    if word in IRREGULAR:
        return IRREGULAR[word]
    if word.endswith("ss") or not word.endswith("s") or len(word) < 4:
        return word
    tries = []
    if word.endswith("ies"):
        tries.append(word[:-3] + "y")
    if word.endswith("ves"):
        tries += [word[:-3] + "f", word[:-3] + "fe"]
    # ("Trees" is "tree", though "tre" is a noun too; "foxes" is "fox".)
    if word.endswith(ES_PLURALS):
        tries += [word[:-2], word[:-1]]
    else:
        tries += [word[:-1], word[:-2]]
    for w in tries:
        if w in nouns:
            return w
    return word


def list_name(category, is_set, nouns):
    """The list name for a Wiktionary category: a set of things is named in
    the singular, like Wikidata's ("Birds of prey" is @birdofprey), words
    related to a topic as it is (@cooking)."""
    words = itemdb.normalize(category).split()
    if is_set and words:
        # (The head noun: "moons of Jupiter", "nicknames for cities".)
        head = next((i - 1 for i, w in enumerate(words) if i and w in ("of", "for", "in")),
                    len(words) - 1)
        if words[head] != "people":
            words[head] = singular(words[head], nouns)
    return "".join(words)

# Kinds of topical category whose words are things of that kind ("set":
# birds, "type": kinds of a thing, "name": names of individual ones), as
# opposed to words "related to" the topic.
MEMBER_TYPES = {"set", "type", "name"}


# Sets of these are things of something, not that thing: horse colors
# aren't horses, nor aircraft components aircraft.
PART_HEADS = {"part", "component", "color", "colour", "sound", "tissue", "cut"}
# And sets filed under something they're related to, or only some of are.
NOT_KIND = {("eggs", "birds"), ("biomolecules", "body parts"), ("pome fruits", "shrubs"),
            ("conifers", "shrubs"), ("alliums", "root vegetables"),
            ("grape cultivars", "wines"), ("daturas", "recreational drugs")}


def topic_head(label):
    """The head noun of a topic, singular-ish ("birds of prey" -> "bird",
    "lamiales order plants" -> "plant")."""
    words = re.sub(r"[^a-z ]", " ", label.lower()).split()
    if not words:
        return ""
    at = next((i - 1 for i, w in enumerate(words) if i and w in ("of", "for", "in", "and")),
              len(words) - 1)
    w = words[at]
    if w in IRREGULAR:
        return IRREGULAR[w]
    if len(w) <= 3 or w.endswith("ss") or not w.endswith("s"):
        return w
    if w.endswith("ies"):
        return w[:-3] + "y"
    return w[:-2] if w.endswith(ES_PLURALS) else w[:-1]


def load_topic_tree(path):
    """{label (lowercase): (is a set of things, [parent labels], [partial
    parents])}, from fetch-wiktionary-topics.py. The parents are those the
    topic's things are kinds of, and the partial ones those only some of
    them are (see kind_of_parents)."""
    tree = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            label, types, parents = (line.rstrip("\n").split("\t") + ["", ""])[:3]
            tree[label.lower()] = (bool(set(types.split(",")) & MEMBER_TYPES),
                                   [p.lower() for p in parents.split("|") if p])
    return {label: (is_set,) + kind_of_parents(label, is_set, parents, tree)
            for label, (is_set, parents) in tree.items()}


def kind_of_parents(label, is_set, parents, tree):
    """The parents of a set whose things are things of the parent's kind
    too, and those only some of its things are: camelids are mammals and
    even-toed ungulates, but animal body parts are body parts, not animals,
    and the lamiales are plants, only some of them shrubs (a parent named
    like the set says which kind it is)."""
    if not is_set:
        return parents, []
    head = topic_head(label)
    sets = [p for p in parents if p in tree and tree[p][0] and (label, p) not in NOT_KIND]
    same = [p for p in sets if topic_head(p) == head]
    if head in PART_HEADS:
        return same, []
    if same:
        return same, [p for p in sets if p not in same]
    return sets, []


def topic_nouns(label):
    """The nouns of a topic, singular, for definitions to mention ("spices
    and herbs" -> spice, herb)."""
    out = set()
    for w in re.sub(r"[^a-z ]", " ", label.lower()).split():
        if w not in ("of", "for", "in", "and", "the", "a"):
            out.add(topic_head(w))
    return out


def roll_up(topics, tree, glosses=None):
    """Adds each category's words to the categories above it ("robin" is in
    "Muscicapids", so it's in "Perching birds" and "Birds" too), through
    categories that are sets of things: "Birdwatching" is under "Birds" but
    a binocular isn't a bird. Up a partial parent ("Beech family plants" to
    "Trees") go the words whose definitions say they're one ("any tree of
    the genus Fagus")."""
    names = {}
    for name in topics:
        names.setdefault(name.lower(), name)
    glosses = glosses or {}
    def mentioned(words, parent):
        pattern = re.compile(r"\b(%s)(e?s)?\b" % "|".join(
            re.escape(n) for n in topic_nouns(parent)))
        return {w for w in words if pattern.search(glosses.get(w, ""))}
    out = collections.defaultdict(set)
    for name, words in topics.items():
        out[name] |= words
        key = name.lower()
        if key not in tree or not tree[key][0]:
            continue
        reached = collections.defaultdict(set)
        reached[key] = set(words)
        stack = [(key, set(words))]
        while stack:
            at, ws = stack.pop()
            ups = [(p, ws) for p in tree[at][1]]
            ups += [(p, mentioned(ws, p)) for p in tree[at][2]]
            for p, pw in ups:
                if p not in tree or not tree[p][0]:
                    continue
                new = pw - reached[p]
                if new:
                    reached[p] |= new
                    out[names.get(p, p)] |= new
                    stack.append((p, new))
    return out


def dictionary_words(lists):
    """Dictionary words (lowercase, one word, not names), normalized ->
    as Wiktionary spells them ("dont" -> "don't")."""
    spelled = {}
    for name in ("noun", "verb", "adj", "adv", "prep", "pron", "conj", "det",
                 "intj", "num"):
        for w in lists[name]:
            if w == w.lower() and " " not in w:
                key = itemdb.normalize(w)
                if key and " " not in key:
                    spelled.setdefault(key, w)
    return spelled


def common_words(path, lists, n):
    """@common: the n dictionary words used most in Wikipedia, by the word
    counts of dump-index -w ("count word" lines), most used first."""
    spelled = dictionary_words(lists)
    counted = []
    with open(path, encoding="utf-8") as f:
        for line in f:
            count, _, word = line.rstrip("\n").partition(" ")
            if word in spelled:
                counted.append((-int(count), word))
    counted.sort()
    return [spelled[w] for _, w in counted[:n]]


def unpack_msgpack(data):
    """Decodes MessagePack (the parts wordfreq's files use: arrays, maps,
    strings, small numbers), without the msgpack package."""
    pos = 0
    def take(n):
        nonlocal pos
        pos += n
        return data[pos - n:pos]
    def num(n):
        return int.from_bytes(take(n), "big")
    def value():
        b = take(1)[0]
        if b <= 0x7f:
            return b
        if b >= 0xe0:
            return b - 0x100
        if 0xa0 <= b <= 0xbf:
            return take(b & 0x1f).decode("utf-8")
        if 0x90 <= b <= 0x9f:
            return [value() for _ in range(b & 0x0f)]
        if 0x80 <= b <= 0x8f:
            return {value(): value() for _ in range(b & 0x0f)}
        sized = {0xd9: (1, "s"), 0xda: (2, "s"), 0xdb: (4, "s"), 0xdc: (2, "a"),
                 0xdd: (4, "a"), 0xde: (2, "m"), 0xdf: (4, "m"), 0xcc: (1, "u"),
                 0xcd: (2, "u"), 0xce: (4, "u"), 0xcf: (8, "u")}
        if b == 0xc0:
            return None
        if b in (0xc2, 0xc3):
            return b == 0xc3
        if b not in sized:
            raise ValueError("unsupported MessagePack type 0x%02x" % b)
        size, kind = sized[b]
        n = num(size)
        if kind == "s":
            return take(n).decode("utf-8")
        if kind == "a":
            return [value() for _ in range(n)]
        if kind == "m":
            return {value(): value() for _ in range(n)}
        return n
    return value()


def load_wordfreq(path):
    """wordfreq's word frequencies (large_en.msgpack.gz, from
    github.com/rspeer/wordfreq): [(normalized word, Zipf x 100)], most used
    first. The file is a header and then lists of words, the i-th list
    having the words whose frequency is -i centibels (10^(-i/100)), which
    is Zipf 9 - i/100."""
    with gzip.open(path, "rb") as f:
        packed = unpack_msgpack(f.read())
    header, buckets = packed[0], packed[1:]
    if not isinstance(header, dict) or header.get("format") != "cB":
        raise ValueError("%s isn't a wordfreq cB file" % path)
    out, seen = [], set()
    for i, words in enumerate(buckets):
        for w in words:
            key = itemdb.normalize(w)
            if key and key not in seen:
                seen.add(key)
                out.append((key, 900 - i))
    return out


class Relations:
    """Synonyms, antonyms, kinds of things and abbreviations, for @syn:word,
    @opp:word, @kindof:word and @abbr:word (find-expr reads thesaurus.tsv
    from the list directory):
    "relation:key<TAB>entry" lines, sorted (in C order), where key is the
    word normalized without spaces and entry is normalized. Synonyms and
    antonyms go both ways; a word's kinds are its hyponyms and the words
    that have it as a hypernym ("poodle" is a kind of dog either way).
    Inflected forms are related like their words, as clues have them:
    "parts" to "pieces", "towed" to "pulled", "eggs" to "ova"."""

    # Inflections that pair up, by their tags.
    FORMS = {"noun": [("pl", {"plural"})],
             "verb": [("3s", {"third-person"}), ("ing", {"present", "participle"}),
                      ("past", {"past"})],
             "adj": [("er", {"comparative"}), ("est", {"superlative"})]}

    def __init__(self):
        self.pairs = set()  # (relation, word, word), normalized
        self.forms = collections.defaultdict(lambda: collections.defaultdict(set))

    def add(self, word, where):
        a = itemdb.normalize(word)
        if not a:
            return
        for field, rel, back in (("synonyms", "syn", "syn"), ("antonyms", "opp", "opp"),
                                 ("hyponyms", "kindof", None), ("hypernyms", None, "kindof")):
            for x in where.get(field) or ():
                other = x.get("word") if isinstance(x, dict) else None
                if not other or other.startswith("Thesaurus:") or SYMBOLS.intersection(other):
                    continue
                b = itemdb.normalize(other)
                if not b or b == a:
                    continue
                if rel:
                    self.pairs.add((rel, a, b))
                if back:
                    self.pairs.add((back, b, a))

    # Senses that are a shorter form of another word or phrase, for
    # @abbr:word ("ab" is an abbreviation of "about", "RN" of "Royal Navy").
    SHORT_TAGS = {"abbreviation", "initialism", "acronym", "clipping", "contraction"}

    def add_abbreviation(self, word, sense):
        if not self.SHORT_TAGS.intersection(sense.get("tags") or ()):
            return
        a = itemdb.normalize(word)
        for x in sense.get("alt_of") or sense.get("form_of") or ():
            full = x.get("word") if isinstance(x, dict) else None
            if not full or SYMBOLS.intersection(full):
                continue
            b = itemdb.normalize(full)
            if a and b and len(a.replace(" ", "")) < len(b.replace(" ", "")):
                self.pairs.add(("abbr", b, a))

    def add_cryptic(self, path):
        """Setters' abbreviations (cryptic-abbreviations.txt): "word<TAB>
        abbreviations separated by spaces" lines."""
        count = len(self.pairs)
        with open(path, encoding="utf-8") as f:
            for line in f:
                if line.startswith("#") or "\t" not in line:
                    continue
                word, short = line.rstrip("\n").split("\t", 1)
                b = itemdb.normalize(word)
                for s in short.split():
                    a = itemdb.normalize(s)
                    if a and b:
                        self.pairs.add(("abbr", b, a))
        print("cryptic abbreviations: %d more relations" % (len(self.pairs) - count),
              file=sys.stderr)

    def add_moby(self, path):
        """Synonyms from the Moby Thesaurus II (public domain, Grady Ward):
        "word,synonym,synonym..." lines, taken both ways."""
        count = len(self.pairs)
        with open(path, encoding="latin-1") as f:
            for line in f:
                words = [itemdb.normalize(w) for w in line.strip().split(",")]
                a = words[0] if words else ""
                if not a:
                    continue
                for b in words[1:]:
                    if b and b != a:
                        self.pairs.add(("syn", a, b))
                        self.pairs.add(("syn", b, a))
        print("moby: %d more relations" % (len(self.pairs) - count), file=sys.stderr)

    def add_forms(self, word, entry):
        """The inflected forms of an entry (as make-lists reads them)."""
        kinds = self.FORMS.get(entry.get("pos"))
        a = itemdb.normalize(word)
        if not kinds or not a:
            return
        for form in entry.get("forms") or []:
            tags, text = set(form.get("tags") or []), form.get("form")
            if not text or tags & SKIP_FORM_TAGS or SYMBOLS.intersection(text):
                continue
            for code, want in kinds:
                # ("past" and not "participle": the simple past; a verb's
                # past participle is usually the same.)
                if want <= tags and not (code == "past" and "participle" in tags):
                    f = itemdb.normalize(text)
                    if f and f != a:
                        self.forms[a][code].add(f)

    def write(self, out):
        path = os.path.join(out, "thesaurus.tsv")
        count = 0
        with open(path + ".unsorted", "w", encoding="utf-8") as f:
            def put(rel, a, b):
                f.write("%s:%s\t%s\n" % (rel, a.replace(" ", ""), b))
            for rel, a, b in self.pairs:
                put(rel, a, b)
                count += 1
                fa, fb = self.forms.get(a), self.forms.get(b)
                if not fa or not fb:
                    continue
                for code in fa.keys() & fb.keys():
                    for x in fa[code]:
                        for y in fb[code]:
                            put(rel, x, y)
                            count += 1
        itemdb.sort_file(path + ".unsorted", path, out, key="1,2")
        os.remove(path + ".unsorted")
        print("thesaurus.tsv: %d relations" % count, file=sys.stderr)


def wiktionary_lists(path, out, tree=None, counts=None, common=30000, moby=None,
                     wordfreq=None):
    lists = collections.defaultdict(set)
    topics = collections.defaultdict(set)
    opener = gzip.open if path.endswith(".gz") else open
    entries = 0
    # The definitions, for the web page's "what is this" (lookup-wikt.tsv:
    # "normalized word<TAB>word<TAB>part of speech<TAB>first definition").
    lookup_path = os.path.join(out, "lookup-wikt.unsorted")
    lookup = open(lookup_path, "w", encoding="utf-8")
    relations = Relations()
    glosses = {}  # word -> definitions of its senses in topics, lowercase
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
            relations.add(word, entry)
            relations.add_forms(word, entry)
            for sense in senses:
                relations.add(word, sense)
                relations.add_abbreviation(word, sense)
                for g in sense.get("glosses") or []:
                    gloss = gloss or g
                tags = sense.get("tags") or []
                if "form-of" not in tags and "misspelling" not in tags:
                    for t in tags:
                        if t in TAG_LISTS:
                            lists[TAG_LISTS[t]].add(word)
                # (Topics have things by name: "AKK", the Alaskan Klee Kai,
                # is in @abbreviation, not @dog.)
                if ABBREVIATION_TAGS.intersection(tags):
                    continue
                in_topic = False
                for c in sense.get("categories") or []:
                    name = c.get("name") if isinstance(c, dict) else None
                    if name and not NOT_TOPICS.search(name) and len(name) <= 40:
                        topics[name].add(word)
                        in_topic = True
                if in_topic:  # (for roll_up)
                    text = " ".join(sense.get("glosses") or []).lower()
                    glosses[word] = (glosses.get(word, "") + " " + text)[:600]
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
    if moby:
        relations.add_moby(moby)
    cryptic = os.path.join(os.path.dirname(os.path.abspath(__file__)), "cryptic-abbreviations.txt")
    if os.path.exists(cryptic):
        relations.add_cryptic(cryptic)
    relations.write(out)
    if tree:
        topics = roll_up(topics, tree, glosses)
    # Topical categories with enough words. With the tree, only its topics
    # (and KEEP_TOPICS), named in the singular when they're sets of things.
    nouns = {w.lower() for w in lists["noun"] if " " not in w}
    parts = collections.defaultdict(lambda: (set(), set()))  # name -> (set, related)
    for category, words in topics.items():
        key = category.lower()
        if tree is None:
            is_set = False
        elif key in tree:
            is_set = tree[key][0]
        elif KEEP_TOPICS.match(itemdb.squash(category)):
            is_set = True
        else:
            continue
        name = list_name(category, is_set, nouns)
        if len(words) < 15 or not name.isalnum():
            continue
        parts[name][0 if is_set else 1].update(words)
    # One list per name: sets merge ("Dances" and "Dance" in Wiktionary's
    # other spelling), and words "related to" a topic whose name is a set's
    # are NAMEterms (@dance is dances, @danceterms "choreographer"). The
    # word types and FIXED lists keep their names.
    kinds = {}
    for name, (things, related) in parts.items():
        taken = name in lists or name in FIXED
        if things and not taken:
            write(out, name, things)
            kinds[name] = "set"
        if related:
            rname = name + "terms" if things or taken else name
            write(out, rname, related)
            kinds[rname] = "related"
    print("wiktionary: %d topical lists" % len(kinds), file=sys.stderr)
    # The lists under each (for qualifiers: @bird:birdofprey), and the tag
    # lists for word types (@noun:slang).
    sub = collections.defaultdict(set)
    if tree:
        named = {label: list_name(label, True, nouns) for label, (is_set, *_) in tree.items()
                 if is_set}
        for label, name in named.items():
            if kinds.get(name) != "set":
                continue
            seen, stack = {label}, list(tree[label][1])
            while stack:
                p = stack.pop()
                if p in seen or p not in named:
                    continue
                seen.add(p)
                if kinds.get(named[p]) == "set" and named[p] != name:
                    sub[named[p]].add(name)
                stack.extend(tree[p][1])
    tags = sorted(set(TAG_LISTS.values()) | {"common", "freq"})
    for name in ("noun", "verb", "adj", "adv", "word", "phrase", "name", "intj"):
        sub[name].update(tags)
    # "name<TAB>list under it<TAB>folded": a list under another is folded
    # into it (offered as a qualifier, not on its own, on the web page)
    # unless its name is an everyday word (@dog, not @muscicapid).
    everyday = set()
    if counts:
        everyday = {w.lower() for w in common_words(counts, lists, 10000)}
    with open(os.path.join(out, "sublists.tsv"), "w", encoding="utf-8") as f:
        for name in sorted(sub):
            for s in sorted(sub[name]):
                folded = s not in everyday and s not in tags
                f.write("%s\t%s\t%d\n" % (name, s, folded))
    # Function words have rare noun or adjective senses too ("no ifs, ands or
    # buts"), which would make "@adj @noun" match "and other"; leave them
    # out of the open word classes.
    # (Case doesn't matter: "AND", the logic gate, is a noun.)
    function_words = {w.lower() for name in ("conj", "det", "prep", "pron")
                      for w in lists[name]}
    for name in ("noun", "verb", "adj", "adv"):
        lists[name] = {w for w in lists[name] if w.lower() not in function_words}
    # Lists cut down to the most used with ^N (@common^3000, @noun^500): the
    # order of @common (common.order, by Wikipedia's word counts), and every
    # word's frequency in everyday English from wordfreq (freq.tsv, "word
    # <TAB>Zipf x 100", sorted), which ranks the entries of any list.
    if counts:
        ordered = common_words(counts, lists, common)
        lists["common"] = set(ordered)
        with open(os.path.join(out, "common.order"), "w", encoding="utf-8") as f:
            for w in ordered:
                f.write(itemdb.normalize(w) + "\n")
    if wordfreq:
        # @freq: the dictionary words wordfreq has (all of them; ^N cuts).
        ranked = load_wordfreq(wordfreq)
        spelled = dictionary_words(lists)
        lists["freq"] = {spelled[w] for w, _ in ranked if w in spelled}
        with open(os.path.join(out, "freq.tsv"), "w", encoding="utf-8") as f:
            for w, zipf in sorted(ranked):
                f.write("%s\t%d\n" % (w, zipf))
        print("freq.tsv: %d words" % len(ranked), file=sys.stderr)
    for name, words in lists.items():
        write(out, name, words)
    for name, words in FIXED.items():
        write(out, name, words)
        kinds[name] = "fixed"
    # What each list is, for combine-lists.py: "set" (things), "related"
    # (words about a topic) or "fixed" (FIXED); the word types aren't listed.
    with open(os.path.join(out, "topics.tsv"), "w", encoding="utf-8") as f:
        for name in sorted(kinds):
            f.write("%s\t%s\n" % (name, kinds[name]))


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
    # pron.dict for @rhymes:, @sounds: and @syl: (find-expr reads it from the
    # list directory): "word PH ON EMES", words normalized like the index,
    # with "_" between the words of multi-word entries. (Not pron.txt: that
    # is @pron, the pronouns.)
    count = 0
    with open(path, encoding="utf-8") as f, \
         open(os.path.join(out, "pron.dict.tmp"), "w", encoding="utf-8") as o:
        for line in f:
            line = line.split("#")[0].split()
            if len(line) < 2:
                continue
            word = re.sub(r"\(\d+\)$", "", line[0]).lower().replace("'", "")
            word = "_".join(re.findall(r"[a-z0-9]+", word))
            if word:
                o.write(word + " " + " ".join(line[1:]) + "\n")
                count += 1
    os.replace(os.path.join(out, "pron.dict.tmp"), os.path.join(out, "pron.dict"))
    print("pron.dict: %d pronunciations" % count, file=sys.stderr)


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
    parser.add_argument("--topics", help="Wiktionary's category tree, from "
                        "fetch-wiktionary-topics.py: topical lists get the "
                        "words of their subcategories")
    parser.add_argument("--word-counts", help="how often each word is used, from "
                        "dump-index -w 2000 wiki.index: makes @common")
    parser.add_argument("--common", type=int, default=30000,
                        help="how many words @common has (default 30000)")
    parser.add_argument("--wikidata", help="output of extract-wikidata -c")
    parser.add_argument("--wordfreq", help="wordfreq's large_en.msgpack.gz: "
                        "@freq, and how much words are used, for ^N")
    parser.add_argument("--moby", help="the Moby Thesaurus II (words.txt or "
                        "mthesaur.txt): more synonyms for @syn:")
    parser.add_argument("--cmudict", help="CMU Pronouncing Dictionary "
                        "(cmudict.dict), for @rhymes:, @sounds: and @syl:")
    parser.add_argument("--words", help="word.txt from --wiktionary: aliases "
                        "that are just a word are left out of categories")
    parser.add_argument("outdir")
    args = parser.parse_args()
    os.makedirs(args.outdir, exist_ok=True)
    if args.wiktionary:
        tree = load_topic_tree(args.topics) if args.topics else None
        wiktionary_lists(args.wiktionary, args.outdir, tree, args.word_counts, args.common,
                         args.moby, args.wordfreq)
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
