#include "index.h"
#include "search.h"

#include <assert.h>
#include <limits.h>

#include <algorithm>

using namespace std;

SearchDriver::SearchDriver(const IndexReader* r,
                           const SearchFilter* f,
                           SearchFilter::State start,
                           double rp):
    arena_used(0), reader(r), filter(f), restart(rp) {
  Entry seed;
  seed.scale = 1.0;
  seed.kid = add_kid(reader->count(), reader->root(), '\0',
                     FLAG_LAST | FLAG_KEEP_STATE);
  seed.priority = seed.scale * reader->count();
  seed.crumb = -1;
  seed.state = start;
  push(seed);

  text = NULL;
  score = 0;
}

uint64_t SearchDriver::add_kid(int64_t count, IndexReader::Node node,
                               char ch, uint64_t flags) {
  if ((arena_used & (CHUNK_SIZE - 1)) == 0)
    chunks.emplace_back(new Kid[CHUNK_SIZE]);
  uint64_t i = arena_used++;
  Kid& k = kid(i);
  k.count = count;
  k.bits = (uint64_t(node) & NODE_MASK) |
           (uint64_t((unsigned char) ch) << 48) | flags;
  return i;
}

// 4-ary max-heap: shallower than a binary heap, and the children of a node
// share a cache line or two, which matters once the heap outgrows the cache.
void SearchDriver::push(Entry const& e) {
  size_t i = heap.size();
  heap.push_back(e);
  while (i > 0) {
    size_t parent = (i - 1) / 4;
    if (!(heap[parent].priority < e.priority)) break;
    heap[i] = heap[parent];
    i = parent;
  }
  heap[i] = e;
}

void SearchDriver::pop() {
  const Entry last = heap.back();
  heap.pop_back();
  const size_t n = heap.size();
  if (n == 0) return;

  size_t i = 0;
  for (;;) {
    size_t first = 4 * i + 1;
    if (first >= n) break;
    size_t best = first;
    size_t end = min(first + 4, n);
    for (size_t c = first + 1; c < end; ++c)
      if (heap[best].priority < heap[c].priority) best = c;
    if (!(last.priority < heap[best].priority)) break;
    heap[i] = heap[best];
    i = best;
  }
  heap[i] = last;
}

bool SearchDriver::step() {
  Entry next;
  Kid me;
  char ch;
  SearchFilter::State state;
  for (;;) {
    if (heap.empty()) {
      text = NULL;
      score = 0;
      return true;
    }

    next = heap[0];
    pop();
    me = kid(next.kid);
    ch = (char) ((me.bits >> 48) & 0xFF);

    // Queue the next-best sibling (which is never better than this one).
    if (!(me.bits & FLAG_LAST)) {
      Entry sib = next;
      sib.kid = next.kid + 1;
      sib.priority = sib.scale * kid(sib.kid).count;
      push(sib);
    }

    state = next.state;
    if (me.bits & FLAG_KEEP_STATE) break;
    if (filter->has_transition(next.state, ch, &state)) break;
    // Otherwise this was a deferred child that turns out not to match.
  }

  const int64_t count = me.count;
  const uint64_t node_bits = me.bits & NODE_MASK;
  const IndexReader::Node node =
      (node_bits == NODE_MASK) ? (IndexReader::Node) -1 : node_bits;

  // Expand this node: keep the children the filter (might) accept, best first.
  tmp.clear();
  reader->children(node, count, CHAR_MIN, CHAR_MAX, &tmp);
  size_t valid = 0;
  for (size_t i = 0; i < tmp.size(); ++i) {
    assert(tmp[i].count > 0);
    if (filter->quick_transition(state, tmp[i].ch) != 0) tmp[valid++] = tmp[i];
  }

  if (valid > 0) {
    // Insertion sort by decreasing count (fan-out is at most ~40).
    for (size_t i = 1; i < valid; ++i) {
      IndexReader::Choice c = tmp[i];
      size_t j = i;
      for (; j > 0 && tmp[j - 1].count < c.count; --j) tmp[j] = tmp[j - 1];
      tmp[j] = c;
    }

    Crumb new_crumb;
    new_crumb.parent = next.crumb;
    new_crumb.ch = ch;
    const int crumb = crumbs.size();
    crumbs.push_back(new_crumb);

    uint64_t first = 0;
    for (size_t i = 0; i < valid; ++i) {
      uint64_t k = add_kid(tmp[i].count, tmp[i].next, tmp[i].ch,
                           (i + 1 == valid) ? FLAG_LAST : 0);
      if (i == 0) first = k;
    }

    Entry child;
    child.scale = next.scale;
    child.kid = first;
    child.priority = child.scale * tmp[0].count;
    child.crumb = crumb;
    child.state = state;
    push(child);
  }

  if (filter->is_accepting(state) && next.crumb != -1) {
    size_t len = 0;
    for (int i = next.crumb; i >= 0; i = crumbs[i].parent)
      ++len;

    std::string buffer(len--, ch);
    for (int i = next.crumb; i >= 0 && len > 0; i = crumbs[i].parent)
      buffer[--len] = crumbs[i].ch;
    assert(len == 0);

    auto ib = seen.insert(std::move(buffer));
    if (ib.second) {
      text = ib.first->c_str();
      score = next.priority;
      return true;
    }
  }

  if (restart > 0.0 && ch == ' ' && node != reader->root()) {
    Entry again;
    again.scale = next.scale * count / reader->count() * restart;
    again.kid = add_kid(reader->count(), reader->root(), ch,
                        FLAG_LAST | FLAG_KEEP_STATE);
    again.priority = again.scale * reader->count();
    again.crumb = next.crumb;
    again.state = state;
    push(again);
  }

  return false;
}
