#include "index.h"
#include "search.h"
#include "expr-lazy.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <string>

static void Usage(const char* argv0) {
  fprintf(stderr,
          "usage: %s [-r reversed.index] [-f | -b] input.index expression\n"
          "  -r file  reversed index (from make-index -r), used when the\n"
          "           pattern is much more constrained at its end; by default\n"
          "           NAME.rev.index is used if it exists for NAME.index\n"
          "  -f       always search forward\n"
          "  -b       always search backward (needs a reversed index)\n",
          argv0);
  exit(2);
}

int main(int argc, char *argv[]) {
  std::string reversed_path;
  bool explicit_reversed = false, force_forward = false, force_backward = false;
  int arg = 1;
  for (; arg < argc && argv[arg][0] == '-' && argv[arg][1] != '\0'; ++arg) {
    if (!strcmp(argv[arg], "-r") && arg + 1 < argc) {
      reversed_path = argv[++arg];
      explicit_reversed = true;
    } else if (!strcmp(argv[arg], "-f")) {
      force_forward = true;
    } else if (!strcmp(argv[arg], "-b")) {
      force_backward = true;
    } else {
      Usage(argv[0]);
    }
  }
  if (argc != arg + 2 || strlen(argv[arg + 1]) == 0) Usage(argv[0]);
  const char* index_path = argv[arg];
  const char* expr = argv[arg + 1];

  // Matches must end with a space, so they are complete words.
  LazyExprFilter filter;
  const char *p = filter.Parse(expr, true);
  if (p == NULL || *p != '\0') {
    fprintf(stderr, "error: can't parse \"%s\"\n", p ? p : expr);
    return 2;
  }

  if (!explicit_reversed) {
    std::string path(index_path);
    const std::string suffix = ".index";
    if (path.size() > suffix.size() &&
        path.compare(path.size() - suffix.size(), suffix.size(), suffix) == 0) {
      std::string candidate =
          path.substr(0, path.size() - suffix.size()) + ".rev.index";
      if (access(candidate.c_str(), R_OK) == 0) reversed_path = candidate;
    }
  }

  bool backward = false;
  if (force_backward) {
    if (reversed_path.empty()) {
      fprintf(stderr, "error: -b needs a reversed index (-r)\n");
      return 2;
    }
    backward = true;
  } else if (!force_forward && !reversed_path.empty()) {
    backward = filter.PreferReversed();
  }

  const char* path = backward ? reversed_path.c_str() : index_path;
  FILE *fp = fopen(path, "rb");
  if (fp == NULL) {
    fprintf(stderr, "error: can't open \"%s\"\n", path);
    return 1;
  }

  if (backward) filter.SetReversed(true);
  if (getenv("NUTRIMATIC_DEBUG") != NULL)
    fprintf(stderr, "searching %s\n", backward ? "backward" : "forward");

  // Splicing phrases the index doesn't contain whole (see SearchDriver).
  // Context splicing is off by default: in eval-ranking.py it helped a
  // little when word lengths are known, but hurt queries without word
  // breaks (the most common final step in real hunts), by making it cheap
  // to split off junk single letters. On the full English Wikipedia index,
  // novel answers from real hunt solutions ranked first 92.7% of the time
  // with root splicing and 78.0% with context splicing.
  // NUTRIMATIC_SPLICE=context turns it on; the other variables are for
  // tuning experiments.
  auto env_double = [](const char* name, double def) {
    const char* v = getenv(name);
    return (v != NULL && *v != '\0') ? atof(v) : def;
  };
  const double root_penalty = env_double("NUTRIMATIC_RESTART", 1e-6);
  const double context_penalty = env_double("NUTRIMATIC_SPLICE_PENALTY", 1e-2);
  // (Longer contexts ranked no better in eval-ranking.py, and cost more.)
  const int context_order = (int) env_double("NUTRIMATIC_SPLICE_ORDER", 1);
  const char* splice = getenv("NUTRIMATIC_SPLICE");
  const bool use_context = (splice != NULL && !strcmp(splice, "context"));

  IndexReader reader(fp);
  SearchDriver driver(&reader, &filter, filter.start(), root_penalty);
  if (use_context) driver.set_context_splicing(context_penalty, context_order);
  PrintAll(&driver, backward);
  if (getenv("NUTRIMATIC_DEBUG") != NULL) filter.PrintStats(stderr);
  return 0;
}
