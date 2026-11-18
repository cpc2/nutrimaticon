#include <deque>
#include <memory>
#include <string>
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

  virtual ~SearchFilter() { }
};

// Best-first search of (index trie node, filter state) pairs, in order of
// decreasing (phrase frequency * restart penalty).
//
// Rather than pushing every child of an expanded node onto the priority
// queue, children are sorted by frequency and stored once in an append-only
// arena; only the best child is queued, and popping a child queues its next
// sibling. Nodes are popped in the same order as with a "push everything"
// queue (a sibling can never outrank the one ahead of it), but the queue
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

  // Diagnostics
  size_t queue_size() const { return heap.size(); }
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

  // A queue entry: the best not-yet-visited child of some expanded node.
  struct Entry {
    double priority;      // scale * count of arena[kid]
    double scale;         // restart penalty applied to this sibling group
    uint64_t kid;         // arena index
    int crumb;            // breadcrumb of the parent (-1 at the root)
    SearchFilter::State state;  // filter state of the parent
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

  void push(Entry const&);
  void pop();

  std::vector<Entry> heap;  // 4-ary max-heap on priority
  std::vector<std::unique_ptr<Kid[]>> chunks;
  uint64_t arena_used;

  std::deque<Crumb> crumbs;
  std::vector<IndexReader::Choice> tmp;
  std::unordered_set<std::string> seen;
  const IndexReader* const reader;
  const SearchFilter* const filter;
  const double restart;
};

// Prints results as "score text" lines, with "# count" progress lines every
// 100000 nodes. With reversed, the search ran on a reversed index, so each
// result is reversed back before printing.
void PrintAll(SearchDriver*, bool reversed = false);
