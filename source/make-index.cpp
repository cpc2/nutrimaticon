#include "index.h"
#include "normalize.h"

#include <algorithm>
#include <string>
#include <vector>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

using namespace std;

static const size_t CHAINS_PER_FILE = 1000000;
static const size_t HISTORY_WINDOW_SIZE = 40;
static const size_t TITLE_MULTIPLIER = 10;

static void do_buffer(char *text, int *len, std::vector<string>* out) {
  out->push_back(std::string(text, *len));
  char* space = (char*) memchr(text, ' ', *len);
  if (space == NULL) space = text + *len - 1;
  *len -= space + 1 - text;
  memmove(text, space + 1, *len);
}

// Adds a window of up to HISTORY_WINDOW_SIZE characters starting at each
// word of the line. With reverse, the line is reversed first, so windows
// start at the end of each word (for the reversed index used to search
// patterns constrained at the end).
static void do_line(const char* line, size_t line_len, bool reverse,
                    std::vector<string>* out) {
  std::string text = NormalizeText(line, line_len);
  if (reverse) text = ReverseNormalized(text);

  char buf[HISTORY_WINDOW_SIZE];
  int buflen = 0;
  for (char c : text) {
    if (buflen == sizeof(buf)) do_buffer(buf, &buflen, out);
    if (c != ' ') {
      buf[buflen++] = c;
    } else if (buflen > 0 && buf[buflen - 1] != ' ') {
      buf[buflen++] = ' ';
    }
  }

  while (buflen > 0) do_buffer(buf, &buflen, out);
}

static void write_index(char const* prefix, int num,
                        std::vector<string>* chains) {
  size_t buf_len = strlen(prefix) + 32;
  char filename[buf_len];
  snprintf(filename, buf_len, "%s.%05d.index", prefix, num);
  FILE *fp = fopen(filename, "w");
  if (fp == NULL) {
    fprintf(stderr, "error: can't open \"%s\"\n", filename);
    exit(1);
  }

  IndexWriter writer(fp);
  sort(chains->begin(), chains->end());
  for (size_t i = 0; i < chains->size(); ++i) {
    int same = 0;
    if (i > 0) {
      int len = min((*chains)[i - 1].size(), (*chains)[i].size());
      while (same < len && (*chains)[i - 1][same] == (*chains)[i][same]) ++same;
    }
    writer.next((*chains)[i].c_str(), same, 1);
  }

  writer.next(NULL, 0, 0);
  chains->clear();
  fclose(fp);
}

int main(int argc, char* argv[]) {
  bool reverse = false;
  int arg = 1;
  if (arg < argc && !strcmp(argv[arg], "-r")) {
    reverse = true;
    ++arg;
  }
  if (argc != arg + 1 || argv[arg][0] == '-') {
    fprintf(stderr, "usage: %s [-r] outfileprefix < textfile.txt\n"
                    "  -r  build a reversed index (for patterns that are\n"
                    "      constrained at the end; see find-expr -r)\n",
            argv[0]);
    return 2;
  }
  const char* prefix = argv[arg];

  int filecount = 0;
  char* buf = NULL;
  size_t buf_alloc = 0;
  ssize_t len;
  std::vector<string> chains;
  bool next_line_is_title = false;
  while ((len = getline(&buf, &buf_alloc, stdin)) >= 0) {
    // Handle both output from remove-markup (with BEGIN ARTICLE: and
    // END ARTICLE: lines) and WikiExtractor.py (with <doc ...> and </doc>).
    if (!strncmp(buf, "BEGIN ARTICLE:", 14)) {
      for (size_t i = 0; i < TITLE_MULTIPLIER; ++i)
        do_line(buf + 14, len - 14, reverse, &chains);
    } else if (!strncmp(buf, "<doc ", 5)) {
      next_line_is_title = true;
    } else if (next_line_is_title) {
      for (size_t i = 0; i < TITLE_MULTIPLIER; ++i)
        do_line(buf, len, reverse, &chains);
      next_line_is_title = false;
    } else if (strncmp(buf, "END ARTICLE:", 12) && strncmp(buf, "</doc>", 6)) {
      do_line(buf, len, reverse, &chains);
    }

    if (chains.size() >= CHAINS_PER_FILE)
      write_index(prefix, filecount++, &chains);
  }

  if (chains.size() > 0) write_index(prefix, filecount++, &chains);
  free(buf);
  return 0;
}
