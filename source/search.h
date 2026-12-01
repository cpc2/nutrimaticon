#include <string.h>

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct SearchFilter {
  typedef int State;
  virtual bool is_accepting(State state) const = 0;
  virtual bool has_transition(State from, char ch, State* to) const = 0;

  // Cheap pre-check used when a node is expanded: 1 if the transition
  // exists, 0 if not, -1 if it would be expensive to find out. Children
  // answered -1 are queued anyway and checked with has_transition only if
  // the search actually reaches them (most low-frequency ones never are).
  virtual int quick_transition(State from, char ch) const {
    State to;
    return has_transition(from, ch, &to) ? 1 : 0;
  }

  // The characters that might have a transition from a state (any superset
  // of them), so that an expanded node's other children can be skipped
  // without being decoded.
  virtual IndexReader::CharSet next_chars(State from) const {
    return IndexReader::CharSet{{~uint64_t(0), ~uint64_t(0)}};
  }

  virtual ~SearchFilter() { }
};

// Best-first search of (index trie node, filter state) pairs, in order of
// decreasing (phrase frequency * restart penalty).
//
// Rather than pushing every child of an expanded node onto the priority
// queue, children are sorted by frequency and stored once in an append-only
// arena; only the best child is queued, and popping a child queues its next
// sibling. Nodes are popped in the same order as with a "push everything"
// queue (a sibling's priority is never above that of the one ahead of it;
// which of two equal entries comes first can differ), but the queue
// stays proportional to the number of steps rather than steps * fan-out,
// which saves most of the memory and heap-maintenance time.
class SearchDriver {
 public:
  const char* text;
  double score;

  SearchDriver(const IndexReader*,
               const SearchFilter*,
               SearchFilter::State start,
               double restart);

  bool step();
  void next() { while (!step()) ; }

  // Splicing phrases the index doesn't contain whole: after each word, the
  // search can also continue from the index node for the last 1..max_order
  // words (so what follows is judged by how often text continues that
  // way), with this penalty per splice, besides restarting from scratch
  // (the root) with the restart penalty. Off (0) by default.
  void set_context_splicing(double penalty, int max_order) {
    context_penalty = penalty;
    context_order = max_order;
  }

  // Lookahead for patterns whose matches all have at least `letters`
  // letters: each queued node's priority is also multiplied by
  // letter_cost ^ (letters it still has to match), an estimate of what
  // matching them will cost. Plain best-first search otherwise expands
  // every short prefix that scores better than the whole of the best long
  // match (with gaps, that's most of them), and runs out of nodes before it
  // reaches the end of a long phrase. The estimate can't bound the score
  // of what's left, so results come out of order: they're held, and
  // returned best first when the search ends or finish() is called.
  void set_lookahead(double letter_cost, int letters);
  bool holds_results() const { return !lookahead.empty(); }

  // Stops searching: step() returns the held results, best first, and
  // then the end (text == NULL).
  void finish() { finishing = true; }

  // Diagnostics
  size_t queue_size() const { return heap.size() + have_pending; }
  size_t arena_size() const { return arena_used; }

 private:
  // A child of an expanded node, stored in the arena. Siblings are stored
  // contiguously in order of decreasing count; the last one is flagged.
  struct Kid {
    int64_t count;
    uint64_t bits;  // node:48 | ch:8 | flags:8
  };
  static const uint64_t NODE_MASK = (uint64_t(1) << 48) - 1;
  static const uint64_t FLAG_LAST = uint64_t(1) << 56;
  static const uint64_t FLAG_KEEP_STATE = uint64_t(1) << 57;
  static const uint64_t FLAG_SPLICE = uint64_t(1) << 58;  // just restarted

  // A queue entry: the best not-yet-visited child of some expanded node.
  struct Entry {
    double priority;      // scale * count of arena[kid] (* lookahead)
    double scale;         // restart penalty applied to this sibling group
    uint64_t kid;         // arena index
    int crumb;            // breadcrumb of the parent (-1 at the root)
    SearchFilter::State state;  // filter state of the parent
    int letters;          // letters matched up to the parent
  };

  struct Crumb {
    int parent;
    char ch;
  };

  static const size_t CHUNK_BITS = 16;
  static const size_t CHUNK_SIZE = size_t(1) << CHUNK_BITS;
  Kid& kid(uint64_t i) {
    return chunks[i >> CHUNK_BITS][i & (CHUNK_SIZE - 1)];
  }
  uint64_t add_kid(int64_t count, IndexReader::Node node, char ch,
                   uint64_t flags);

  // Queue order: by priority, and among equals the newest child first (so
  // the search follows a phrase to its end before trying others as good).
  static bool before(Entry const& a, Entry const& b) {
    return a.priority < b.priority ||
           (a.priority == b.priority && a.kid < b.kid);
  }
  void push(Entry const&);
  void pop();
  void sink(Entry const&);

  // Looks up the index node for a word sequence (ending in a space).
  struct Context { IndexReader::Node node; int64_t count; };
  bool find_context(std::string const& words, Context* out);
  void push_splices(Entry const& from, IndexReader::Node node, int64_t count,
                    SearchFilter::State state);

  std::vector<Entry> heap;  // 4-ary max-heap, ordered by before()
  // A child that outranked the whole queue when its parent was expanded (as
  // the only child of a node always does): kept out of the queue, since
  // it's almost always the next entry wanted.
  Entry pending;
  bool have_pending = false;
  std::vector<std::unique_ptr<Kid[]>> chunks;
  uint64_t arena_used;

  std::deque<Crumb> crumbs;
  std::vector<IndexReader::Choice> tmp;
  std::unordered_set<std::string> seen;
  const IndexReader* const reader;
  const SearchFilter* const filter;
  const double restart;
  double context_penalty = 0;
  int context_order = 0;
  std::unordered_map<std::string, Context> contexts;
  double ahead(int letters, char ch) const {
    if (lookahead.empty()) return 1.0;
    if (ch != ' ' && ch != '\0') ++letters;
    return lookahead[std::min<size_t>(letters, lookahead.size() - 1)];
  }
  std::vector<double> lookahead;  // by letters matched; empty if off
  typedef std::pair<double, const char*> Held;
  std::vector<Held> held;  // results, a heap ordered by held_before()
  // (Equal scores in alphabetical order, rather than by where the text is
  // in memory.)
  static bool held_before(Held const& a, Held const& b) {
    return a.first < b.first ||
           (a.first == b.first && strcmp(a.second, b.second) > 0);
  }
  bool finishing = false;
  std::vector<IndexReader::Choice> lookup;
};

// Prints results as "score text" lines, with "# count" progress lines every
// 100000 nodes. With reversed, the search ran on a reversed index, so each
// result is reversed back before printing. With keep, only the results it
// says yes to (it sees each in order, as it will be printed).
void PrintAll(SearchDriver*, bool reversed = false,
              std::function<bool(std::string const&)> const& keep = nullptr);
