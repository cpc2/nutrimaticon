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
  seed.letters = 0;
  push(seed);

  text = NULL;
  score = 0;
}

void SearchDriver::set_lookahead(double letter_cost, int letters) {
  lookahead.clear();
  if (letter_cost <= 0.0 || letter_cost >= 1.0 || letters <= 0) return;
  // lookahead[n] = letter_cost ^ (letters - n), for n letters matched.
  lookahead.assign(letters + 1, 1.0);
  for (int n = letters - 1; n >= 0; --n)
    lookahead[n] = lookahead[n + 1] * letter_cost;
  assert(heap.size() == 1);  // only the seed so far
  heap[0].priority *= ahead(0, '\0');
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
    if (!before(heap[parent], e)) break;
    heap[i] = heap[parent];
    i = parent;
  }
  heap[i] = e;
}

void SearchDriver::pop() {
  const Entry last = heap.back();
  heap.pop_back();
  if (!heap.empty()) sink(last);
}

// Replaces the top entry.
void SearchDriver::sink(Entry const& last) {
  const size_t n = heap.size();
  size_t i = 0;
  for (;;) {
    size_t first = 4 * i + 1;
    if (first >= n) break;
    size_t best = first;
    size_t end = min(first + 4, n);
    for (size_t c = first + 1; c < end; ++c)
      if (before(heap[best], heap[c])) best = c;
    if (!before(last, heap[best])) break;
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
  IndexReader::Node node;
  for (;;) {
    if (have_pending && !heap.empty() && before(pending, heap[0])) {
      push(pending);  // (something queued since then outranks it)
      have_pending = false;
    }
    if (finishing || (heap.empty() && !have_pending)) {
      if (!held.empty()) {
        std::pop_heap(held.begin(), held.end(), held_before);
        score = held.back().first;
        text = held.back().second;
        held.pop_back();
        return true;
      }
      text = NULL;
      score = 0;
      return true;
    }

    const bool queued = !have_pending;
    next = queued ? heap[0] : pending;
    have_pending = false;
    me = kid(next.kid);
    ch = (char) ((me.bits >> 48) & 0xFF);
    node = ((me.bits & NODE_MASK) == NODE_MASK)
               ? (IndexReader::Node) -1 : (me.bits & NODE_MASK);
    reader->prefetch(node);  // (loads while the queue is updated)

    // Queue the next-best sibling (which is never better than this one),
    // in place of this entry if it was in the queue.
    if (!(me.bits & FLAG_LAST)) {
      Entry sib = next;
      sib.kid = next.kid + 1;
      const Kid& k = kid(sib.kid);
      sib.priority = sib.scale * k.count *
                     ahead(sib.letters, (char) ((k.bits >> 48) & 0xFF));
      if (queued) sink(sib); else push(sib);
    } else if (queued) {
      pop();
    }
    if (!heap.empty()) __builtin_prefetch(&kid(heap[0].kid));

    state = next.state;
    if (me.bits & FLAG_KEEP_STATE) break;
    if (filter->has_transition(next.state, ch, &state)) break;
    // Otherwise this was a deferred child that turns out not to match.
  }

  const int64_t count = me.count;
  const int letters = next.letters + (ch != ' ' && ch != '\0');

  // Expand this node: keep the children the filter (might) accept, best first.
  tmp.clear();
  reader->children(node, count, filter->next_chars(state), &tmp);
  size_t valid = 0;
  for (size_t i = 0; i < tmp.size(); ++i) {
    assert(tmp[i].count > 0);
    if (filter->quick_transition(state, tmp[i].ch) != 0) tmp[valid++] = tmp[i];
  }

  if (valid > 0) {
    // Insertion sort by decreasing priority (fan-out is at most ~40).
    if (lookahead.empty()) {
      for (size_t i = 1; i < valid; ++i) {
        IndexReader::Choice c = tmp[i];
        size_t j = i;
        for (; j > 0 && tmp[j - 1].count < c.count; --j) tmp[j] = tmp[j - 1];
        tmp[j] = c;
      }
    } else {
      // (A letter brings the end closer, so it can outrank a space.)
      auto key = [&](IndexReader::Choice const& c) {
        return c.count * ahead(letters, c.ch);
      };
      for (size_t i = 1; i < valid; ++i) {
        IndexReader::Choice c = tmp[i];
        const double kc = key(c);
        size_t j = i;
        for (; j > 0 && key(tmp[j - 1]) < kc; --j) tmp[j] = tmp[j - 1];
        tmp[j] = c;
      }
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
    child.priority = child.scale * tmp[0].count * ahead(letters, tmp[0].ch);
    child.crumb = crumb;
    child.state = state;
    child.letters = letters;
    if (heap.empty() || !before(child, heap[0])) {
      pending = child;
      have_pending = true;
    } else {
      push(child);
    }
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
      const double found = next.scale * count;  // (without the lookahead)
      if (!lookahead.empty()) {
        held.emplace_back(found, ib.first->c_str());
        std::push_heap(held.begin(), held.end(), held_before);
        return false;
      }
      text = ib.first->c_str();
      score = found;
      return true;
    }
  }

  if (ch == ' ' && !(me.bits & FLAG_SPLICE) && node != reader->root())
    push_splices(next, node, count, state);

  return false;
}

// After a word ends, the text so far can be followed by another phrase that
// the index doesn't have joined to it. Queue continuations from the root
// (any phrase, scaled by its overall frequency) and, with context splicing,
// from the nodes for the last few words (scaled by how often those words
// are followed by it), each with a penalty for the splice.
void SearchDriver::push_splices(Entry const& from, IndexReader::Node node,
                                int64_t count, SearchFilter::State state) {
  if (restart > 0.0) {
    Entry again;
    again.scale = from.scale * count / reader->count() * restart;
    again.kid = add_kid(reader->count(), reader->root(), ' ',
                        FLAG_LAST | FLAG_KEEP_STATE | FLAG_SPLICE);
    again.priority = again.scale * reader->count() * ahead(from.letters, ' ');
    again.crumb = from.crumb;
    again.state = state;
    again.letters = from.letters;
    push(again);
  }

  if (context_penalty <= 0.0 || context_order <= 0) return;

  // The last context_order words, from the breadcrumbs (newest first).
  std::string recent;
  int words = 0;
  for (int i = from.crumb; i >= 0; i = crumbs[i].parent) {
    char c = crumbs[i].ch;
    if (c == '\0') break;
    if (c == ' ' && ++words >= context_order) break;
    recent += c;
  }
  std::reverse(recent.begin(), recent.end());
  recent += ' ';

  // Continue from the longest word suffix the index knows ("of blood ",
  // else "blood "), other than where the search already is. (Shorter
  // contexts too would mostly re-explore the same continuations.)
  for (size_t start = 0; start < recent.size();) {
    Context c;
    if (find_context(recent.substr(start), &c) && c.node != node) {
      Entry again;
      again.scale = from.scale * count / c.count * context_penalty;
      again.kid = add_kid(c.count, c.node, ' ',
                          FLAG_LAST | FLAG_KEEP_STATE | FLAG_SPLICE);
      again.priority = again.scale * c.count * ahead(from.letters, ' ');
      again.crumb = from.crumb;
      again.state = state;
      again.letters = from.letters;
      push(again);
      break;
    }
    start = recent.find(' ', start) + 1;
  }
}

bool SearchDriver::find_context(std::string const& words, Context* out) {
  auto found = contexts.find(words);
  if (found == contexts.end()) {
    Context c = {reader->root(), reader->count()};
    for (char ch : words) {
      if (c.node == (IndexReader::Node) -1) break;
      lookup.clear();
      reader->children(c.node, c.count, ch, ch, &lookup);
      if (lookup.empty()) {
        c.node = (IndexReader::Node) -1;
        break;
      }
      c.node = lookup[0].next;
      c.count = lookup[0].count;
    }
    if (contexts.size() >= 200000) contexts.clear();  // bound memory
    found = contexts.emplace(words, c).first;
  }
  *out = found->second;
  return out->node != (IndexReader::Node) -1;
}
