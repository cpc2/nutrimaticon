// Builds a word list for "@name" in patterns (see word-list.h):
//
//   make-list lists/film.list < film-titles.txt
//
// Reads one word or phrase per line (UTF-8), normalizes it like the index
// (lowercase, accents folded, punctuation as word breaks), and writes them
// all as a list file. find-expr looks for lists in a "lists" directory next
// to the index, or in $NUTRIMATIC_LISTS.

#include "normalize.h"
#include "word-list.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <utility>
#include <vector>

int main(int argc, char* argv[]) {
  if (argc != 2) {
    fprintf(stderr, "usage: %s output.list < entries.txt\n", argv[0]);
    return 2;
  }

  // Longer entries are almost all junk (whole sentences) and slow to build.
  const size_t kMaxLength = 100;
  std::vector<std::vector<uint8_t>> entries;
  char* line = NULL;
  size_t alloc = 0;
  ssize_t len;
  long long read = 0, skipped = 0;
  while ((len = getline(&line, &alloc, stdin)) >= 0) {
    ++read;
    std::string text = NormalizeText(line, len);
    while (!text.empty() && text.back() == ' ') text.pop_back();
    if (text.empty() || text.size() > kMaxLength) {
      ++skipped;
      continue;
    }
    std::vector<uint8_t> entry;
    for (char c : text) entry.push_back(WordList::Slot(c));
    entries.push_back(std::move(entry));
  }
  free(line);

  std::string error;
  if (!WordList::Write(std::move(entries), argv[1], &error)) {
    fprintf(stderr, "error: %s\n", error.c_str());
    return 1;
  }
  WordList check;
  if (!check.Open(argv[1], &error)) {
    fprintf(stderr, "error: %s\n", error.c_str());
    return 1;
  }
  fprintf(stderr, "%s: %u entries (%lld lines read, %lld empty or too long)\n",
          argv[1], check.entries(), read, skipped);
  return 0;
}
