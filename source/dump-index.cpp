// Dump a Nutrimatic index file in alphabetic order with frequencies.
// Mainly used for debugging index generation.
//
// With -w MIN, prints only single words ("count word"), those seen at least
// MIN times: how often each word starts a phrase, which is how often it's
// used. (For make-lists.py --word-counts, which makes @common.)

#include "index.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>
#include <vector>

static void words(IndexReader const& reader, IndexReader::Node node,
                  int64_t count, int64_t min, std::string* sofar) {
  std::vector<IndexReader::Choice> children;
  reader.children(node, count, CHAR_MIN, CHAR_MAX, &children);
  for (auto const& c : children) {
    if (c.count < min) continue;  // (counts only shrink further on)
    if (c.ch == ' ') {
      if (!sofar->empty())
        printf("%" PRId64 " %s\n", c.count, sofar->c_str());
    } else {
      sofar->push_back(c.ch);
      words(reader, c.next, c.count, min, sofar);
      sofar->pop_back();
    }
  }
}

int main(int argc, char *argv[]) {
  int64_t min = -1;
  if (argc == 4 && !strcmp(argv[1], "-w")) {
    min = strtoll(argv[2], NULL, 10);
    argv += 2;
    argc -= 2;
  }
  if (argc != 2 || min == 0) {
    fprintf(stderr, "usage: %s [-w min_count] input.index\n", argv[0]);
    return 2;
  }

  FILE *fp = fopen(argv[1], "r");
  if (fp == NULL) {
    fprintf(stderr, "error: can't open \"%s\"\n", argv[1]);
    return 1;
  }

  IndexReader reader(fp);
  if (min > 0) {
    std::string sofar;
    words(reader, reader.root(), reader.count(), min, &sofar);
    return 0;
  }
  IndexWalker walker(&reader, reader.root(), reader.count());
  while (walker.text != NULL) {
    printf("%5" PRId64 " [%s]\n", walker.count, walker.text);
    walker.next();
  }

  return 0;
}
