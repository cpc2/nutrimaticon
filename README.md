# The source for [Nutrimaxxer](https://nutrimaxxer.cpc2.org/), a fork of [Nutrimatic](https://nutrimatic.org/)

### Build from source with system packages (Debian/Ubuntu)

```
sudo apt install build-essential meson ninja-build pkg-config libtre-dev libxml2-dev
meson setup build source --buildtype=release
ninja -C build && meson test -C build
```

This leaves the binaries in `build/`. OpenFST is optional: it's only needed
for `fuzz-expr` (see Testing), which is built when pkg-config finds an
`openfst` package.

### Build from source (the easy scripted way)

(If this doesn't work for you, see the manual steps below.)

On very new systems (e.g. Ubuntu 26.04, with glibc 2.43), the Conan route
currently fails while building gettext, which ConanCenter's recipe for the
`tre` library uses as a build tool; use the system packages above instead.

1. You'll need a working C++ build system; for Debian/Ubuntu:
   ```
   sudo apt install build-essential curl
   ```

2. Install [mise-en-place](https://mise.jdx.dev/) as a tool installer:
   `curl https://mise.run | sh` (or see
   [other install methods](https://mise.jdx.dev/getting-started.html))

3. Run `./dev_setup.py` which will install various dependencies locally

4. Then run `conan build .` which will leave binaries in `build/`

### Build from source (the hard manual way)

(The scripted path above is easier! But maybe that's too magical,
or you don't like mise...)

1. As above, you'll need C++ build tools

2. Use **Python 3.10** (avoids
   [this wikiextractor bug](https://github.com/attardi/wikiextractor/issues/305)
   exposed by
   [this change in Python 3.11](https://github.com/python/cpython/issues/91222))

3. You probably want to set up a
   [Python venv](https://docs.python.org/3/library/venv.html)

4. Install [Conan](https://docs.conan.io/2/) and [CMake](https://cmake.org/):
   `pip install conan==2.34.0 cmake==3.28.3`

5. Configure Conan to build on your machine (if you haven't already)
   ```
   conan profile detect
   conan profile path default  # note the path this outputs
   ```

   Edit the file listed by `conan profile path default` to set
   `compiler.cppstd=17` (or `gnu17`)

6. Install C++ dependencies: `conan install . --build=missing`

7. Then run `conan build .` which will leave binaries in `build/`

### Testing

`build/test-expr` runs end-to-end pattern tests. `build/fuzz-expr [iterations]`
cross-checks the lazy pattern engine used by `find-expr` against the original
OpenFST-based engine (kept only for this purpose; OpenFST is otherwise
optional) on random expressions, and checks anagrams, `=pattern words=` and the
Qat-style operators (`!`, `~`, misprints, lengths, `/letters`)
against brute force.

`source/eval-ranking.py` measures result ranking: given a list of known
puzzle answers (e.g. [past MIT Mystery Hunt answers](https://github.com/dgulotta/mh_answers)),
it runs partial-fill and anagram queries for each and reports where the
answer ranks, separately for single words, phrases the index contains, and
"novel" phrases that have to be spliced together. Use it to check that a
change to scoring, sources or weights actually helps. Query types (`--types`)
cover partial fills, anagrams with and without word lengths, and letter
strings with unknown word breaks; `--cases FILE` runs real queries instead
(one `answer<TAB>query<TAB>source` line each, e.g. the letters a solver
actually extracted, taken from published solutions). `--ignore-spaces` counts
any word breaks of the answer's letters as a hit (hunt answers are entered
without spaces), and `--min-letters`/`--max-letters` pick the answer lengths
(4 to 24 by default).

With a node limit (`NUTRIMATIC_MAX_NODES`, which the web interface sets),
`find-expr` searches patterns of 15 or more letters with a lookahead: each
partial match is also charged an estimated cost for the letters it still has
to match, so the search reaches the end of long phrases instead of spending
its nodes on short prefixes. Those results are sorted and printed when the
search stops. `NUTRIMATIC_LETTER_COST` sets the cost per letter (0.15; 0
turns it off) and `NUTRIMATIC_LOOKAHEAD_MIN` the length it starts at.

`tools/benchmark.sh INDEX tools/bench-queries.txt FIND-EXPR...` compares the
speed and memory use of `find-expr` builds on the same index.

### To build an index

To actually use Nutrimatic, you will need to build an index from Wikipedia.

#### The scripted way

```
tools/build-index.sh /path/to/big/disk/nutrimatic
```

This downloads the latest English Wikipedia, Wikidata and English Wiktionary
dumps, checks them, and does all the steps below, ending with
`final/wiki.index` and `final/wiki.rev.index` (about 1.5 GB each). It needs
about 335 GB of disk space, mostly for the dumps (~185 GB) and intermediate
files, which can be deleted afterwards. Besides the download, expect several
hours of processing on a 16-core machine. Run it with no arguments for the
settings (parallelism, mirrors, dump dates). It can be stopped at any time:
run the same command again and it picks up where it left off.

If the work directory is on a hard drive, set `STAGE` to a directory on an
SSD with ~15 GB free: merging hundreds of index pieces directly from a hard
drive (an SMR one especially) is limited by seeking and can be 10x slower.

#### By hand

1. Download the latest Wikipedia database dump (this is a ~20GB file!):

     ```
     wget https://dumps.wikimedia.org/enwiki/latest/enwiki-latest-pages-articles.xml.bz2
     ```

     (You can also look for a
     [mirror closer to you](https://dumps.wikimedia.org/mirrors.html).)

2. Extract the text from the articles using
   [Wikipedia Extractor](http://medialab.di.unipi.it/wiki/Wikipedia_Extractor)
   (this generates ~12GB, and takes hours!):

     ```
     pip install wikiextractor  # installs into the local virtualenv
     wikiextractor enwiki-latest-pages-articles.xml.bz2
     ```

   (There are probably better extractors these days!)

   This will write many files named `text/??/wiki_??`.

3. Index the text (this generates ~100GB of data, and also takes hours!):

     ```
     find text -type f | xargs cat | build/make-index wikipedia
     ```

   This will write many files named `wikipedia.?????.index`.
   (You can break this up by running `make-index` with different chunks of
   input data, replacing "wikipedia" with unique names each time.)

   Accented letters are folded to plain ASCII ("Pokémon" is indexed as
   "pokemon", "Straße" as "strasse"); older versions split words at them.

4. Optionally (recommended), add the names of everything in
   [Wikidata](https://www.wikidata.org/) (people, places, films, albums,
   species, ...) and every English [Wiktionary](https://en.wiktionary.org/)
   entry (inflections, idioms, phrasal verbs, ...). Puzzle answers are often
   names and set phrases that are rarely mentioned in running text.

     ```
     wget https://dumps.wikimedia.org/wikidatawiki/entities/latest-all.json.bz2
     bzcat latest-all.json.bz2 | build/extract-wikidata > wikidata.tsv

     wget https://dumps.wikimedia.org/enwiktionary/latest/enwiktionary-latest-pages-articles.xml.bz2
     bzcat enwiktionary-latest-pages-articles.xml.bz2 \
       | python3 source/extract-wiktionary.py > wiktionary.tsv

     build/make-phrase-index -w 5 wikidata < wikidata.tsv
     build/make-phrase-index -w 5 wiktionary < wiktionary.tsv
     ```

   The Wikidata dump is ~100GB and extracting it takes a few hours (it's
   mostly decompression; `lbzip2 -dc` is much faster than `bzcat`). Only
   items with at least one Wikipedia article are kept (change with
   `extract-wikidata -s N`), with English and language-neutral labels and
   aliases, counted by how many Wikipedias cover them. `-w 5` multiplies
   counts so that every name survives the frequency cutoff below; raise it
   to rank these sources higher relative to the text.

5. Optionally (recommended), build a reversed index as well, which makes
   patterns that are constrained at the end (like `_*ology`) much faster.
   Repeat steps 3 and 4 with `-r` and different names:

     ```
     find text -type f | xargs cat | build/make-index -r wikipedia-rev
     build/make-phrase-index -r -w 5 wikidata-rev < wikidata.tsv
     build/make-phrase-index -r -w 5 wiktionary-rev < wiktionary.tsv
     ```

6. Merge the indexes; I normally do this in two stages:

     ```
     for x in 0 1 2 3 4 5 6 7 8 9
     do build/merge-indexes 2 wikipedia.????$x.index wiki-merged.$x.index
     done
     ```

     followed by

     ```
     build/merge-indexes 5 wiki-merged.?.index wikidata.*.index \
       wiktionary.*.index wiki-merged.index
     ```

   There's nothing magical about this 10-batch approach, you can use
   any strategy you like. The 2 and 5 numbers are phrase frequency cutoffs
   (how many times a string must occur to be included).

   Merge the reversed indexes the same way into `wiki-merged.rev.index`
   (the name matters: `find-expr` uses `NAME.rev.index` automatically when
   it exists next to `NAME.index`, or pass it with `-r`).

7. Enjoy your new index:

     ```
     build/find-expr wiki-merged.index '<aciimnrttu>'
     ```

### Word lists for @name

Patterns can use `@noun`, `@film` and so on: one whole entry of a word list.
`find-expr` looks for `NAME.list` files in a `lists` directory next to the
index (or in `$NUTRIMATIC_LISTS`). To build the standard lists:

1. Download the English Wiktionary extract from
   [kaikki.org](https://kaikki.org/dictionary/English/) (about 530 MB) for the
   word types (`@noun`, `@verb`, `@adj`, `@word`, ...) and Wiktionary's
   topical categories (`@bird`, `@cheese`, ...), and optionally the
   [CMU Pronouncing Dictionary](https://github.com/cmusphinx/cmudict)
   (`cmudict.dict`) for `@rhymes:`, `@sounds:` and `@syl:`, and the public
   domain [Moby Thesaurus II](https://github.com/words/moby) (`words.txt`,
   25 MB) for more synonyms in `@syn:` than Wiktionary's, and
   [wordfreq](https://github.com/rspeer/wordfreq)'s `large_en.msgpack.gz`
   (1.5 MB, CC BY-SA 4.0) for `@freq` and the most used entries of word
   lists (`@noun^2000`). Words are filed
   in Wiktionary's most specific category ("robin" in "Muscicapids"), so
   also fetch its category tree, for `@bird` to have the words of its
   subcategories (about 30 small pages from the Wiktionary API):

     ```
     source/fetch-wiktionary-topics.py > wiktionary-topics.tsv
     ```

2. For the categories of things (`@film`, `@pokemon`, `@actor`, hundreds
   more), their qualifiers (`@actor:american:male`, `@country:asia`), the
   living things of the tree of life (`@bird:corvid`) and the codes
   (`@elementsymbol`, `@airportcode`), extract the items from the same
   Wikidata dump used for the index (about two hours):

     ```
     zcat latest-all.json.gz | build/extract-wikidata -i > wikidata-items.tsv
     ```

3. Write the entries as text, then build the list files. `@common` (the
   30,000 dictionary words used most) is counted from the index:

     ```
     build/dump-index -w 2000 wiki.index > word-counts.txt
     source/make-lists.py --wiktionary kaikki.org-dictionary-English.jsonl.gz \
         --topics wiktionary-topics.tsv --cmudict cmudict.dict \
         --word-counts word-counts.txt --moby words.txt \
         --wordfreq large_en.msgpack.gz lists-src
     source/make-itemdb.py --common-words lists-src/word.txt \
         --qrank qrank.csv.gz wikidata-items.tsv itemdb-src
     mkdir -p lists
     cp lists-src/pron.dict lists-src/lookup-wikt.tsv lists-src/thesaurus.tsv \
        lists-src/sublists.tsv lists-src/freq.tsv lists-src/common.order \
        itemdb-src/itemdb.bin itemdb-src/qualifiers.tsv \
        itemdb-src/categories.tsv itemdb-src/lookup.tsv lists/
     source/combine-lists.py lists-src itemdb-src/lists > lists.tsv
     while IFS=$'\t' read -r name a b; do
       cat "$a" ${b:+"$b"} | build/make-list lists/$name.list
     done < lists.tsv
     ```

   `qrank.csv.gz` is [QRank](https://qrank.toolforge.org/)'s page views
   of every Wikidata item (`wget
   https://qrank.toolforge.org/download/qrank.csv.gz`), which with the
   number of Wikipedias that cover an item says how well known it is, for
   `@film^100` (the 100 best known) and for anagrams of an entry
   (`<@@film>`, which use the best known 500). Without `--qrank` it's the
   number of Wikipedias alone.

   `itemdb.bin` is what qualified lists are made from, `thesaurus.tsv` is
   for `@syn:`, `@opp:`, `@kindof:` and `@abbr:` (Wiktionary's abbreviations
   and the setters' ones in `source/cryptic-abbreviations.txt`, which
   make-lists.py reads by itself), `lookup*.tsv` and `categories.tsv`
   are for the web page (what a result is, and the list suggestions), and
   `qualifiers.tsv` and `sublists.tsv` (the lists under each, as in
   `@bird:birdofprey`) are for suggesting qualifiers. Any list
   of words or phrases, one per line, can be made into a list file with
   `make-list`. The biggest, `@wikidata` (every name of every item with
   articles in two Wikipedias, about 10 million), takes about 4 GB of memory
   to build and 700 MB on disk.

### Serving the web interface

`web/nutrimaxxer.py` (Nutrimaxxer) is a small web server for the
[nutrimatic.org](https://nutrimatic.org/) style interface. It needs only
Python 3 (no packages), and it serves `web_static/` too:

```
web/nutrimaxxer.py --find-expr build/find-expr --index wiki-merged.index
```

Then open http://localhost:8080/. `NAME.rev.index` next to the index is used
too. Results show up as they are found and fill columns left to right
(scroll sideways, or use the mouse wheel); "more" adds the next 200. Hover a
result for its score and enumeration, and click it to copy it. Press `/` to
jump to the search box; recent searches are offered as you type.

Options: `--port` (default 8080), `--host` (default 127.0.0.1, this machine
only; use 0.0.0.0 to serve your network), `--searches` (searches run at once,
default 3; more wait their turn, first come first served, up to 30, and each
visitor can have 2 running or waiting), and per-search limits `--cpu-seconds`
(30) and `--memory-mb` (3072, not counting the index, which is mapped into
memory), which are set with `prlimit` from util-linux. Each search stops
after 1M index nodes or its CPU time, with a "think harder" link to run it
again with 4x the nodes and 2x the time, up to 3 times. The link is signed
with a key the server keeps in `harder.key` next to the index, so it can't
be asked for directly, and those searches run one at a time. The binary and
index can also be set with `$NUTRIMATIC_FIND_EXPR` and `$NUTRIMATIC_INDEX`.

Every search, on the page or through the API (`/api/search`, `/api/explain`,
`/api/lists`, `/api/qualifiers`; see `usage.html#api`), is logged to
`searches.jsonl` next to the index (`--log FILE`, or `--log none`): one JSON
object per line, with the visitor's address (Cloudflare's
`CF-Connecting-IP` when behind a tunnel), how it ended, and its CPU time. Past
20 MB it moves to `searches.jsonl.1`. To sum it up (searches and CPU time
per address, the most common searches):

```
web/nutrimaxxer.py --report index/searches.jsonl --days 7
```

To put it on a public site, run it behind a reverse proxy, with buffering
off so results stream (for nginx, `proxy_pass http://127.0.0.1:8080;` and
`proxy_buffering off;`).

To use no resources between visits, run it with systemd socket activation:
`web/systemd/` has user units that listen on 127.0.0.1:8642, start the server
on the first request and let it exit after 10 idle minutes (`--idle-exit`).

`tools/deploy.sh HOST` puts the last commit on a server set up that way: it
builds and tests `find-expr` from a clean export of `HEAD`, copies it with
`web/` and `web_static/` to `~/services/nutrimaxxer/releases/DATE-COMMIT` on
HOST, points `~/services/nutrimaxxer/current` at it and stops the server,
which starts again on the next request. The indexes and `lists/` aren't part
of a release: they stay in `~/services/nutrimaxxer/index`, copied there by
hand. Run the script with no arguments for its settings and how to go back
to an older release.

For a public site without an open port, `web/systemd/` also has a unit for a
Cloudflare Tunnel connector
([cloudflared](https://github.com/cloudflare/cloudflared)),
`nutrimaxxer-tunnel.service`, and an example of its config,
`cloudflared-config.example.yml`. The unit runs cloudflared with
`--no-autoupdate`: to update it, replace the binary with a newer release and
`systemctl --user restart nutrimaxxer-tunnel.service`.

### Reproducing public versions

If you want to reproduce historical results from the website, you need
to build an index from the corresponding Wikipedia data dump using
compatible index building and searching logic:

* [nutrimatic.org/2016](https://nutrimatic.org/2016) (Dec 2016 - Feb 2024):
  [historical code](https://github.com/PuzzleTechHub/nutrimatic/tree/0026122178539734d49d5654499879d8fc1709a7)
  with [enwiki-20161101](https://archive.org/details/enwiki-20161101)
  ([discussion](https://github.com/PuzzleTechHub/nutrimatic/issues/14))
* [nutrimatic.org/2024](https://nutrimatic.org/2024) (Feb 2024 - current):
  [main branch](https://github.com/PuzzleTechHub/nutrimatic/)
  with [enwiki-20231201](https://dumps.wikimedia.org/enwiki/20231201/)
