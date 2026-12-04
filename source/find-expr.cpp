#include "index.h"
#include "search.h"
#include "expr-lazy.h"
#include "normalize.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <map>
#include <new>
#include <string>
#include <utility>
#include <vector>

static void Usage(const char* argv0) {
  fprintf(stderr,
          "usage: %s [-r reversed.index] [-f | -b] [-l what:N] input.index expression\n"
          "       %s -x text input.index expression\n"
          "  -r file  reversed index (from make-index -r), used when the\n"
          "           pattern is much more constrained at its end; by default\n"
          "           NAME.rev.index is used if it exists for NAME.index\n"
          "  -f       always search forward\n"
          "  -b       always search backward (needs a reversed index)\n"
          "  -x text  don't search: print which entries of the expression's\n"
          "           @lists this match of it is made of (list=entry, with\n"
          "           tabs between, a line for each way), if it says\n"
          "  -l first:N, -l last:N, -l word:N\n"
          "           at most N results with the same first word, last word,\n"
          "           or any word in common (a group can say it too:\n"
          "           {X:_+}^3 is at most 3 results per text X captures)\n",
          argv0, argv0);
  exit(2);
}

int main(int argc, char *argv[]) {
  std::string reversed_path;
  const char* explain = NULL;
  bool explicit_reversed = false, force_forward = false, force_backward = false;
  std::vector<std::pair<std::string, int>> word_limits;  // (-l first:3...)
  int arg = 1;
  for (; arg < argc && argv[arg][0] == '-' && argv[arg][1] != '\0'; ++arg) {
    if (!strcmp(argv[arg], "-r") && arg + 1 < argc) {
      reversed_path = argv[++arg];
      explicit_reversed = true;
    } else if (!strcmp(argv[arg], "-f")) {
      force_forward = true;
    } else if (!strcmp(argv[arg], "-b")) {
      force_backward = true;
    } else if (!strcmp(argv[arg], "-x") && arg + 1 < argc) {
      explain = argv[++arg];
    } else if (!strcmp(argv[arg], "-l") && arg + 1 < argc) {
      const std::string limit = argv[++arg];
      const size_t colon = limit.find(':');
      const std::string what = limit.substr(0, colon);
      const int n = colon == std::string::npos ? 0 : atoi(limit.c_str() + colon + 1);
      if ((what != "first" && what != "last" && what != "word") || n < 1) Usage(argv[0]);
      word_limits.emplace_back(what, n);
    } else {
      Usage(argv[0]);
    }
  }
  if (argc != arg + 2 || strlen(argv[arg + 1]) == 0) Usage(argv[0]);
  const char* index_path = argv[arg];
  const char* expr = argv[arg + 1];

  // Word lists ("@name") are in $NUTRIMATIC_LISTS, or else in "lists" next
  // to the index.
  LazyExprFilter filter;
  std::string filter_dir;
  const char* lists = getenv("NUTRIMATIC_LISTS");
  if (lists != NULL && *lists != '\0') {
    filter_dir = lists;
  } else {
    std::string dir(index_path);
    size_t slash = dir.rfind('/');
    filter_dir = (slash == std::string::npos) ? "lists" : dir.substr(0, slash) + "/lists";
  }
  filter.SetListDirectory(filter_dir);

  if (explain != NULL) {
    std::string text = NormalizeText(explain, strlen(explain));
    if (!text.empty()) text.pop_back();  // (the final space)
    for (LazyExprFilter::Parts const& parts : filter.Explain(expr, text, 3)) {
      for (size_t i = 0; i < parts.size(); ++i)
        printf("%s%s=%s", i ? "\t" : "", parts[i].first.c_str(),
               parts[i].second.c_str());
      printf("\n");
    }
    return 0;
  }

  // Matches must end with a space, so they are complete words.
  const char *p = filter.Parse(expr, true);
  if (p == NULL || *p != '\0') {
    if (!filter.Error().empty()) {
      fprintf(stderr, "error: %s\n", filter.Error().c_str());
    } else {
      fprintf(stderr, "error: can't parse \"%s\"\n", p ? p : expr);
    }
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

  // Lookahead for long patterns (see SearchDriver::set_lookahead). It holds
  // results until the search stops, so it's only on with a node limit
  // (NUTRIMATIC_MAX_NODES, which nutrimaxxer.py sets). On the full English
  // Wikipedia index with 1M nodes, cost 0.15 found 83.8% of 15-40 letter
  // cluephrases with 30% of their letters unknown (68.3% without), ranked
  // 57.8% of real hunt cases with 25% of letters unknown first (54.7%), and
  // more novel anagram answers (31.4% first, from 24.8%), without changing
  // short queries. (Costs 0.1-0.3 did about as well; 0.03 was too strong.)
  // NUTRIMATIC_LETTER_COST=0 turns it off.
  const double letter_cost = env_double("NUTRIMATIC_LETTER_COST", 0.15);
  const int lookahead_min = (int) env_double("NUTRIMATIC_LOOKAHEAD_MIN", 15);
  const char* max_nodes = getenv("NUTRIMATIC_MAX_NODES");
  if (max_nodes != NULL && atoll(max_nodes) > 0) {
    const int letters = filter.MinLetters();
    if (letters >= lookahead_min && letters < 1000)
      driver.set_lookahead(letter_cost, letters);
  }
  // Limits on results that share a word or a group's capture: a result
  // counts against each of its keys ("first:anna", "group A:kid"), and is
  // left out once one of them has had its share.
  const std::vector<std::pair<char, int>> group_limits = filter.GroupLimits();
  LazyExprFilter capturer;  // (Capture parses the pattern again and again)
  if (!group_limits.empty()) capturer.SetListDirectory(filter_dir);
  std::map<std::string, int> seen;
  auto keep = [&](std::string const& text) {
    std::vector<std::pair<std::string, int>> keys;
    for (auto const& limit : word_limits) {
      std::vector<std::string> words;
      for (size_t at = 0, space; at < text.size(); at = space + 1) {
        space = text.find(' ', at);
        if (space == std::string::npos) space = text.size();
        if (space > at) words.push_back(text.substr(at, space - at));
      }
      if (words.empty()) continue;
      if (limit.first == "first") keys.emplace_back("first:" + words.front(), limit.second);
      if (limit.first == "last") keys.emplace_back("last:" + words.back(), limit.second);
      if (limit.first == "word")
        for (std::string const& w : words) keys.emplace_back("word:" + w, limit.second);
    }
    for (auto const& limit : group_limits) {
      const std::string got = capturer.Capture(expr, text, limit.first);
      if (!got.empty())
        keys.emplace_back(std::string("group ") + limit.first + ":" + got, limit.second);
    }
    for (auto const& k : keys)
      if (seen[k.first] >= k.second) return false;
    for (auto const& k : keys) ++seen[k.first];
    return true;
  };
  const bool limited = !word_limits.empty() || !group_limits.empty();
  try {
    PrintAll(&driver, backward, limited ? std::function<bool(std::string const&)>(keep) : nullptr);
  } catch (std::bad_alloc const&) {  // (under a memory limit, as on the web)
    fflush(stdout);
    fprintf(stderr, "error: this search ran out of memory; "
                    "try a more specific pattern\n");
    return 3;
  }
  if (getenv("NUTRIMATIC_DEBUG") != NULL) filter.PrintStats(stderr);
  return 0;
}
