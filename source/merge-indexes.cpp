#include "index.h"

#include <algorithm>
#include <string>
#include <vector>
#include <utility>

#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

using namespace std;

#define DEBUG 0

struct FrequencyCutoffWriter {
  FrequencyCutoffWriter(IndexWriter* out, int min):
      output(out), cutoff(min), output_same(0) {
    words.push_back(make_pair(0, 0));
  }

  void next(const char *text, int same, int64_t count) {
    if (text != NULL) {
      while (same < int(saved.size()) && text[same] == saved[same]) ++same;
      assert(memcmp(saved.c_str(), text, same) == 0);
      assert(strcmp(saved.c_str() + same, text + same) <= 0);
#if DEBUG
      fprintf(stderr, "input: [%.*s|%s] * %d\n", same, text, text+same, count);
#endif
    }

    assert(!words.empty());
    while (words.back().first > (size_t) same) {
      pair<size_t, int64_t> last_word = words.back();
      words.pop_back();

      assert(saved.size() >= last_word.first);
      saved.resize(last_word.first);
      output_same = min(output_same, saved.size());
      if (last_word.second >= cutoff ||
          (last_word.second > 0 && output_same == last_word.first)) {
#if DEBUG
        fprintf(stderr, "output: [%.*s|%s] * %d\n",
            output_same, saved.c_str(),
            saved.c_str()+output_same, last_word.second);
#endif
        output->next(saved.c_str(), output_same, last_word.second);
        output_same = words.back().first;
      } else {
        words.back().second += last_word.second;
        output_same = min(output_same, words.back().first);
      }
    }

    saved.resize(same);
    if (text != NULL) {
      saved.append(text + same);
      while (const char *space = strchr(text + same, ' ')) {
        same = space - text + 1;
        words.push_back(make_pair(same, 0));
      }
    }

    if (!words.empty()) words.back().second += count;
    if (text == NULL) output->next(NULL, 0, 0);
  }

 private:
  IndexWriter* const output;
  const int cutoff;
  size_t output_same;
  std::string saved;
  std::vector<pair<size_t, int64_t> > words;
};

// Walks the inputs together, as one tree with each count summed over them,
// and passes its phrases to the writer in order. A branch whose whole count
// is under the cutoff isn't read: the writer would keep none of the phrases
// in it, and only add their counts to the last word before the branch, as
// it does when they're counted as the phrase that ends where the branch
// starts instead. (Most of the text in index pieces is such branches: long
// phrases that occur once.)
struct Merger {
  Merger(FrequencyCutoffWriter* out, int min): writer(out), cutoff(min) {
    levels.resize(1);
  }

  void add(const IndexReader* reader) {
    Edge root = {0, reader->count(), reader, reader->root()};
    levels[0].edges.push_back(root);
  }

  void run() {
    Branch all = {0, 0, 0, levels[0].edges.size()};
    expand(all, 0, 1);

    std::string text;
    size_t depth = 1, common = 0;  // (common: text shared with the last entry)
    while (depth > 0) {
      Level& level = levels[depth];
      if (level.next == level.branches.size()) {
        --depth;
        continue;
      }

      const Branch branch = level.branches[level.next++];
      text.resize(depth);
      text[depth - 1] = branch.ch;
      common = min(common, depth - 1);
      const int64_t here = expand(branch, depth, depth + 1);
      if (here > 0) {
        writer->next(text.c_str(), common, here);
        common = depth;
      }
      ++depth;
    }
  }

 private:
  struct Edge {
    unsigned char ch;
    int64_t count;
    const IndexReader* reader;
    IndexReader::Node node;
  };
  struct Branch { unsigned char ch; int64_t count; size_t begin, end; };
  struct Level {
    std::vector<Edge> edges;       // of every input at this node, by character
    std::vector<Branch> branches;  // runs of edges with the same character
    size_t next;
  };

  // Sets up levels[to] for the node a branch of levels[from] leads to;
  // returns the count of the phrase that ends at that node, with the
  // branches of it that are under the cutoff (which are left out).
  int64_t expand(Branch const& branch, size_t from, size_t to) {
    if (levels.size() <= to) levels.resize(to + 1);
    Level& level = levels[to];
    level.next = 0;
    level.branches.clear();
    level.edges.clear();

    int64_t here = 0;
    for (size_t i = branch.begin; i < branch.end; ++i) {
      Edge const& in = levels[from].edges[i];
      choices.clear();
      here += in.reader->children(in.node, in.count, CHAR_MIN, CHAR_MAX,
                                  &choices);
      for (IndexReader::Choice const& c : choices) {
        Edge edge = {(unsigned char) c.ch, c.count, in.reader, c.next};
        level.edges.push_back(edge);
      }
    }

    // (Each input's edges are in order already.)
    if (branch.end - branch.begin > 1) {
      std::sort(level.edges.begin(), level.edges.end(),
                [](Edge const& a, Edge const& b) { return a.ch < b.ch; });
    }
    const size_t num = level.edges.size();
    for (size_t i = 0; i < num;) {
      Branch b = {level.edges[i].ch, 0, i, i};
      for (; b.end < num && level.edges[b.end].ch == b.ch; ++b.end)
        b.count += level.edges[b.end].count;
      i = b.end;
      if (b.count < cutoff) {
        here += b.count;
        continue;
      }
      level.branches.push_back(b);
      for (size_t j = b.begin; j < b.end; ++j)
        level.edges[j].reader->prefetch(level.edges[j].node);
    }
    return here;
  }

  FrequencyCutoffWriter* const writer;
  const int cutoff;
  std::vector<Level> levels;
  std::vector<IndexReader::Choice> choices;
};

int main(int argc, char *argv[]) {
  if (argc < 4) {
    fprintf(stderr, "usage: %s min input.index ... out.index\n", argv[0]);
    return 2;
  }

  int cutoff = atoi(argv[1]);
  if (cutoff <= 0) {
    fprintf(stderr, "error: illegal frequency threshold \"%s\"\n", argv[1]);
    return 2;
  }

  std::vector<IndexReader*> inputs;
  for (int i = 2; i < argc - 1; ++i) {
    FILE *fp = fopen(argv[i], "r");
    if (fp == NULL) {
      fprintf(stderr, "error: can't read \"%s\"\n", argv[i]);
      return 1;
    }

    IndexReader* index = new IndexReader(fp);
    if (index->count() == 0)
      fprintf(stderr, "warning: empty input \"%s\"\n", argv[i]);
    inputs.push_back(index);
  }

  if (fopen(argv[argc - 1], "rb") != NULL) {
    fprintf(stderr, "error: output \"%s\" already exists\n", argv[argc - 1]);
    return 1;
  }

  FILE *out = fopen(argv[argc - 1], "wb");
  if (out == NULL) {
    fprintf(stderr, "error: can't write \"%s\"\n", argv[argc - 1]);
    return 1;
  }
  IndexWriter output(out);
  FrequencyCutoffWriter writer(&output, cutoff);
  Merger merger(&writer, cutoff);
  for (IndexReader* index : inputs) merger.add(index);
  merger.run();
  writer.next(NULL, 0, 0);
  return 0;
}
