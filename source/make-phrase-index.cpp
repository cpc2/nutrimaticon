// Builds index files from a list of phrases with counts, such as Wikidata
// entity names or Wiktionary entries (see extract-wikidata and
// extract-wiktionary.py), to merge into a text index with merge-indexes.
// Each phrase counts like one occurrence of it in running text (every word
// sequence in it gets the count), but without make-index's 40-character
// window, so long names are indexed whole.
//
// Input lines are "count<TAB>phrase" (or just "phrase", meaning count 1).
// Phrases are normalized like make-index text; duplicates are summed.

#include "index.h"
#include "normalize.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const size_t PHRASES_PER_FILE = 5000000;

static void write_index(char const* prefix, int num,
                        std::unordered_map<std::string, int64_t>* phrases) {
  std::vector<std::pair<std::string, int64_t>> sorted(phrases->begin(),
                                                      phrases->end());
  phrases->clear();
  std::sort(sorted.begin(), sorted.end());

  std::string filename(prefix);
  char suffix[32];
  snprintf(suffix, sizeof(suffix), ".%05d.index", num);
  filename += suffix;
  FILE* fp = fopen(filename.c_str(), "wb");
  if (fp == NULL) {
    fprintf(stderr, "error: can't write \"%s\"\n", filename.c_str());
    exit(1);
  }

  IndexWriter writer(fp);
  for (size_t i = 0; i < sorted.size(); ++i) {
    size_t same = 0;
    if (i > 0) {
      std::string const& a = sorted[i - 1].first;
      std::string const& b = sorted[i].first;
      while (same < a.size() && same < b.size() && a[same] == b[same]) ++same;
    }
    writer.next(sorted[i].first.c_str(), same, sorted[i].second);
  }
  writer.next(NULL, 0, 0);
  fclose(fp);
  fprintf(stderr, "wrote %s (%zu phrases)\n", filename.c_str(), sorted.size());
}

int main(int argc, char* argv[]) {
  bool reverse = false;
  int64_t weight = 1, min_count = 1;
  int arg = 1;
  for (; arg < argc && argv[arg][0] == '-'; ++arg) {
    if (!strcmp(argv[arg], "-r")) {
      reverse = true;
    } else if (!strcmp(argv[arg], "-w") && arg + 1 < argc) {
      weight = atoll(argv[++arg]);
    } else if (!strcmp(argv[arg], "-m") && arg + 1 < argc) {
      min_count = atoll(argv[++arg]);
    } else {
      break;
    }
  }
  if (argc != arg + 1 || weight <= 0) {
    fprintf(stderr,
            "usage: %s [-r] [-w weight] [-m min] outfileprefix < phrases.tsv\n"
            "  input lines: count<TAB>phrase, or just phrase (count 1)\n"
            "  -r         build a reversed index (see find-expr -r)\n"
            "  -w weight  multiply every count by weight\n"
            "  -m min     skip phrases whose (unweighted) count is below min\n",
            argv[0]);
    return 2;
  }
  const char* prefix = argv[arg];

  std::unordered_map<std::string, int64_t> phrases;
  int filecount = 0;
  char* line = NULL;
  size_t line_alloc = 0;
  ssize_t len;
  while ((len = getline(&line, &line_alloc, stdin)) >= 0) {
    const char* text = line;
    int64_t count = 1;
    if (const char* tab = (const char*) memchr(line, '\t', len)) {
      count = atoll(line);
      text = tab + 1;
    }
    if (count < min_count) continue;

    std::string phrase = NormalizeText(text, line + len - text);
    if (phrase.empty()) continue;
    if (reverse) phrase = ReverseNormalized(phrase);

    // Like make-index, count the phrase starting at each of its words, so
    // every word sequence in it gets the count ("nashville predators" also
    // counts for "predators"). This keeps scores the same whether a search
    // runs on the forward or the reversed index.
    for (size_t start = 0; start < phrase.size();) {
      phrases[phrase.substr(start)] += count * weight;
      start = phrase.find(' ', start) + 1;
    }

    if (phrases.size() >= PHRASES_PER_FILE)
      write_index(prefix, filecount++, &phrases);
  }
  free(line);

  if (!phrases.empty()) write_index(prefix, filecount++, &phrases);
  if (filecount == 0) fprintf(stderr, "warning: no phrases, nothing written\n");
  return 0;
}
