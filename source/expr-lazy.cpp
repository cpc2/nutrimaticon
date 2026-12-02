#include "index.h"
#include "search.h"
#include "expr-lazy.h"
#include "word-list.h"
#include "item-db.h"

#include <assert.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace {

typedef int Id;

enum Kind : unsigned char {
  K_EMPTY,  // matches nothing
  K_EPS,    // matches the empty string
  K_SET,    // one character from a set
  K_CAT,    // a then b
  K_OR,     // any of kids
  K_AND,    // all of kids
  K_STAR,   // a, zero or more times
  K_PERM,   // anagram: a = index into perm_parts, kids = packed part counts
  K_VAR,    // pattern-word letter: a = variable (0-25)
  K_EXCL,   // term a, whose variables can't be any of the letters in set
  K_NOT,    // anything a doesn't match
  K_HAM,    // a string a matches with exactly one letter changed (misprint)
  K_DICT,   // the rest of an entry of word list a, from its node b
  K_GREF,   // an occurrence of group a ({X}), not yet captured
  K_GCAP,   // capturing group kids[0]: inner a, then the rest b (see Cat)
  K_GLIT,   // the rest of captured text a (see texts), from position b
            // (backwards from its end if set is 1)
  K_INS,    // container: the rest of outer a with a string of b inside it,
            // which can start here if set is 1 (see Ins)
  K_DEL,    // deletion: the rest of outer a with a string of b taken out
            // further on, or any of kids, a's states with one taken out
            // here (see Del)
};

// Containers (A%B) and deletions (A\B), for cryptic wordplay. A%B matches
// x y z where A matches x z and B matches y, with x and z each having a
// letter: "stopped" is "sped" around "top". The state is the rest of A,
// and once A has read a letter, B can start: deriving by c gives the rest
// of B (B derived by c) followed by the rest of A, which must still have a
// letter. A\B matches x z where A matches x y z and B matches y (with a
// letter): "rain" is "brain" without "b". Taking y out "here" means going
// on from A's state after y, so each deletion state carries those states
// (found by reading A and B together until B ends); after one is taken,
// the match is the rest of A as it is. Neither can have groups or pattern
// words in it.

// Groups ({X:pattern} and {X}) are strings captured once and repeated.
// Every occurrence of a group matches the same string, which the group's
// pattern must match, and whichever occurrence the matching reaches first
// captures it. A capture in progress is a K_GCAP term holding what it has
// read so far (kids[1], an id in a shared table of texts) and everything
// after it: Cat moves whatever follows a capture into it, so when the
// capture ends, every other occurrence (which can only be in the rest, as
// the parser keeps each group's occurrences on one side of &, inside one
// anagram...) becomes that text (K_GLIT).
//
// An occurrence can also be the group reversed ({~X}, or X under ~) or
// misprinted ({`X}), each its own group id (see GroupRev): they capture
// with the group's pattern reversed or misprinted, and when one captures,
// the others become the text read the other way round, or a misprint of
// it (and a misprinted occurrence that captured makes the rest a misprint
// of what it read that the pattern also matches). So reversing a pattern
// (for searching backward) only needs to swap the reversed ids.

// Pattern-word letters (written inside =...=, as in "=abccba=") stand for
// one letter each: the same variable is always the same letter, and
// different variables are different letters. They're matched by
// substitution: deriving by a letter c that a variable v consumes replaces
// every remaining v in the whole state with c, and adds c to the state's
// used letters (a K_EXCL around the rest), which no other variable may be.
// Keeping the used letters apart from the term lets states that differ only
// in which letters are used share the rest of their structure.

const Id EMPTY = 0;
const Id EPS = 1;

// The index only contains lowercase letters, digits and spaces. Letters come
// first so the liveness search tries to finish words before adding spaces.
const int NSLOTS = 37;
const uint64_t LETTERS = (uint64_t(1) << 26) - 1;
const uint64_t ALL_SLOTS = (uint64_t(1) << NSLOTS) - 1;
const uint64_t NONSPACE = ALL_SLOTS & ~(uint64_t(1) << 36);

int SlotOf(unsigned char c) {
  if (c >= 'a' && c <= 'z') return c - 'a';
  if (c >= '0' && c <= '9') return 26 + (c - '0');
  if (c == ' ') return 36;
  return -1;
}

struct Node {
  Kind kind;
  bool nullable;
  bool has_and;        // contains K_AND somewhere (only then can it be empty)
  bool has_var;        // contains K_VAR somewhere (derived by substitution)
  bool has_group;      // contains K_GREF or K_GCAP somewhere
  bool wide;           // its transition table row has every slot
  uint32_t vars;       // the variables it contains, a bit each
  signed char live;    // 0 = unknown, 1 = live, 2 = assumed live, -1 = dead
  uint64_t set;        // K_SET: bit per slot
  uint64_t first;      // slots that might start a match (a superset)
  Id a, b;             // K_CAT: a b; K_STAR: a
  std::vector<Id> kids;
  int64_t trans;       // offset into the transition table, or -1
  uint32_t visit;      // liveness search generation
  uint64_t hash;
};

inline uint64_t Mix(uint64_t h, uint64_t v) {
  h ^= v + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2);
  return h * 0xff51afd7ed558ccdULL;
}

const Id UNKNOWN = -2;  // transition not computed yet

inline bool SameNode(Node const& a, Node const& b) {
  return a.hash == b.hash && a.kind == b.kind && a.set == b.set &&
         a.a == b.a && a.b == b.b && a.kids == b.kids;
}

// Open-addressing hash set of node ids (for hash-consing), keyed by the
// nodes' contents. Stores part of each hash inline to avoid touching nodes.
class NodeSet {
 public:
  NodeSet() : slots(1024), mask(1023), count(0) {}

  // Returns the id of an existing node equal to probe, or -1.
  Id Find(std::vector<Node> const& nodes, Node const& probe) const {
    for (size_t i = probe.hash & mask;; i = (i + 1) & mask) {
      Slot const& s = slots[i];
      if (s.id < 0) return -1;
      if (s.tag == uint32_t(probe.hash >> 32) && SameNode(nodes[s.id], probe))
        return s.id;
    }
  }

  void Insert(std::vector<Node> const& nodes, Id id) {
    if (2 * (count + 1) > slots.size()) {
      std::vector<Slot> old;
      old.swap(slots);
      slots.assign(old.size() * 2, Slot());
      mask = slots.size() - 1;
      for (Slot const& s : old) if (s.id >= 0) Place(s);
    }
    uint64_t h = nodes[id].hash;
    Place(Slot{uint32_t(h >> 32), id, h});
    ++count;
  }

 private:
  struct Slot {
    uint32_t tag = 0;
    Id id = -1;
    uint64_t hash = 0;
  };

  void Place(Slot const& in) {
    size_t i = in.hash & mask;
    while (slots[i].id >= 0) i = (i + 1) & mask;
    slots[i] = in;
  }

  std::vector<Slot> slots;
  size_t mask, count;
};

// Transition table storage: rows of NSLOTS entries, or for terms that few
// characters can start a match of (most terms of anagrams and word lists),
// just an entry for each of those. Allocated in chunks so growing it never
// copies existing rows.
class TransTable {
 public:
  int64_t AddRow(int size) {
    if (chunks.empty() || fill + size > CHUNK) {
      chunks.emplace_back(new int[CHUNK]);
      fill = 0;
    }
    int* row = chunks.back().get() + fill;
    std::fill(row, row + size, UNKNOWN);
    const int64_t at = int64_t(chunks.size() - 1) * CHUNK + fill;
    fill += size;
    used += size;
    return at;
  }
  int& at(int64_t row, int i) { return chunks[row / CHUNK][row % CHUNK + i]; }
  int64_t size() const { return used; }

 private:
  static const int64_t CHUNK = 1 << 17;
  std::vector<std::unique_ptr<int[]>> chunks;
  int64_t fill = 0, used = 0;
};

// The letters of a word list's entries, for anagrams of an entry (<@@list>):
// each entry's letters, in a fixed order, as a path in a tree. An anagram's
// state is the letters it has used; the tree says whether some entry has
// them all, and what else such entries have. (Commoner letters come first
// in the order, so they're matched near the root, and rarer ones are in few
// branches: the entries with some letters are found without reading many
// of the others.)
class LetterTree {
 public:
  static const int kLetters = NSLOTS - 1;  // (spaces don't count)
  // Entries with fewer or more letters than these are left out: one or two
  // letters are in most lists (films called "M" and "Up"), and with those
  // nearly anything is an anagram of an entry and some other letters.
  // (Long ones also make a search slow: the more letters an entry has, the
  // more beginnings of phrases could go on to be anagrams of it.)
  static const int kMinSize = 3, kMaxSize = 16;

  explicit LetterTree(WordList const& list) {
    std::vector<std::string> all;  // each entry's letters, as ranks in order
    uint8_t counts[kLetters] = {0};
    Collect(list, list.root(false), counts, 0, &all);
    std::sort(all.begin(), all.end());
    all.erase(std::unique(all.begin(), all.end()), all.end());
    nodes.emplace_back();
    if (!all.empty()) Fill(0, all, 0, all.size(), 0);
  }

  // What the entries with some letters (and `spare` others) are like.
  struct Found {
    bool some = false;    // there are such entries
    bool whole = false;   // ...and one has nothing but those
    uint64_t more = 0;    // the slots of letters they have besides (a superset)
    int least = INT_MAX;  // the fewest letters one has besides
  };

  // (used: how many of each slot's letter, total in all.)
  Found Find(const uint8_t* used, int total, int spare) const {
    Found out;
    if (total + spare > kMaxSize) return out;
    Query q;
    q.size = total + spare;
    q.num = 0;
    for (int r = 0; r < kLetters; ++r)
      for (int i = 0; i < used[SlotOfRank(r)]; ++i) q.need[q.num++] = r;
    uint64_t rest = 0;
    for (int i = q.num; i-- > 0;) {
      rest |= uint64_t(1) << SlotOfRank(q.need[i]);
      q.rest[i] = rest;
    }
    Walk(0, 0, 0, q, &out);
    return out;
  }

 private:
  struct TNode {
    uint64_t below = 0;  // the slots of the letters under this node
    uint64_t sizes = 0;  // bit n: an entry with n letters ends here or below
    uint32_t kids = 0;   // its children are nodes kids to kids + num - 1
    uint8_t num = 0, rank = 0, slot = 0;  // (the letter that leads here)
  };

  struct Query {
    int size, num;
    uint8_t need[kMaxSize];   // the ranks of the letters used, in order
    uint64_t rest[kMaxSize];  // the slots of need[i] and those after it
  };

  static int SlotOfRank(int rank) {
    static const char kOrder[] = "eaiotnrslcdumhgpbyfkvwzxjq0123456789";
    return SlotOf(kOrder[rank]);
  }

  static void Collect(WordList const& list, uint32_t node, uint8_t* counts,
                      int total, std::vector<std::string>* all) {
    const uint64_t mask = list.mask(node);
    if (WordList::terminal(mask) && total >= kMinSize) {
      std::string letters;
      for (int r = 0; r < kLetters; ++r)
        letters.append(counts[SlotOfRank(r)], char(r));
      all->push_back(letters);
    }
    for (uint64_t rem = mask & ALL_SLOTS; rem != 0; rem &= rem - 1) {
      const int slot = __builtin_ctzll(rem);
      const uint32_t next = list.child(node, slot);
      if (slot == kLetters) {
        Collect(list, next, counts, total, all);
      } else if (total < kMaxSize) {
        ++counts[slot];
        Collect(list, next, counts, total + 1, all);
        --counts[slot];
      }
    }
  }

  // Makes the tree under node `at` for all[lo..hi), which are sorted and
  // the same up to `depth`.
  void Fill(uint32_t at, std::vector<std::string> const& all, size_t lo,
            size_t hi, size_t depth) {
    uint64_t sizes = 0, below = 0;
    if (all[lo].size() == depth) {  // (the one that ends here is first)
      sizes |= uint64_t(1) << depth;
      ++lo;
    }
    const uint32_t kids = nodes.size();
    uint32_t num = 0;
    for (size_t i = lo; i < hi; ++i)
      if (i == lo || all[i][depth] != all[i - 1][depth]) ++num;
    nodes.resize(kids + num);
    uint32_t kid = kids;
    for (size_t i = lo; i < hi; ++kid) {
      size_t j = i;
      while (j < hi && all[j][depth] == all[i][depth]) ++j;
      const uint8_t rank = all[i][depth];
      nodes[kid].rank = rank;
      nodes[kid].slot = SlotOfRank(rank);
      Fill(kid, all, i, j, depth + 1);
      sizes |= nodes[kid].sizes;
      below |= nodes[kid].below | uint64_t(1) << SlotOfRank(rank);
      i = j;
    }
    nodes[at].kids = kids;
    nodes[at].num = num;
    nodes[at].sizes = sizes;
    nodes[at].below = below;
  }

  // Looks under node `at`, where need[0..i) have been matched and the
  // letters in `passed` are there besides.
  void Walk(uint32_t at, int i, uint64_t passed, Query const& q,
            Found* out) const {
    TNode const& node = nodes[at];
    if (i == q.num) {  // every entry from here on has the letters
      const uint64_t sizes = node.sizes >> q.size;
      if (sizes == 0) return;
      out->some = true;
      if (sizes & 1) out->whole = true;
      out->least = std::min(out->least, __builtin_ctzll(sizes));
      if (sizes >> 1) out->more |= passed | node.below;
      return;
    }
    for (uint32_t k = node.kids; k < node.kids + node.num; ++k) {
      TNode const& kid = nodes[k];
      if (kid.rank > q.need[i]) break;  // (need[i] would have come by now)
      const uint64_t has = kid.below | uint64_t(1) << kid.slot;
      if ((q.rest[i] & ~has) != 0 || (kid.sizes >> q.size) == 0) continue;
      if (kid.rank == q.need[i]) {
        Walk(k, i + 1, passed, q, out);
      } else {
        Walk(k, i, passed | uint64_t(1) << kid.slot, q, out);
      }
    }
  }

  std::vector<TNode> nodes;  // (nodes[0] is the root)
};

// Lists with more entries than this can't be anagrammed that way: a search
// has to look through much of the tree for each new set of letters, and
// with so many entries most short phrases are anagrams of one anyway.
// Lists of things from Wikidata are cut down to the best known instead
// (see ItemList), this many unless the pattern says (@@film^5000), if they
// have more than kWholeLooseEntries.
const size_t kMaxLooseEntries = 20000;
const int kLooseItems = 500;
const size_t kWholeLooseEntries = 5000;

// Liveness checks give up (and assume a state can match) after exploring
// this many states, so pathological queries degrade to weaker pruning
// instead of hanging. After the global budget, checks are skipped entirely.
const int64_t LIVE_CHECK_BUDGET = 20000;
const int64_t LIVE_TOTAL_BUDGET = 5000000;
// ...or after creating this many new terms (misprints and negations of
// complex patterns can make each state big), which bounds their memory.
const size_t LIVE_NODE_BUDGET = 50000;
const size_t LIVE_TOTAL_NODES = 2000000;

}  // namespace

class LazyExprEngine {
 public:
  ~LazyExprEngine() {
    if (thesaurus != nullptr) munmap((void*) thesaurus, thesaurus_size);
  }

  LazyExprEngine() {
    Node n = {};
    n.kind = K_EMPTY;
    Intern(n);
    n.kind = K_EPS;
    Intern(n);
    space = Set(uint64_t(1) << SlotOf(' '));
    space_star = Star(space);
    all_star = Star(Set(ALL_SLOTS));
    some_letter = Cat(all_star, Cat(Set(NONSPACE), all_star));
  }

  std::vector<Node> nodes;
  TransTable trans;
  NodeSet interned;
  uint32_t generation = 0;
  int64_t live_work = 0;
  size_t live_nodes = 0;  // terms created by liveness checks
  int64_t live_checks = 0, live_giveups = 0;
  Id space, space_star, all_star;
  Id some_letter;  // any string with a letter or digit in it

  //
  // Hash-consed constructors with algebraic simplification. Keeping terms
  // canonical keeps the number of distinct derivatives (DFA states) small.
  //

  Id Intern(Node& n) {
    uint64_t h = Mix(Mix(Mix(n.kind, n.set), uint32_t(n.a)), uint32_t(n.b));
    for (Id k : n.kids) h = Mix(h, uint32_t(k));
    n.hash = h;

    Id found = interned.Find(nodes, n);
    if (found >= 0) return found;
    Id id = nodes.size();

    switch (n.kind) {
      case K_EMPTY: n.nullable = false; break;
      case K_EPS: n.nullable = true; break;
      case K_SET: n.nullable = false; break;
      case K_VAR: n.nullable = false; break;
      case K_EXCL: n.nullable = nodes[n.a].nullable; break;
      case K_NOT: n.nullable = !nodes[n.a].nullable; break;
      case K_HAM: n.nullable = false; break;
      case K_DICT: n.nullable = WordList::terminal(n.set); break;
      case K_GREF: n.nullable = false; break;  // (groups aren't empty)
      case K_GLIT: n.nullable = false; break;
      case K_INS: n.nullable = false; break;  // (b and the rest have letters)
      case K_DEL:
        n.nullable = false;
        for (Id k : n.kids) n.nullable = n.nullable || nodes[k].nullable;
        break;
      case K_GCAP:
        // (With the capture ended, the other occurrences are non-empty text,
        // as they were non-empty groups, so the rest is nullable as it is.)
        n.nullable = nodes[n.a].nullable && nodes[n.b].nullable;
        break;
      case K_CAT: n.nullable = nodes[n.a].nullable && nodes[n.b].nullable; break;
      case K_STAR: n.nullable = true; break;
      case K_OR:
        n.nullable = false;
        for (Id k : n.kids) n.nullable = n.nullable || nodes[k].nullable;
        break;
      case K_AND:
        n.nullable = true;
        for (Id k : n.kids) n.nullable = n.nullable && nodes[k].nullable;
        break;
      case K_PERM:
        n.nullable = true;
        for (size_t i = 0; i < perm_parts[n.a].size(); ++i)
          if (PermCount(n, i) > 0)
            n.nullable = n.nullable && nodes[perm_parts[n.a][i]].nullable;
        if (n.b >= 0) n.nullable = n.nullable && loose_states[n.b].whole;
        break;
    }

    // The constructors below never let K_EMPTY appear inside another term,
    // and every operator except K_AND matches something if all its operands
    // do. So any term without K_AND (other than K_EMPTY) can still match.
    n.has_and = (n.kind == K_AND);
    n.vars = (n.kind == K_VAR) ? uint32_t(1) << n.a : 0;
    n.has_group = false;
    if (n.kind == K_GREF) {
      n.has_group = true;
    } else if (n.kind == K_GCAP) {
      // (Like any operator but K_AND, a capture can match if its parts can.)
      n.has_and = nodes[n.a].has_and || nodes[n.b].has_and;
      n.has_group = true;
    } else if (n.kind == K_GLIT) {
      // (nothing)
    } else if (n.kind == K_INS || n.kind == K_DEL) {
      // (Like K_AND, these can match nothing when their parts match
      // something. Their parts have no variables or groups.)
      n.has_and = true;
    } else if (n.kind == K_CAT || n.kind == K_STAR || n.kind == K_EXCL ||
        n.kind == K_NOT || n.kind == K_HAM) {
      n.has_and = nodes[n.a].has_and || (n.b >= 0 && nodes[n.b].has_and);
      n.vars = nodes[n.a].vars | (n.b >= 0 ? nodes[n.b].vars : 0);
      n.has_group = nodes[n.a].has_group || (n.b >= 0 && nodes[n.b].has_group);
      // (Like K_AND, these can match nothing even when a matches something.)
      if (n.kind == K_NOT || n.kind == K_HAM) n.has_and = true;
    } else if (n.kind == K_PERM) {
      for (size_t i = 0; i < perm_parts[n.a].size(); ++i) {
        if (PermCount(n, i) > 0) {
          n.has_and = n.has_and || nodes[perm_parts[n.a][i]].has_and;
          n.vars |= nodes[perm_parts[n.a][i]].vars;
          n.has_group = n.has_group || nodes[perm_parts[n.a][i]].has_group;
        }
      }
    } else if (n.kind != K_VAR) {
      for (Id k : n.kids) {
        n.has_and = n.has_and || nodes[k].has_and;
        n.vars |= nodes[k].vars;
        n.has_group = n.has_group || nodes[k].has_group;
      }
    }
    n.has_var = (n.vars != 0);

    // Possible first characters, cheaply over-approximated (for AND, the
    // intersection of the operands' sets; for anagrams, the union over all
    // remaining parts). Used to rule out transitions without deriving.
    switch (n.kind) {
      case K_EMPTY: case K_EPS: n.first = 0; break;
      case K_SET: case K_VAR: n.first = n.set; break;
      case K_STAR: case K_EXCL: n.first = nodes[n.a].first; break;
      case K_NOT: n.first = ALL_SLOTS; break;
      case K_HAM: n.first = nodes[n.a].first | NONSPACE; break;
      case K_DICT: n.first = n.set & ALL_SLOTS; break;
      case K_GREF: n.first = ALL_SLOTS; break;  // (may be parsed before {X:...})
      case K_GLIT: n.first = uint64_t(1) << LitAt(n.a, n.b, n.set); break;
      case K_INS: n.first = nodes[n.a].first | (n.set ? nodes[n.b].first : 0); break;
      case K_DEL:
        n.first = nodes[n.a].first;
        for (Id k : n.kids) n.first |= nodes[k].first;
        break;
      case K_GCAP:
        // (The rest's own first characters, or any for a group in it.)
        n.first = nodes[n.a].first | (nodes[n.a].nullable ? nodes[n.b].first : 0);
        break;
      case K_CAT:
        n.first = nodes[n.a].first |
                  (nodes[n.a].nullable ? nodes[n.b].first : 0);
        break;
      case K_OR:
        n.first = 0;
        for (Id k : n.kids) n.first |= nodes[k].first;
        break;
      case K_AND:
        n.first = ~uint64_t(0);
        for (Id k : n.kids) n.first &= nodes[k].first;
        break;
      case K_PERM:
        n.first = 0;
        for (size_t i = 0; i < perm_parts[n.a].size(); ++i)
          if (PermCount(n, i) > 0) n.first |= nodes[perm_parts[n.a][i]].first;
        if (n.b >= 0) {
          n.first |= loose_states[n.b].more;
          if (perm_spaced[n.a]) n.first |= uint64_t(1) << (NSLOTS - 1);
        }
        break;
    }

    // (Variables can run out of letters, so terms with them get checked.)
    n.live = (n.kind == K_EMPTY) ? -1
           : (n.nullable || !(n.has_and || n.has_var)) ? 1 : 0;
    n.trans = -1;
    n.wide = false;
    n.visit = 0;
    nodes.push_back(std::move(n));
    interned.Insert(nodes, id);
    return id;
  }

  Id Set(uint64_t bits) {
    if (bits == 0) return EMPTY;
    Node n = {};
    n.kind = K_SET;
    n.set = bits;
    n.a = n.b = -1;
    return Intern(n);
  }

  Id Var(int v) {
    Node n = {};
    n.kind = K_VAR;
    n.set = LETTERS;
    n.a = v;
    n.b = -1;
    return Intern(n);
  }

  // Term t, whose variables can't be any of the `used` letters.
  Id Excl(uint64_t used, Id t) {
    if (!nodes[t].has_var || used == 0) return t;  // (also EMPTY)
    Node n = {};
    n.kind = K_EXCL;
    n.set = used;
    n.a = t;
    n.b = -1;
    return Intern(n);
  }

  Id Cat(Id a, Id b) {
    if (a == EMPTY || b == EMPTY) return EMPTY;
    if (a == EPS) return b;
    if (b == EPS) return a;
    if (nodes[a].kind == K_CAT) {
      Id aa = nodes[a].a, ab = nodes[a].b;
      return Cat(aa, Cat(ab, b));  // keep concatenations right-associated
    }
    if (nodes[a].kind == K_GCAP) {  // what follows a capture goes into it
      const int group = nodes[a].kids[0], text = nodes[a].kids[1];
      return GCap(group, nodes[a].a, text, Cat(nodes[a].b, b));
    }
    if (nodes[a].kind == K_OR && nodes[a].has_group) {
      const std::vector<Id> kids = nodes[a].kids;
      bool capturing = false;
      for (Id k : kids) capturing = capturing || nodes[k].kind == K_GCAP;
      if (capturing) {  // (so captures inside alternatives get the rest too)
        std::vector<Id> cats;
        for (Id k : kids) cats.push_back(Cat(k, b));
        return Or(cats);
      }
    }
    Node n = {};
    n.kind = K_CAT;
    n.a = a;
    n.b = b;
    return Intern(n);
  }

  Id Star(Id a) {
    if (a == EMPTY || a == EPS) return EPS;
    if (nodes[a].kind == K_STAR) return a;
    Node n = {};
    n.kind = K_STAR;
    n.a = a;
    n.b = -1;
    return Intern(n);
  }

  Id Or(std::vector<Id> const& in) {
    std::vector<Id> flat;
    for (Id k : in) {
      if (k == EMPTY) continue;
      if (nodes[k].kind == K_OR) {
        flat.insert(flat.end(), nodes[k].kids.begin(), nodes[k].kids.end());
      } else {
        flat.push_back(k);
      }
    }
    std::sort(flat.begin(), flat.end());
    flat.erase(std::unique(flat.begin(), flat.end()), flat.end());
    if (flat.empty()) return EMPTY;
    if (flat.size() == 1) return flat[0];
    Node n = {};
    n.kind = K_OR;
    n.a = n.b = -1;
    n.kids.swap(flat);
    return Intern(n);
  }

  Id Or(Id a, Id b) {
    if (a == EMPTY || a == b) return b;
    if (b == EMPTY) return a;
    return Or(std::vector<Id>{a, b});
  }

  // Complement (over all strings of index characters). Terms with
  // variables can't be complemented (the parser doesn't allow it).
  Id Not(Id a) {
    if (a == EMPTY) return all_star;
    if (a == all_star) return EMPTY;
    if (nodes[a].kind == K_NOT) return nodes[a].a;
    Node n = {};
    n.kind = K_NOT;
    n.a = a;
    n.b = -1;
    return Intern(n);
  }

  // Groups: the pattern of each ({X:pattern}) as plain occurrences match
  // it (0-25), reversed (26-51), misprinted (52-77), and both (78-103).
  std::vector<Id> group_expr = std::vector<Id>(104, -1);
  std::vector<std::pair<char, int>> group_limits;  // ({X:...}^N, by letter)
  bool in_group_def = false;

  static bool GroupRev(int g) { return (g / 26) % 2 == 1; }
  static bool GroupHam(int g) { return g >= 52; }
  static int ReversedGroup(int g) { return GroupRev(g) ? g - 26 : g + 26; }

  // A group occurrence t ({X}, or unquoted, with spaces around) misprinted
  // ({`X}), or -1 if t isn't one.
  Id MisprintedGroup(Id t) {
    // (Copied, as making terms can move nodes.)
    const Kind kind = nodes[t].kind;
    const Id a = nodes[t].a, b = nodes[t].b;
    if (kind == K_GREF) return GroupHam(a) ? -1 : GRef(a + 52);
    if (kind == K_CAT && a == space_star && nodes[b].kind == K_CAT &&
        nodes[b].b == space_star) {
      const Id ref = nodes[b].a;
      const Id inner = MisprintedGroup(ref);
      if (inner >= 0 && nodes[ref].kind == K_GREF)
        return Cat(space_star, Cat(inner, space_star));
    }
    return -1;
  }

  // Whether p (at a '{') starts a group rather than a {m,n} count.
  static bool IsGroupStart(const char* p) {
    for (++p; *p == '~' || *p == '`'; ++p) {}
    return *p >= 'A' && *p <= 'Z';
  }

  // The other occurrences' patterns, from the plain ones.
  void FillGroupExprs() {
    for (int g = 0; g < 26; ++g) {
      if (group_expr[g] < 0) continue;
      if (group_expr[g + 26] < 0) group_expr[g + 26] = Reverse(group_expr[g]);
      if (group_expr[g + 52] < 0) group_expr[g + 52] = Ham(group_expr[g]);
      if (group_expr[g + 78] < 0) group_expr[g + 78] = Ham(group_expr[g + 26]);
    }
  }

  // An occurrence of group `group`, which (if `misread` isn't -1) must also
  // be one letter off from that text, read by a misprinted occurrence (set
  // is 1 if the two read in opposite directions).
  Id GRef(int group, int misread = -1, bool opposite = false) {
    Node n = {};
    n.kind = K_GREF;
    n.a = group;
    n.b = misread;
    n.set = opposite ? 1 : 0;
    return Intern(n);
  }

  // What an occurrence (a K_GREF term) may capture.
  Id GroupPattern(Id ref) {
    // (Copied, as making terms can move nodes.)
    const int group = nodes[ref].a, misread = nodes[ref].b;
    const bool opposite = nodes[ref].set != 0;
    if (misread < 0) return group_expr[group];
    return And(std::vector<Id>{Ham(GLit(misread, 0, opposite)), group_expr[group]});
  }

  // Captured texts, as a tree: text i is text text_parent[i] followed by
  // letter text_letter[i] (text 0 is empty), so each capture state holds
  // one id.
  std::vector<int> text_parent = {-1}, text_letter = {-1}, text_size = {0};
  std::unordered_map<int64_t, int> text_ids;

  int Extend(int text, int slot) {
    const int64_t key = int64_t(text) * NSLOTS + slot;
    auto found = text_ids.find(key);
    if (found != text_ids.end()) return found->second;
    text_parent.push_back(text);
    text_letter.push_back(slot);
    text_size.push_back(text_size[text] + 1);
    text_ids[key] = text_parent.size() - 1;
    return text_parent.size() - 1;
  }

  // Letter `at` of a text (by walking back from its end: texts are short).
  int TextAt(int text, int at) {
    for (int steps = text_size[text] - 1 - at; steps > 0; --steps) text = text_parent[text];
    return text_letter[text];
  }

  // Letter `at` of a text read forward, or backward if `reversed`.
  int LitAt(int text, int at, bool reversed) {
    return TextAt(text, reversed ? text_size[text] - 1 - at : at);
  }

  // Capturing `group`, having read `text` so far, with `inner` left of its
  // pattern and `rest` after it.
  Id GCap(int group, Id inner, int text, Id rest) {
    // (Index entries are short; without a limit, liveness checks could
    // explore ever longer captures.)
    const int kMaxGroup = 60;
    if (inner == EMPTY || rest == EMPTY || text_size[text] > kMaxGroup) return EMPTY;
    Node n = {};
    n.kind = K_GCAP;
    n.a = inner;
    n.b = rest;
    n.kids = {group, text};
    return Intern(n);
  }

  // The rest of a captured text, from position `at` (counting from its end
  // and going backward if `reversed`).
  Id GLit(int text, int at, bool reversed) {
    if (at >= text_size[text]) return EPS;
    Node n = {};
    n.kind = K_GLIT;
    n.a = text;
    n.b = at;
    n.set = reversed ? 1 : 0;
    return Intern(n);
  }

  // What occurrence `other` of a group must be, once occurrence `group`
  // (of the same letter) has captured `text`.
  Id BoundOccurrence(int other, int group, int text) {
    const bool opposite = GroupRev(other) != GroupRev(group);
    if (GroupHam(group) && !GroupHam(other)) {
      // (The text was a misprint of the group's, which the others must
      // still agree on: the first of them reached captures it.)
      return GRef(other, text, opposite);
    }
    const Id lit = GLit(text, 0, opposite);
    if (GroupHam(other)) return Ham(lit);
    return lit;  // (Only one occurrence of a group is misprinted.)
  }

  // Term t with every occurrence of `group`'s letter replaced by what
  // capturing `text` makes it.
  Id BindGroup(Id t, int group, int text) {
    std::unordered_map<Id, Id> memo;
    return BindGroupRec(t, group, text, &memo);
  }

  Id BindGroupRec(Id t, int group, int text, std::unordered_map<Id, Id>* memo) {
    if (!nodes[t].has_group) return t;
    auto found = memo->find(t);
    if (found != memo->end()) return found->second;
    const Kind kind = nodes[t].kind;
    const Id a = nodes[t].a, b = nodes[t].b;
    const std::vector<Id> kids = nodes[t].kids;
    Id out = t;
    switch (kind) {
      case K_GREF:
        if (a % 26 == group % 26) out = BoundOccurrence(a, group, text);
        break;
      case K_GCAP:
        out = GCap(kids[0], BindGroupRec(a, group, text, memo), kids[1],
                   BindGroupRec(b, group, text, memo));
        break;
      case K_CAT:
        out = Cat(BindGroupRec(a, group, text, memo), BindGroupRec(b, group, text, memo));
        break;
      case K_STAR:
        out = Star(BindGroupRec(a, group, text, memo));
        break;
      case K_OR: {
        std::vector<Id> bound;
        for (Id k : kids) bound.push_back(BindGroupRec(k, group, text, memo));
        out = Or(bound);
        break;
      }
      default:
        // (&, anagrams, ! and misprints hold all occurrences of their
        // groups, so other groups' captures never reach inside them.)
        break;
    }
    (*memo)[t] = out;
    return out;
  }

  // How many times each group (A-Z) occurs in t, adding to counts (and
  // its misprinted occurrences to counts[26 + group], if counts has room).
  void CountGroups(Id t, std::vector<int>* counts) {
    if (!nodes[t].has_group) return;
    Node const& n = nodes[t];
    switch (n.kind) {
      case K_GREF:
        ++(*counts)[n.a % 26];
        if (GroupHam(n.a) && counts->size() >= 52) ++(*counts)[26 + n.a % 26];
        break;
      case K_CAT: CountGroups(n.a, counts); CountGroups(n.b, counts); break;
      case K_STAR: case K_NOT: case K_HAM: case K_EXCL: CountGroups(n.a, counts); break;
      case K_OR: case K_AND: {
        const std::vector<Id> kids = n.kids;
        for (Id k : kids) CountGroups(k, counts);
        break;
      }
      case K_PERM: {
        const int def = n.a;
        for (size_t i = 0; i < perm_parts[def].size(); ++i)
          for (int c = PermCount(nodes[t], i); c > 0; --c)
            CountGroups(perm_parts[def][i], counts);
        break;
      }
      default: break;
    }
  }

  // Checks that every group is defined, and that each operand of &, part
  // of an anagram, and pattern under ! or a misprint has either all or none
  // of the occurrences of each group (see K_GCAP). Sets error if not.
  bool CheckGroups(Id pattern) {
    std::vector<int> total(52, 0);
    CountGroups(pattern, &total);
    for (int g = 0; g < 26; ++g) {
      if (total[g] > 0 && group_expr[g] < 0) {
        error = std::string("group ") + char('A' + g) + " is never defined (as {" +
                char('A' + g) + ":pattern})";
        return false;
      }
      // (Two misprints of a group could each capture first, and then
      // neither says what the group itself is.)
      if (total[26 + g] > 1) {
        error = std::string("only one {`") + char('A' + g) + "} (misprinted) per group";
        return false;
      }
    }
    total.resize(26);
    FillGroupExprs();
    std::unordered_map<Id, bool> seen;
    return CheckScopes(pattern, total, &seen);
  }

  bool CheckScopes(Id t, std::vector<int> const& total,
                   std::unordered_map<Id, bool>* seen) {
    if (!nodes[t].has_group || seen->count(t)) return true;
    (*seen)[t] = true;
    const Node n = nodes[t];
    std::vector<Id> parts;  // operands that must hold all of their groups
    std::vector<Id> inside;  // everything to check further
    switch (n.kind) {
      case K_CAT: inside = {n.a, n.b}; break;
      case K_STAR: case K_EXCL: inside = {n.a}; break;
      case K_OR: inside = n.kids; break;
      case K_AND: parts = inside = n.kids; break;
      case K_NOT: case K_HAM: parts = inside = {n.a}; break;
      case K_PERM:
        for (size_t i = 0; i < perm_parts[n.a].size(); ++i) {
          for (int c = PermCount(n, i); c > 0; --c) parts.push_back(perm_parts[n.a][i]);
          inside.push_back(perm_parts[n.a][i]);
        }
        break;
      default: break;
    }
    for (Id part : parts) {
      std::vector<int> counts(26, 0);
      CountGroups(part, &counts);
      for (int g = 0; g < 26; ++g) {
        if (counts[g] > 0 && counts[g] != total[g]) {
          error = std::string("every {") + char('A' + g) + "} must be on the same "
                  "side of &, in the same anagram part, and under the same ! "
                  "(and misprints can't have groups)";
          return false;
        }
      }
    }
    for (Id k : inside)
      if (!CheckScopes(k, total, seen)) return false;
    return true;
  }

  // Word lists ("@name"), loaded from list_dir as patterns use them.
  std::string list_dir = ".";
  // (Shared, so engines for one pattern can share them: see ShareLists.)
  std::vector<std::shared_ptr<WordList>> lists;

  // Uses the lists another engine has loaded (they never change), so
  // parsing the same pattern again doesn't load or build them again.
  void ShareLists(LazyExprEngine const& from) {
    lists = from.lists;
    list_ids = from.list_ids;
  }
  std::unordered_map<std::string, int> list_ids;
  std::string error;  // why parsing failed, if it wasn't a syntax error

  // Pronunciations (pron.dict in the list directory: "word PH ON EMES" with
  // stress digits on vowels, from the CMU Pronouncing Dictionary), loaded
  // when a pattern first uses @rhymes:, @sounds: or @syl:. (It used to be
  // pron.txt, which is still read, but that's also the text of @pron.)
  std::vector<std::pair<std::string, std::vector<std::string>>> prons;
  bool prons_loaded = false;

  bool LoadProns() {
    if (prons_loaded) return !prons.empty();
    prons_loaded = true;
    FILE* fp = fopen((list_dir + "/pron.dict").c_str(), "r");
    if (fp == NULL) fp = fopen((list_dir + "/pron.txt").c_str(), "r");
    if (fp == NULL) return false;
    char* line = NULL;
    size_t alloc = 0;
    while (getline(&line, &alloc, fp) >= 0) {
      std::vector<std::string> fields;
      for (char* tok = strtok(line, " \t\n"); tok; tok = strtok(NULL, " \t\n"))
        fields.push_back(tok);
      if (fields.size() < 2) continue;
      std::string word = fields[0];
      for (char& c : word) if (c == '_') c = ' ';  // (multi-word entries)
      fields.erase(fields.begin());
      prons.emplace_back(word, fields);
    }
    free(line);
    fclose(fp);
    return !prons.empty();
  }

  static bool IsVowel(std::string const& phone) {
    return !phone.empty() && phone.back() >= '0' && phone.back() <= '9';
  }

  // The part of a pronunciation that rhymes: from the last stressed vowel
  // (or the last vowel) to the end, without stress marks.
  static std::string RhymePart(std::vector<std::string> const& phones) {
    int at = -1;
    for (int pass = 0; pass < 3 && at < 0; ++pass) {
      for (int i = phones.size() - 1; i >= 0 && at < 0; --i) {
        const char s = phones[i].back();
        if ((pass == 0 && s == '1') || (pass == 1 && s == '2') ||
            (pass == 2 && IsVowel(phones[i])))
          at = i;
      }
    }
    if (at < 0) return "";
    std::string out;
    for (size_t i = at; i < phones.size(); ++i) {
      std::string p = phones[i];
      if (IsVowel(p)) p.pop_back();
      out += p + " ";
    }
    return out;
  }

  static std::string Joined(std::vector<std::string> const& phones) {
    std::string out;
    for (std::string const& p : phones) out += p + " ";
    return out;
  }

  // A word list made from the pronunciations, or -1 (and error) if `name`
  // isn't one of these.
  int SoundList(std::string const& name) {
    const size_t colon = name.find(':');
    if (colon == std::string::npos) return -1;
    const std::string kind = name.substr(0, colon), arg = name.substr(colon + 1);
    if (kind != "rhymes" && kind != "sounds" && kind != "syl") return -1;
    if (!LoadProns()) {
      error = "no pronunciations for @" + kind + ": (pron.dict is missing)";
      return -2;
    }
    std::vector<std::vector<uint8_t>> entries;
    auto add = [&](std::string const& word) {
      std::vector<uint8_t> entry;
      for (char c : word) {
        if (WordList::Slot(c) < 0) return;  // (pron.txt should be normalized)
        entry.push_back(WordList::Slot(c));
      }
      entries.push_back(std::move(entry));
    };
    if (kind == "syl") {
      const int want = atoi(arg.c_str());
      for (auto const& p : prons)
        if (std::count_if(p.second.begin(), p.second.end(), IsVowel) == want)
          add(p.first);
    } else {
      std::vector<std::string> keys;
      for (auto const& p : prons)
        if (p.first == arg)
          keys.push_back(kind == "rhymes" ? RhymePart(p.second) : Joined(p.second));
      if (keys.empty()) {
        error = "no pronunciation for \"" + arg + "\" (try another spelling)";
        return -2;
      }
      for (auto const& p : prons) {
        if (p.first == arg) continue;
        const std::string key = kind == "rhymes" ? RhymePart(p.second) : Joined(p.second);
        if (!key.empty() && std::find(keys.begin(), keys.end(), key) != keys.end())
          add(p.first);
      }
    }
    return AddList(name, std::move(entries));
  }

  // A list built from entries (strings of letters, digits and spaces;
  // others are left out), known as `name`.
  int AddList(std::string const& name, std::vector<std::vector<uint8_t>> entries) {
    std::unique_ptr<WordList> list(new WordList);
    list->Build(std::move(entries));
    lists.push_back(std::move(list));
    list_ids[name] = lists.size() - 1;
    return lists.size() - 1;
  }

  static bool ToEntry(std::string const& text, std::vector<uint8_t>* entry) {
    entry->clear();
    for (char c : text) {
      if (WordList::Slot(c) < 0) return false;
      entry->push_back(WordList::Slot(c));
    }
    return !entry->empty();
  }

  // The thesaurus (thesaurus.tsv in the list directory, from make-lists.py:
  // sorted "relation:key<TAB>entry" lines, the key being the word without
  // spaces), mapped when a pattern first uses @syn:, @opp: or @kindof:.
  const char* thesaurus = nullptr;
  size_t thesaurus_size = 0;
  bool thesaurus_tried = false;

  bool OpenThesaurus() {
    if (!thesaurus_tried) {
      thesaurus_tried = true;
      const int fd = open((list_dir + "/thesaurus.tsv").c_str(), O_RDONLY);
      struct stat st;
      if (fd >= 0 && fstat(fd, &st) == 0 && st.st_size > 0) {
        void* m = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (m != MAP_FAILED) {
          thesaurus = (const char*) m;
          thesaurus_size = st.st_size;
        }
      }
      if (fd >= 0) close(fd);
    }
    return thesaurus != nullptr;
  }

  // The entries for a key ("syn:happy"), by binary search.
  void ThesaurusEntries(std::string const& key, std::vector<std::string>* out) {
    const std::string target = key + "\t";
    const char* data = thesaurus;
    const size_t size = thesaurus_size;
    auto start_of = [&](size_t at) {
      while (at > 0 && data[at - 1] != '\n') --at;
      return at;
    };
    auto end_of = [&](size_t at) {
      const void* nl = memchr(data + at, '\n', size - at);
      return nl ? size_t((const char*) nl - data) : size;
    };
    auto before = [&](size_t at) {  // the line at `at` sorts before target
      const size_t len = end_of(at) - at, n = std::min(len, target.size());
      const int c = memcmp(data + at, target.data(), n);
      return c < 0 || (c == 0 && len < target.size());
    };
    size_t lo = 0, hi = size;  // (lo is always the start of a line)
    while (lo < hi) {
      const size_t at = start_of(lo + (hi - lo) / 2);
      if (before(at)) {
        lo = std::min(end_of(at) + 1, size);
      } else {
        hi = at;
      }
    }
    while (lo < size && size - lo > target.size() &&
           !memcmp(data + lo, target.data(), target.size())) {
      const size_t end = end_of(lo);
      out->emplace_back(data + lo + target.size(), end - lo - target.size());
      lo = end + 1;
    }
  }

  // @syn:word (synonyms), @opp:word (opposites, antonyms; not "ant:", as
  // @ant is the ants) and @kindof:word (its kinds, and theirs, a few levels
  // down), or -1 if `name` isn't one of these (-2 with error if it is but
  // can't be made).
  int ThesaurusList(std::string const& name) {
    const size_t colon = name.find(':');
    if (colon == std::string::npos) return -1;
    const std::string kind = name.substr(0, colon), arg = name.substr(colon + 1);
    if (kind != "syn" && kind != "opp" && kind != "kindof" && kind != "abbr") return -1;
    if (arg.find_first_of(":^") != std::string::npos) {
      error = "@" + kind + ": takes one word (without spaces), as in @" + kind + ":happy";
      return -2;
    }
    if (!OpenThesaurus()) {
      error = "no thesaurus for @" + kind + ": (thesaurus.tsv is missing)";
      return -2;
    }
    static const size_t kMaxKinds = 20000;
    std::vector<std::string> found;
    ThesaurusEntries(kind + ":" + arg, &found);
    if (kind == "kindof") {  // (kinds of kinds: a poodle is a kind of dog)
      std::unordered_map<std::string, bool> seen = {{arg, true}};
      size_t from = 0;
      for (int level = 1; level < 3 && found.size() < kMaxKinds; ++level) {
        const size_t to = found.size();
        for (size_t i = from; i < to && found.size() < kMaxKinds; ++i) {
          std::string key = found[i];
          key.erase(std::remove(key.begin(), key.end(), ' '), key.end());
          if (seen.emplace(key, true).second) ThesaurusEntries("kindof:" + key, &found);
        }
        from = to;
      }
    }
    if (found.empty()) {
      error = std::string(kind == "syn"    ? "no synonyms"
                          : kind == "opp"  ? "no antonyms"
                          : kind == "abbr" ? "no abbreviations"
                                           : "no kinds") +
              " of \"" + arg + "\" known (try another form of the word)";
      return -2;
    }
    std::vector<std::vector<uint8_t>> entries;
    std::vector<uint8_t> entry;
    for (std::string const& f : found)
      if (ToEntry(f, &entry)) entries.push_back(entry);
    return AddList(name, std::move(entries));
  }

  // @in:text, for hidden words: every run of two or more of the text's
  // letters ("term" in "somesemestermaybe"), also with a space or two in it
  // ("on tow" in "swindontown"), or -1 if `name` isn't one (-2 with error
  // if it is but can't be made).
  static const size_t kMaxHiddenText = 60;
  int HiddenList(std::string const& name) {
    if (name.compare(0, 3, "in:") != 0) return -1;
    const std::string text = name.substr(3);
    if (text.find_first_of(":^") != std::string::npos || text.empty()) {
      error = "@in: takes the text, without spaces, as in @in:swindontown";
      return -2;
    }
    if (text.size() > kMaxHiddenText) {
      error = "@in: takes up to " + std::to_string(kMaxHiddenText) + " letters";
      return -2;
    }
    std::vector<std::vector<uint8_t>> entries;
    std::vector<uint8_t> run;
    const uint8_t space = WordList::Slot(' ');
    for (size_t from = 0; from < text.size(); ++from) {
      for (size_t len = 2; from + len <= text.size(); ++len) {
        if (!ToEntry(text.substr(from, len), &run)) continue;
        entries.push_back(run);
        // (With spaces: after each letter but the last, and after two.)
        for (size_t i = 1; i < len; ++i) {
          std::vector<uint8_t> one(run.begin(), run.begin() + i);
          one.push_back(space);
          one.insert(one.end(), run.begin() + i, run.end());
          entries.push_back(one);
          for (size_t j = i + 1; j < len && len <= 20; ++j) {
            std::vector<uint8_t> two(run.begin(), run.begin() + i);
            two.push_back(space);
            two.insert(two.end(), run.begin() + i, run.begin() + j);
            two.push_back(space);
            two.insert(two.end(), run.begin() + j, run.end());
            entries.push_back(two);
          }
        }
      }
    }
    return AddList(name, std::move(entries));
  }

  // Qualified lists (@actor:american:male): the names of the items in the
  // category with all the qualifiers, from the item database (itemdb.bin).
  // With ^N at the end (@film^500, @actor:american^100), only the N best
  // known of them.
  std::unique_ptr<ItemDb> item_db;
  bool item_db_tried = false;

  ItemDb* OpenItemDb() {
    if (!item_db_tried) {
      item_db_tried = true;
      std::unique_ptr<ItemDb> db(new ItemDb);
      std::string why;
      if (db->Open(list_dir + "/itemdb.bin", &why)) item_db = std::move(db);
    }
    return item_db.get();
  }

  // Whether the best known entries of a list can be told (it's a category
  // of items, and the database says how well known items are).
  bool HasFame(std::string const& category) {
    return OpenItemDb() != NULL && item_db->has_fame() &&
           !item_db->Keys("cat:" + category).empty();
  }

  int ItemList(std::string const& full) {
    OpenItemDb();
    size_t most = 0;  // (0: all of them)
    std::string name = full;
    const size_t caret = full.find('^');
    if (caret != std::string::npos) {
      name = full.substr(0, caret);
      most = strtoul(full.c_str() + caret + 1, NULL, 10);
    }
    std::vector<std::string> words;
    size_t at = 0;
    for (size_t colon; (colon = name.find(':', at)) != std::string::npos; at = colon + 1)
      words.push_back(name.substr(at, colon - at));
    words.push_back(name.substr(at));
    if (!item_db) {
      error = "no item database for @" + full + " (itemdb.bin is missing)";
      return -1;
    }
    if (most > 0 && !item_db->has_fame()) {
      error = "the item database doesn't say how well known things are, for @" +
              full + " (it's from before make-itemdb.py did)";
      return -1;
    }
    std::vector<uint32_t> keys = item_db->Keys("cat:" + words[0]);
    if (keys.empty()) {
      error = "@" + words[0] + " can't be qualified or cut down to the best "
              "known with ^ (only categories of things can)";
      return -1;
    }
    std::vector<uint32_t> items = item_db->Items(keys);
    // ":aka": with the names the plain list leaves out (nicknames, birth
    // names), which the database marks with a "+".
    bool aka = false;
    for (size_t i = 1; i < words.size(); ++i) {
      if (words[i] == "aka") {
        aka = true;
        continue;
      }
      keys = item_db->Keys(words[i]);
      if (keys.empty()) {
        error = "unknown qualifier \"" + words[i] + "\" in @" + name;
        return -1;
      }
      std::vector<uint32_t> with = item_db->Items(keys), both;
      std::set_intersection(items.begin(), items.end(), with.begin(), with.end(),
                            std::back_inserter(both));
      items.swap(both);
    }
    if (most > 0 && items.size() > most) {
      ItemDb const& db = *item_db;
      std::partial_sort(items.begin(), items.begin() + most, items.end(),
                        [&db](uint32_t x, uint32_t y) {
                          const float fx = db.Fame(x), fy = db.Fame(y);
                          return fx != fy ? fx > fy : x < y;
                        });
      items.resize(most);
    }
    std::vector<std::vector<uint8_t>> entries;
    for (uint32_t item : items) {
      const std::string names = item_db->Names(item);
      std::vector<uint8_t> entry;
      bool ok = true;
      for (char c : names) {
        if (c == '\n') {
          if (ok && !entry.empty()) entries.push_back(entry);
          entry.clear();
          ok = true;
        } else if (c == '+' && entry.empty() && aka) {
          continue;
        } else if (WordList::Slot(c) < 0) {
          ok = false;
        } else {
          entry.push_back(WordList::Slot(c));
        }
      }
    }
    std::unique_ptr<WordList> list(new WordList);
    list->Build(std::move(entries));
    lists.push_back(std::move(list));
    list_ids[full] = lists.size() - 1;
    return lists.size() - 1;
  }

  // The lists a pattern uses, in order, and lists to use instead of some
  // of them (by number): Explain tries an entry at a time that way.
  struct ListUse {
    std::string name;  // as written
    int list;
    bool loose;        // its letters are loose in an anagram ("@@name")
    int spare;         // ...with this many left out (-1: any)
    bool negated;      // under a "!" (an odd number of them)
  };
  std::vector<ListUse> list_uses;
  int negations = 0;   // "!"s around what's being parsed
  std::map<size_t, int> list_swaps;
  std::unordered_map<std::string, int> entry_lists;

  // A list of one entry.
  int EntryList(std::string const& entry) {
    auto found = entry_lists.find(entry);
    if (found != entry_lists.end()) return found->second;
    std::vector<std::vector<uint8_t>> entries(1);
    for (char c : entry) entries[0].push_back(WordList::Slot(c));
    std::unique_ptr<WordList> list(new WordList);
    list->Build(std::move(entries));
    lists.push_back(std::move(list));
    return entry_lists[entry] = lists.size() - 1;
  }

  // The entries of a list that some text could have in it, for Explain:
  // whole (spelled out in it, spaces aside), or loose (made of its
  // letters, and up to `spare` others). `letters` is the text without its
  // spaces. Gives up on lists with too many (leaving out empty).
  struct Finder {
    WordList const* list;
    std::string letters;
    int counts[NSLOTS];
    std::string entry;
    std::vector<std::string>* out;
    long work;
  };
  static const size_t kMaxFound = 3000;
  static const long kMaxFindWork = 2000000;

  static void FindWhole(Finder* f, uint32_t node, size_t at) {
    const uint64_t mask = f->list->mask(node);
    if (WordList::terminal(mask) && !f->entry.empty()) f->out->push_back(f->entry);
    if (++f->work > kMaxFindWork || f->out->size() > kMaxFound) return;
    if ((mask >> (NSLOTS - 1)) & 1) {
      f->entry.push_back(' ');
      FindWhole(f, f->list->child(node, NSLOTS - 1), at);
      f->entry.pop_back();
    }
    if (at == f->letters.size()) return;
    const int slot = SlotOf(f->letters[at]);
    if (slot < 0 || !((mask >> slot) & 1)) return;
    f->entry.push_back(f->letters[at]);
    FindWhole(f, f->list->child(node, slot), at + 1);
    f->entry.pop_back();
  }

  static void FindLoose(Finder* f, uint32_t node, int size, int spare) {
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789 ";
    const uint64_t mask = f->list->mask(node);
    if (WordList::terminal(mask) && size >= LetterTree::kMinSize)
      f->out->push_back(f->entry);
    if (++f->work > kMaxFindWork || f->out->size() > kMaxFound) return;
    for (uint64_t rem = mask & ALL_SLOTS; rem != 0; rem &= rem - 1) {
      const int slot = __builtin_ctzll(rem);
      const bool space = (slot == NSLOTS - 1);
      const bool have = space || f->counts[slot] > 0;
      if (!have && spare == 0) continue;
      f->entry.push_back(kChars[slot]);
      if (have && !space) --f->counts[slot];
      FindLoose(f, f->list->child(node, slot), size + !space,
                spare - !have);
      if (have && !space) ++f->counts[slot];
      f->entry.pop_back();
    }
  }

  void FindEntries(ListUse const& use, std::string const& letters,
                   std::vector<std::string>* out) {
    Finder f;
    f.list = lists[use.list].get();
    f.letters = letters;
    f.out = out;
    f.work = 0;
    if (!use.loose) {
      for (size_t at = 0; at < letters.size(); ++at)
        FindWhole(&f, f.list->root(false), at);
    } else if (use.spare >= 0) {
      memset(f.counts, 0, sizeof(f.counts));
      for (char c : letters) if (SlotOf(c) >= 0) ++f.counts[SlotOf(c)];
      FindLoose(&f, f.list->root(false), 0, use.spare);
    }
    if (f.work > kMaxFindWork || out->size() > kMaxFound) out->clear();
    std::sort(out->begin(), out->end());
    out->erase(std::unique(out->begin(), out->end()), out->end());
  }

  int LoadList(std::string const& name) {
    auto found = list_ids.find(name);
    if (found != list_ids.end()) return found->second;
    // "^N" on a list that isn't of things from Wikidata: its N most used
    // entries (@common^3000, @noun^500, @noun:slang^100, @syn:happy^20).
    const size_t caret = name.find('^');
    if (caret != std::string::npos) {
      const std::string base = name.substr(0, caret);
      OpenItemDb();
      if (!item_db || item_db->Keys("cat:" + base.substr(0, base.find(':'))).empty()) {
        const int whole = LoadList(base);
        if (whole < 0) return -1;
        return MostUsed(name, base, whole, strtoul(name.c_str() + caret + 1, NULL, 10));
      }
    }
    const int sound = SoundList(name);
    if (sound >= 0) return sound;
    if (sound == -2) return -1;
    const int words = ThesaurusList(name);
    if (words >= 0) return words;
    if (words == -2) return -1;
    const int hidden = HiddenList(name);
    if (hidden >= 0) return hidden;
    if (hidden == -2) return -1;
    if (name.find_first_of(":^") != std::string::npos) return QualifiedList(name);
    return FileList(name);
  }

  // @name:q1:q2... (and ^N): the entries of @name that each qualifier
  // allows. A qualifier is a word for a fact about things (with the item
  // database, for categories of things: @actor:american), or else the name
  // of another list, whose entries the list's are cut down to (@noun:slang,
  // @bird:birdofprey).
  int QualifiedList(std::string const& full) {
    const size_t caret = full.find('^');
    const std::string name = full.substr(0, caret);
    const std::string cut = caret == std::string::npos ? "" : full.substr(caret);
    std::vector<std::string> words;
    size_t at = 0;
    for (size_t colon; (colon = name.find(':', at)) != std::string::npos; at = colon + 1)
      words.push_back(name.substr(at, colon - at));
    words.push_back(name.substr(at));
    OpenItemDb();
    const bool is_category = item_db && !item_db->Keys("cat:" + words[0]).empty();
    std::string with_facts = words[0];  // (and the qualifiers that are facts)
    std::vector<int> cut_to;
    for (size_t i = 1; i < words.size(); ++i) {
      if (is_category && (words[i] == "aka" || !item_db->Keys(words[i]).empty())) {
        with_facts += ":" + words[i];
        continue;
      }
      const int list = FileList(words[i]);
      if (list < 0) {
        error = "unknown qualifier \"" + words[i] + "\" in @" + name;
        return -1;
      }
      cut_to.push_back(list);
    }
    if (cut_to.empty()) return ItemList(full);
    const int start = with_facts + cut != words[0] ? LoadList(with_facts + cut)
                                                   : FileList(words[0]);
    if (start < 0) return -1;
    cut_to.insert(cut_to.begin(), start);
    std::vector<WordList const*> both;
    std::vector<uint32_t> nodes;
    for (int l : cut_to) {
      both.push_back(lists[l].get());
      nodes.push_back(lists[l]->root(false));
    }
    std::vector<std::vector<uint8_t>> entries;
    std::vector<uint8_t> entry;
    InAll(both, &nodes, &entry, &entries);
    return AddList(full, std::move(entries));
  }

  // How much words are used in everyday English (freq.tsv in the list
  // directory, from make-lists.py's wordfreq: "word<TAB>Zipf x 100"),
  // loaded when a pattern first uses ^N on a list of words.
  std::unordered_map<std::string, int> word_freq;
  bool word_freq_tried = false;

  bool LoadWordFreq() {
    if (!word_freq_tried) {
      word_freq_tried = true;
      FILE* fp = fopen((list_dir + "/freq.tsv").c_str(), "r");
      if (fp != NULL) {
        char* line = NULL;
        size_t alloc = 0;
        ssize_t len;
        while ((len = getline(&line, &alloc, fp)) > 0) {
          char* tab = strchr(line, '\t');
          if (tab == NULL) continue;
          word_freq[std::string(line, tab)] = atoi(tab + 1);
        }
        free(line);
        fclose(fp);
      }
    }
    return !word_freq.empty();
  }

  // Every entry of a list, as text.
  void Entries(WordList const& list, uint32_t node, std::string* entry,
               std::vector<std::string>* out) {
    static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789 ";
    const uint64_t mask = list.mask(node);
    if (WordList::terminal(mask) && !entry->empty()) out->push_back(*entry);
    for (uint64_t rem = mask & ALL_SLOTS; rem != 0; rem &= rem - 1) {
      const int slot = __builtin_ctzll(rem);
      entry->push_back(kChars[slot]);
      Entries(list, list.child(node, slot), entry, out);
      entry->pop_back();
    }
  }

  // The `most` entries of list `whole` (named `base`) used most: in the
  // order of base.order in the list directory if there is one (@common's,
  // from Wikipedia), or else by everyday use (freq.tsv; a phrase counts as
  // its rarest word, and a bit less for each word after the first, and
  // entries with words it doesn't know are left out).
  int MostUsed(std::string const& name, std::string const& base, int whole, size_t most) {
    std::vector<std::string> all;
    std::string entry;
    Entries(*lists[whole], lists[whole]->root(false), &entry, &all);
    std::vector<std::vector<uint8_t>> entries;
    std::vector<uint8_t> e;
    FILE* fp = base.find(':') == std::string::npos
                   ? fopen((list_dir + "/" + base + ".order").c_str(), "r") : NULL;
    if (fp != NULL) {
      std::sort(all.begin(), all.end());
      char* line = NULL;
      size_t alloc = 0;
      ssize_t len;
      while (entries.size() < most && (len = getline(&line, &alloc, fp)) > 0) {
        const std::string word(line, line[len - 1] == '\n' ? len - 1 : len);
        if (std::binary_search(all.begin(), all.end(), word) && ToEntry(word, &e))
          entries.push_back(e);
      }
      free(line);
      fclose(fp);
      return AddList(name, std::move(entries));
    }
    if (!LoadWordFreq()) {
      error = "@" + name + ": no word frequencies to tell the most used "
              "(freq.tsv is missing)";
      return -1;
    }
    std::vector<std::pair<int, std::string>> scored;
    for (std::string const& text : all) {
      int score = INT_MAX, words = 0;
      size_t at = 0;
      for (size_t space; at <= text.size(); at = space + 1) {
        space = text.find(' ', at);
        if (space == std::string::npos) space = text.size();
        auto f = word_freq.find(text.substr(at, space - at));
        if (f == word_freq.end()) {
          score = INT_MIN;
          break;
        }
        score = std::min(score, f->second);
        ++words;
      }
      if (score != INT_MIN) scored.emplace_back(-(score - 100 * (words - 1)), text);
    }
    const size_t keep = std::min(most, scored.size());
    std::partial_sort(scored.begin(), scored.begin() + keep, scored.end());
    for (size_t i = 0; i < keep; ++i)
      if (ToEntry(scored[i].second, &e)) entries.push_back(e);
    return AddList(name, std::move(entries));
  }

  // The entries in all of `in`, walking them together from `nodes`.
  static void InAll(std::vector<WordList const*> const& in, std::vector<uint32_t>* nodes,
                    std::vector<uint8_t>* entry, std::vector<std::vector<uint8_t>>* out) {
    uint64_t mask = ~uint64_t(0);
    for (size_t i = 0; i < in.size(); ++i) mask &= in[i]->mask((*nodes)[i]);
    if (WordList::terminal(mask) && !entry->empty()) out->push_back(*entry);
    for (uint64_t rem = mask & ALL_SLOTS; rem != 0; rem &= rem - 1) {
      const int slot = __builtin_ctzll(rem);
      std::vector<uint32_t> next(in.size());
      for (size_t i = 0; i < in.size(); ++i) next[i] = in[i]->child((*nodes)[i], slot);
      entry->push_back(slot);
      InAll(in, &next, entry, out);
      entry->pop_back();
    }
  }

  // A list file in the list directory.
  int FileList(std::string const& name) {
    auto found = list_ids.find(name);
    if (found != list_ids.end()) return found->second;
    std::unique_ptr<WordList> list(new WordList);
    std::string why;
    if (!list->Open(list_dir + "/" + name + ".list", &why)) {
      error = "unknown list @" + name;  // (why has paths; don't show them)
      if (getenv("NUTRIMATIC_DEBUG") != NULL) error += " (" + why + ")";
      return -1;
    }
    lists.push_back(std::move(list));
    list_ids[name] = lists.size() - 1;
    return lists.size() - 1;
  }

  // The rest of the entries of a word list from one of its nodes. Every
  // node leads to an entry, so these never need liveness checks.
  Id Dict(int list, uint32_t node) {
    const uint64_t mask = lists[list]->mask(node);
    if ((mask & ALL_SLOTS) == 0) return WordList::terminal(mask) ? EPS : EMPTY;
    Node n = {};
    n.kind = K_DICT;
    n.set = mask;
    n.a = list;
    n.b = node;
    return Intern(n);
  }

  // Strings a matches with exactly one letter or digit changed to another
  // (spaces stay where they are). Not for terms with variables either.
  Id Ham(Id a) {
    if (a == EMPTY || a == EPS) return EMPTY;
    Node n = {};
    n.kind = K_HAM;
    n.a = a;
    n.b = -1;
    return Intern(n);
  }

  // A container (see K_INS): the rest of outer, with a string of inner
  // inside it, which can start here if `open` (outer has read a letter).
  Id Ins(Id outer, Id inner, bool open) {
    if (outer == EMPTY || outer == EPS || inner == EMPTY || inner == EPS) return EMPTY;
    Node n = {};
    n.kind = K_INS;
    n.a = outer;
    n.b = inner;
    n.set = open ? 1 : 0;
    return Intern(n);
  }

  // A deletion (see K_DEL): the rest of outer with a string of cut taken
  // out, here or further on.
  std::unordered_map<int64_t, Id> del_memo;
  int64_t skip_giveups = 0;  // deletions that stopped looking (see Skips)

  Id Del(Id outer, Id cut) {
    if (outer == EMPTY || cut == EMPTY) return EMPTY;
    const int64_t key = int64_t(outer) << 32 | uint32_t(cut);
    auto found = del_memo.find(key);
    if (found != del_memo.end()) return found->second;
    std::vector<Id> after = Skips(outer, cut);
    Node n = {};
    n.kind = K_DEL;
    n.a = outer;
    n.b = cut;
    n.kids.swap(after);
    const Id out = Intern(n);
    del_memo[key] = out;
    return out;
  }

  // The states outer goes to by reading a string of cut (with a letter in
  // it): reading both together until cut can end. (Gives up after a while,
  // for cuts that match nearly anything: _+ is any stretch of anything.)
  std::vector<Id> Skips(Id outer, Id cut) {
    static const int64_t kSkipBudget = 200000;
    std::vector<Id> out;
    std::vector<std::pair<Id, Id>> stack = {{outer, cut}};
    std::unordered_map<int64_t, bool> seen;
    int64_t work = 0;
    while (!stack.empty()) {
      const Id x = stack.back().first, y = stack.back().second;
      stack.pop_back();
      const uint64_t both = nodes[x].first & nodes[y].first;
      for (uint64_t rem = both; rem != 0; rem &= rem - 1) {
        const int slot = __builtin_ctzll(rem);
        const Id x2 = Derive(x, slot);
        if (x2 == EMPTY) continue;
        const Id y2 = Derive(y, slot);
        if (y2 == EMPTY) continue;
        // (A cut of only spaces isn't one: cut's own spaces are optional
        // around its letters, so it can only end after one.)
        if (nodes[y2].nullable) out.push_back(x2);
        const int64_t key = int64_t(x2) << 32 | uint32_t(y2);
        if (!seen.emplace(key, true).second) continue;
        if (++work > kSkipBudget) {
          ++skip_giveups;
          stack.clear();
          break;
        }
        stack.emplace_back(x2, y2);
      }
    }
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    return out;
  }

  Id And(std::vector<Id> const& in) {
    std::vector<Id> flat;
    bool has_eps = false;
    for (Id k : in) {
      if (k == EMPTY) return EMPTY;
      if (k == EPS) {
        has_eps = true;
      } else if (nodes[k].kind == K_AND) {
        flat.insert(flat.end(), nodes[k].kids.begin(), nodes[k].kids.end());
      } else {
        flat.push_back(k);
      }
    }
    if (has_eps) {  // only the empty string can match
      for (Id k : flat) if (!nodes[k].nullable) return EMPTY;
      return EPS;
    }
    std::sort(flat.begin(), flat.end());
    flat.erase(std::unique(flat.begin(), flat.end()), flat.end());
    if (flat.empty()) return EPS;
    if (flat.size() == 1) return flat[0];
    Node n = {};
    n.kind = K_AND;
    n.a = n.b = -1;
    n.kids.swap(flat);
    return Intern(n);
  }

  Id And(Id a, Id b) { return And(std::vector<Id>{a, b}); }

  // Anagram states differ only in how many of each part remain, so the list
  // of distinct parts is stored once per anagram (in perm_parts) and each
  // state just holds the counts, packed two 16-bit counts per Id.
  std::vector<std::vector<Id>> perm_parts;

  static int PermCount(Node const& n, size_t i) {
    return (uint32_t(n.kids[i / 2]) >> (16 * (i % 2))) & 0xFFFF;
  }

  // An anagram can also have the letters of a word list's entry in it,
  // "loose": anywhere among its other parts, rather than together as a part
  // would be (<@@color>, an anagram of a color; <s@@color>, of a color and
  // an s). The entry is whichever one has the letters: the state of the
  // loose letters is how many of each have been used, and it goes on while
  // some entry has those (see LetterTree). The state of an anagram with a
  // loose list also has that (b, an id in loose_states). (One list only:
  // the letters of an entry of each of two lists are so many, of so many
  // kinds, that a search rarely gets to the end of a phrase.)
  struct Loose {
    int tree;   // the list's letters, in letter_trees
    int spare;  // how many of the entry's letters are left out (-1: any)
  };
  struct LooseState {
    int loose;
    uint8_t used[LetterTree::kLetters];  // by slot
    int total;
    bool whole;     // it can end here
    uint64_t more;  // slots of the letters that might come next (a superset)
    int least;      // the fewest more it needs
  };
  std::vector<std::unique_ptr<LetterTree>> letter_trees;
  std::unordered_map<int, int> list_trees;  // list -> its tree
  std::vector<Loose> looses;
  std::vector<LooseState> loose_states;
  std::unordered_map<std::string, int> loose_state_ids;  // (-1: no entry)
  std::vector<char> perm_spaced;  // per anagram: spaces go between loose letters

  int NewLoose(int list, int spare) {
    auto tree = list_trees.find(list);
    if (tree == list_trees.end()) {
      letter_trees.emplace_back(new LetterTree(*lists[list]));
      tree = list_trees.emplace(list, letter_trees.size() - 1).first;
    }
    for (size_t i = 0; i < looses.size(); ++i)
      if (looses[i].tree == tree->second && looses[i].spare == spare) return i;
    looses.push_back(Loose{tree->second, spare});
    return looses.size() - 1;
  }

  // The state of a loose list with these letters used, or -1 if no entry
  // has them.
  int LooseAt(int loose, const uint8_t* used, int total) {
    std::string key((const char*) &loose, sizeof(loose));
    key.append((const char*) used, LetterTree::kLetters);
    auto known = loose_state_ids.find(key);
    if (known != loose_state_ids.end()) return known->second;

    const int spare = looses[loose].spare;
    const LetterTree::Found found =
        letter_trees[looses[loose].tree]->Find(used, total, std::max(spare, 0));
    int id = -1;
    if (found.some) {
      LooseState state;
      state.loose = loose;
      memcpy(state.used, used, sizeof(state.used));
      state.total = total;
      state.whole = spare < 0 || found.whole;
      state.more = found.more;
      state.least = spare < 0 ? 0 : found.least;
      id = loose_states.size();
      loose_states.push_back(state);
    }
    loose_state_ids[key] = id;
    return id;
  }

  int LooseStart(int loose) {
    const uint8_t none[LetterTree::kLetters] = {0};
    return LooseAt(loose, none, 0);
  }

  // The state after one more letter is used, or -1.
  int LooseNext(int state, int slot) {
    if (slot >= LetterTree::kLetters) return -1;
    LooseState next = loose_states[state];
    if (!((next.more >> slot) & 1)) return -1;
    ++next.used[slot];
    return LooseAt(next.loose, next.used, next.total + 1);
  }

  int NewPermDef(std::vector<Id> const& parts, bool spaced) {
    perm_parts.push_back(parts);
    perm_spaced.push_back(spaced);
    return perm_parts.size() - 1;
  }

  // A new anagram of the given parts (any order, possibly repeated), and
  // of loose letters (from NewLoose) if any. With spaced, spaces can go
  // between those (as they can between unquoted parts).
  Id NewPerm(std::vector<Id> parts, int loose = -1, bool spaced = false) {
    std::sort(parts.begin(), parts.end());
    std::vector<Id> unique;
    std::vector<int> counts;
    for (Id p : parts) {
      if (p == EMPTY) return EMPTY;
      if (p == EPS) continue;
      if (!unique.empty() && unique.back() == p) {
        ++counts.back();
      } else {
        unique.push_back(p);
        counts.push_back(1);
      }
    }
    if (loose < 0) return Perm(NewPermDef(unique, false), counts);
    const int start = LooseStart(loose);
    if (start < 0) return EMPTY;
    return Perm(NewPermDef(unique, spaced), counts, start);
  }

  Id Perm(int def, std::vector<int> const& counts, int loose = -1) {
    int total = 0, last = -1;
    for (size_t i = 0; i < counts.size(); ++i) {
      assert(counts[i] >= 0 && counts[i] <= 0xFFFF);
      total += counts[i];
      if (counts[i] > 0) last = i;
    }
    if (loose < 0) {
      if (total == 0) return EPS;
      if (total == 1) return perm_parts[def][last];
    }

    Node n = {};
    n.kind = K_PERM;
    n.a = def;
    n.b = loose;
    n.kids.assign((counts.size() + 1) / 2, 0);
    for (size_t i = 0; i < counts.size(); ++i)
      n.kids[i / 2] |= Id(uint32_t(counts[i]) << (16 * (i % 2)));
    return Intern(n);
  }

  //
  // Reversal: Reverse(r) matches the reverse of every string r matches.
  // Used to search a reversed index when a pattern is constrained at the end.
  //

  std::unordered_map<Id, Id> reversed;
  std::unordered_map<int, int> reversed_perm;

  Id Reverse(Id n) {
    auto found = reversed.find(n);
    if (found != reversed.end()) return found->second;

    Id out = n;
    switch (nodes[n].kind) {
      case K_EMPTY:
      case K_EPS:
      case K_SET:
      case K_VAR:
        break;
      case K_CAT: {
        Id a = nodes[n].a, b = nodes[n].b;
        out = Cat(Reverse(b), Reverse(a));
        break;
      }
      case K_EXCL: {
        uint64_t used = nodes[n].set;
        out = Excl(used, Reverse(nodes[n].a));
        break;
      }
      case K_STAR:
        out = Star(Reverse(nodes[n].a));
        break;
      case K_NOT:
        out = Not(Reverse(nodes[n].a));
        break;
      case K_HAM:
        out = Ham(Reverse(nodes[n].a));
        break;
      case K_INS: {
        // (Only parsed patterns get reversed: the inner one can't have
        // started yet.)
        const Id a = nodes[n].a, b = nodes[n].b;
        out = Ins(Reverse(a), Reverse(b), false);
        break;
      }
      case K_DEL: {
        const Id a = nodes[n].a, b = nodes[n].b;
        out = Del(Reverse(a), Reverse(b));
        break;
      }
      case K_GREF: {
        const int g = ReversedGroup(nodes[n].a);
        if (group_expr[g] < 0 && group_expr[nodes[n].a] >= 0)
          group_expr[g] = Reverse(group_expr[nodes[n].a]);
        out = GRef(g);
        break;
      }
      case K_GCAP:
      case K_GLIT:
        assert(false);  // (only parsed patterns get reversed)
        break;
      case K_DICT: {
        // (Only whole lists get reversed, before any searching.)
        WordList const& list = *lists[nodes[n].a];
        const uint32_t node = nodes[n].b;
        assert(node == list.root(false) || node == list.root(true));
        out = Dict(nodes[n].a, list.root(node == list.root(false)));
        break;
      }
      case K_OR:
      case K_AND: {
        std::vector<Id> kids = nodes[n].kids, r;
        for (Id k : kids) r.push_back(Reverse(k));
        out = (nodes[n].kind == K_OR) ? Or(r) : And(r);
        break;
      }
      case K_PERM: {
        const int def = nodes[n].a;
        auto rdef = reversed_perm.find(def);
        int new_def;
        if (rdef != reversed_perm.end()) {
          new_def = rdef->second;
        } else {
          std::vector<Id> parts = perm_parts[def], rparts;
          for (Id part : parts) rparts.push_back(Reverse(part));
          new_def = NewPermDef(rparts, perm_spaced[def]);
          reversed_perm[def] = new_def;
        }
        std::vector<int> counts;
        for (size_t i = 0; i < perm_parts[def].size(); ++i)
          counts.push_back(PermCount(nodes[n], i));
        // (Loose letters are in any order, so backwards they're the same.)
        const int loose = nodes[n].b;
        out = Perm(new_def, counts, loose);
        break;
      }
    }
    reversed[n] = out;
    return out;
  }

  // The fewest letters (characters other than space) in any match, or a
  // lower bound on it (for K_AND, the most of the operands' minimums).
  int MinLetters(Id n, std::unordered_map<Id, int>* memo) {
    const int kNever = 1 << 20;
    auto found = memo->find(n);
    if (found != memo->end()) return found->second;
    Node const& node = nodes[n];
    int out = 0;
    switch (node.kind) {
      case K_EMPTY: out = kNever; break;
      case K_EPS: case K_STAR: case K_NOT: out = 0; break;
      case K_HAM: out = MinLetters(node.a, memo); break;
      case K_INS: {
        const Id a = node.a, b = node.b;
        out = std::min(kNever, MinLetters(a, memo) + MinLetters(b, memo));
        break;
      }
      case K_DEL: out = 0; break;  // (a lower bound)
      case K_DICT: out = WordList::terminal(node.set) ? 0 : 1; break;
      case K_GREF:
        out = std::max(1, group_expr[node.a] >= 0 ? MinLetters(group_expr[node.a], memo) : 1);
        break;
      case K_GCAP: out = 0; break;
      case K_GLIT: out = text_size[node.a] - node.b; break;
      case K_SET: out = ((node.set >> SlotOf(' ')) & 1) ? 0 : 1; break;
      case K_VAR: out = 1; break;
      case K_EXCL: out = MinLetters(node.a, memo); break;
      case K_CAT:
        out = std::min(kNever, MinLetters(node.a, memo) +
                                   MinLetters(node.b, memo));
        break;
      case K_OR:
        out = kNever;
        for (Id k : node.kids) out = std::min(out, MinLetters(k, memo));
        break;
      case K_AND:
        for (Id k : node.kids) out = std::max(out, MinLetters(k, memo));
        break;
      case K_PERM: {
        std::vector<Id> parts = perm_parts[node.a];
        for (size_t i = 0; i < parts.size(); ++i) {
          int count = PermCount(nodes[n], i);
          if (count > 0)
            out = std::min(kNever, out + count * MinLetters(parts[i], memo));
        }
        if (nodes[n].b >= 0)
          out = std::min(kNever, out + loose_states[nodes[n].b].least);
        break;
      }
    }
    (*memo)[n] = out;
    return out;
  }

  // Roughly how many viable strings of up to `depth` characters start a
  // match (spaces that don't change the state aren't counted). Lower means
  // the pattern is more constrained at its start.
  double Branching(Id n, int depth, std::unordered_map<int64_t, double>* memo) {
    if (depth == 0) return 0;
    int64_t key = int64_t(n) * 8 + depth;
    auto found = memo->find(key);
    if (found != memo->end()) return found->second;
    double total = 0;
    for (int slot = 0; slot < NSLOTS; ++slot) {
      if (!((nodes[n].first >> slot) & 1)) continue;
      Id next = Next(n, slot);
      if (next == EMPTY || next == n || !Live(next)) continue;
      total += 1 + Branching(next, depth - 1, memo);
    }
    (*memo)[key] = total;
    return total;
  }

  //
  // Derivatives: Derive(r, c) matches { s : c s in r }. Memoized per node.
  //

  // The state after reading a character: Derive for terms without
  // variables, otherwise the pairwise derivative below with each binding
  // substituted in. Memoized in the same transition table.
  Id Next(Id n, int slot) {
    if (!nodes[n].has_var) return Derive(n, slot);
    if (!((nodes[n].first >> slot) & 1)) return EMPTY;
    Id memo = Trans(n, slot);
    if (memo != UNKNOWN) return memo;

    // (Alternatives from a K_EXCL have already been bound; the rest come
    // from terms with no letters used yet.)
    std::vector<Id> outs;
    for (Pair const& p : DerivePairs(n, slot)) {
      if (p.vars == 0) {
        outs.push_back(p.term);
      } else {
        outs.push_back(Excl(uint64_t(1) << slot, Bind(p.term, VarOf(p.vars), slot)));
      }
    }
    Id out = Or(outs);
    Trans(n, slot) = out;
    return out;
  }

  // The memoized transition of a term for a character in its first set.
  static int TransIndex(Node const& n, int slot) {
    if (n.wide) return slot;
    return __builtin_popcountll(n.first & ((uint64_t(1) << slot) - 1));
  }

  int& Trans(Id n, int slot) {
    Node& node = nodes[n];
    if (node.trans < 0) {
      const int size = __builtin_popcountll(node.first);
      node.wide = size > NSLOTS / 2;
      node.trans = trans.AddRow(node.wide ? NSLOTS : size);
    }
    return trans.at(node.trans, TransIndex(node, slot));
  }

  // Derivative of a term with variables, as alternatives: each one is the
  // rest of the match, given that the character was consumed by the
  // variable in `vars` (one bit), or by no variable (vars == 0). Two
  // variables can never consume the same character, as they're different
  // letters. Alternatives with the same vars are merged.
  struct Pair {
    uint32_t vars;
    Id term;
  };
  std::unordered_map<int64_t, std::vector<Pair>> pair_memo;

  static int VarOf(uint32_t one_bit) {
    int v = 0;
    while (!((one_bit >> v) & 1)) ++v;
    return v;
  }

  std::vector<Pair> DerivePairs(Id n, int slot) {
    if (!nodes[n].has_var) {
      Id d = Derive(n, slot);
      if (d == EMPTY) return {};
      return {Pair{0, d}};
    }

    // (Copy what's needed: deriving adds nodes, which can move nodes[n].)
    const Kind kind = nodes[n].kind;
    const Id a = nodes[n].a, b = nodes[n].b;
    const uint64_t set = nodes[n].set;
    const std::vector<Id> kids = nodes[n].kids;

    // States (a K_EXCL, or an OR of them) are derived once, by Next, so
    // only memoize the terms inside them, which states share.
    bool memoize = (kind != K_EXCL);
    if (kind == K_OR)
      for (Id k : kids) memoize = memoize && nodes[k].kind != K_EXCL;
    const int64_t key = int64_t(n) * NSLOTS + slot;
    if (memoize) {
      auto found = pair_memo.find(key);
      if (found != pair_memo.end()) return found->second;
    }

    std::vector<Pair> out;
    switch (kind) {
      case K_VAR:
        if ((set >> slot) & 1) out.push_back({uint32_t(1) << a, EPS});
        break;

      case K_EXCL:
        // Bind here, where the used letters are known.
        for (Pair const& p : DerivePairs(a, slot)) {
          if (p.vars == 0) {
            out.push_back({0, Excl(set, p.term)});
          } else if (!((set >> slot) & 1)) {
            Id bound = Bind(p.term, VarOf(p.vars), slot);
            out.push_back({0, Excl(set | (uint64_t(1) << slot), bound)});
          }
        }
        break;

      case K_CAT:
        for (Pair const& p : DerivePairs(a, slot))
          out.push_back({p.vars, Cat(p.term, b)});
        if (nodes[a].nullable)
          for (Pair const& p : DerivePairs(b, slot)) out.push_back(p);
        break;

      case K_STAR:
        for (Pair const& p : DerivePairs(a, slot))
          out.push_back({p.vars, Cat(p.term, n)});
        break;

      case K_OR:
        for (Id k : kids)
          for (Pair const& p : DerivePairs(k, slot)) out.push_back(p);
        break;

      case K_AND: {
        // Every operand reads the character: combine their alternatives,
        // dropping combinations where two variables would read it.
        std::vector<std::pair<uint32_t, std::vector<Id>>> acc = {{0, {}}}, next;
        for (Id k : kids) {
          std::vector<Pair> d = DerivePairs(k, slot);
          next.clear();
          for (auto const& x : acc) {
            for (Pair const& p : d) {
              if (x.first != 0 && p.vars != 0 && x.first != p.vars) continue;
              next.push_back({x.first | p.vars, x.second});
              next.back().second.push_back(p.term);
            }
          }
          acc.swap(next);
          if (acc.empty()) break;
        }
        for (auto const& x : acc) out.push_back({x.first, And(x.second)});
        break;
      }

      case K_PERM: {
        const size_t num = perm_parts[a].size();
        std::vector<int> counts;
        std::vector<std::vector<Pair>> dparts(num);
        bool all_same = true, any = false;
        for (size_t i = 0; i < num; ++i) {
          counts.push_back(PermCount(nodes[n], i));
          if (counts.back() == 0) continue;
          any = true;
          Id part = perm_parts[a][i];
          dparts[i] = DerivePairs(part, slot);
          if (!(dparts[i].size() == 1 && dparts[i][0].vars == 0 &&
                dparts[i][0].term == part))
            all_same = false;
        }
        all_same = all_same && any;
        const int moved = b >= 0 ? LooseNext(b, slot) : -1;  // as in Derive
        const bool spaced = b >= 0 && slot == NSLOTS - 1 && perm_spaced[a];
        if (all_same || spaced) out.push_back({0, n});
        for (size_t i = 0; i < num && !all_same; ++i) {
          if (dparts[i].empty()) continue;
          --counts[i];
          Id rest = Perm(a, counts, b);
          ++counts[i];
          for (Pair const& p : dparts[i])
            out.push_back({p.vars, Cat(p.term, rest)});
        }
        if (moved >= 0) out.push_back({0, Perm(a, counts, moved)});
        break;
      }

      default:
        assert(false);  // terms without variables are handled above
    }

    // Merge alternatives with the same binding.
    std::sort(out.begin(), out.end(),
              [](Pair const& x, Pair const& y) { return x.vars < y.vars; });
    std::vector<Pair> merged;
    for (size_t i = 0; i < out.size();) {
      size_t j = i;
      std::vector<Id> terms;
      while (j < out.size() && out[j].vars == out[i].vars)
        terms.push_back(out[j++].term);
      Id t = Or(terms);
      if (t != EMPTY) merged.push_back({out[i].vars, t});
      i = j;
    }
    if (memoize) pair_memo[key] = merged;
    return merged;
  }

  // Substitutes letter `slot` for variable v throughout term t (which has
  // no K_EXCL inside: those only wrap whole states).
  std::unordered_map<int64_t, int> bound_perm;  // (def, v, slot) -> new def

  Id Bind(Id t, int v, int slot) {
    std::unordered_map<Id, Id> memo;
    return BindRec(t, v, slot, &memo);
  }

  Id BindRec(Id t, int v, int slot, std::unordered_map<Id, Id>* memo) {
    if (!((nodes[t].vars >> v) & 1)) return t;
    auto found = memo->find(t);
    if (found != memo->end()) return found->second;

    const Kind kind = nodes[t].kind;
    const Id a = nodes[t].a, b = nodes[t].b;
    const std::vector<Id> kids = nodes[t].kids;
    const uint64_t bit = uint64_t(1) << slot;

    Id out = t;
    switch (kind) {
      case K_VAR:
        out = Set(bit);  // (only v gets here)
        break;
      case K_CAT:
        out = Cat(BindRec(a, v, slot, memo), BindRec(b, v, slot, memo));
        break;
      case K_STAR:
        out = Star(BindRec(a, v, slot, memo));
        break;
      case K_OR:
      case K_AND: {
        std::vector<Id> bound;
        for (Id k : kids) bound.push_back(BindRec(k, v, slot, memo));
        out = (kind == K_OR) ? Or(bound) : And(bound);
        break;
      }
      case K_PERM: {
        const int64_t key = (int64_t(a) * 26 + v) * NSLOTS + slot;
        int def;
        auto known = bound_perm.find(key);
        if (known != bound_perm.end()) {
          def = known->second;
        } else {
          std::vector<Id> parts = perm_parts[a], bparts;
          for (Id part : parts) bparts.push_back(BindRec(part, v, slot, memo));
          def = NewPermDef(bparts, perm_spaced[a]);
          bound_perm[key] = def;
        }
        std::vector<int> counts;
        out = EPS;
        for (size_t i = 0; i < perm_parts[def].size(); ++i) {
          counts.push_back(PermCount(nodes[t], i));
          if (counts.back() > 0 && perm_parts[def][i] == EMPTY) out = EMPTY;
        }
        if (out != EMPTY) out = Perm(def, counts, b);
        break;
      }
      default:
        assert(false);
    }
    (*memo)[t] = out;
    return out;
  }

  Id Derive(Id n, int slot) {
    assert(!nodes[n].has_var);
    // (Characters that can't start a match need no work, nor a row in the
    // table: with big word lists, most terms are only ever asked about
    // characters their list entries don't have.)
    if (!((nodes[n].first >> slot) & 1)) return EMPTY;
    Id memo = Trans(n, slot);
    if (memo != UNKNOWN) return memo;

    Id out = EMPTY;
    switch (nodes[n].kind) {
      case K_EMPTY:
      case K_EPS:
        out = EMPTY;
        break;

      case K_SET:
        out = (nodes[n].set >> slot) & 1 ? EPS : EMPTY;
        break;

      case K_VAR:  // handled by Next
      case K_EXCL:
        assert(false);
        break;

      case K_CAT: {
        Id a = nodes[n].a, b = nodes[n].b;
        out = Cat(Derive(a, slot), b);
        if (nodes[a].nullable) out = Or(out, Derive(b, slot));
        break;
      }

      case K_STAR:
        out = Cat(Derive(nodes[n].a, slot), n);
        break;

      case K_NOT:
        out = Not(Derive(nodes[n].a, slot));
        break;

      case K_GREF: {
        // The first occurrence reached captures the group.
        const int g = nodes[n].a;
        out = GCap(g, Derive(GroupPattern(n), slot), Extend(0, slot), EPS);
        break;
      }

      case K_GCAP: {
        // Either the capture goes on, or it ended before this character.
        const Id inner = nodes[n].a, rest = nodes[n].b;
        const int group = nodes[n].kids[0], text = nodes[n].kids[1];
        Id more = GCap(group, Derive(inner, slot), Extend(text, slot), rest);
        Id done = nodes[inner].nullable
                      ? Derive(BindGroup(rest, group, text), slot) : EMPTY;
        out = Or(more, done);
        break;
      }

      case K_GLIT: {
        const int text = nodes[n].a, at = nodes[n].b;
        const bool reversed = nodes[n].set != 0;
        if (LitAt(text, at, reversed) == slot) out = GLit(text, at + 1, reversed);
        break;
      }

      case K_DICT:
        if ((nodes[n].set >> slot) & 1)
          out = Dict(nodes[n].a, lists[nodes[n].a]->child(nodes[n].b, slot));
        break;

      case K_INS: {
        // Either the outer string goes on, or the inner one starts here
        // and the outer one's rest (with a letter) comes after it.
        const Id outer = nodes[n].a, inner = nodes[n].b;
        const bool open = nodes[n].set != 0;
        out = Ins(Derive(outer, slot), inner, open || ((NONSPACE >> slot) & 1));
        if (open) out = Or(out, Cat(Derive(inner, slot), And(outer, some_letter)));
        break;
      }

      case K_DEL: {
        // Either the cut is further on, or it was here and this is the
        // first character after it.
        const Id outer = nodes[n].a, cut = nodes[n].b;
        const std::vector<Id> after = nodes[n].kids;
        std::vector<Id> terms = {Del(Derive(outer, slot), cut)};
        for (Id k : after) terms.push_back(Derive(k, slot));
        out = Or(terms);
        break;
      }

      case K_HAM: {
        // Either this character is right and the change comes later, or
        // it's the changed one: a different letter or digit was meant.
        const Id a = nodes[n].a;
        std::vector<Id> terms = {Ham(Derive(a, slot))};
        if ((NONSPACE >> slot) & 1) {
          for (int other = 0; other < NSLOTS; ++other) {
            if (other == slot || !((NONSPACE >> other) & 1)) continue;
            if (!((nodes[a].first >> other) & 1)) continue;
            terms.push_back(Derive(a, other));
          }
        }
        out = Or(terms);
        break;
      }

      case K_OR:
      case K_AND: {
        const bool is_and = (nodes[n].kind == K_AND);
        std::vector<Id> kids = nodes[n].kids, d;
        for (Id k : kids) {
          d.push_back(Derive(k, slot));
          if (is_and && d.back() == EMPTY) break;  // And() will be EMPTY
        }
        out = is_and ? And(d) : Or(d);
        break;
      }

      case K_PERM: {
        // Some part goes first, and the rest are an anagram of what's left:
        //   D(<p1..pn>) = OR_i D(pi) <p1..pn without pi>
        // (Parts that match empty and come before pi can equally well be
        // matched later, so they need no special treatment.)
        const int def = nodes[n].a, loose = nodes[n].b;
        const size_t num = perm_parts[def].size();
        std::vector<int> counts;
        std::vector<Id> dparts;
        bool all_same = true, any = false;
        for (size_t i = 0; i < num; ++i) {
          counts.push_back(PermCount(nodes[n], i));
          Id part = perm_parts[def][i];
          dparts.push_back(counts.back() > 0 ? Derive(part, slot) : EMPTY);
          if (counts.back() > 0) any = true;
          if (counts.back() > 0 && dparts.back() != part) all_same = false;
        }

        // If c leaves every part unchanged (like a space in unquoted
        // parts, which allow spaces anywhere) it leaves the anagram unchanged.
        all_same = all_same && any;

        // With loose letters, c can also be one of them, before any of the
        // parts that are left (or a space between them).
        const int moved = loose >= 0 ? LooseNext(loose, slot) : -1;
        const bool spaced =
            loose >= 0 && slot == NSLOTS - 1 && perm_spaced[def];

        std::vector<Id> terms;
        if (all_same || spaced) terms.push_back(n);
        for (size_t i = 0; i < num && !all_same; ++i) {
          if (dparts[i] == EMPTY) continue;
          --counts[i];
          terms.push_back(Cat(dparts[i], Perm(def, counts, loose)));
          ++counts[i];
        }
        if (moved >= 0) terms.push_back(Perm(def, counts, moved));
        out = Or(terms);
        break;
      }
    }

    Trans(n, slot) = out;
    return out;
  }

  //
  // Liveness: can this state still reach a match? Memoized depth-first
  // search over derivatives, with a work budget.
  //

  // What a liveness check looks at instead of a term with groups: each
  // group replaced by its plain pattern, dropping the requirement that
  // occurrences be the same text (and the text a capture has read so far,
  // which makes every capture state new, so a search through them would
  // only stop at its budget). This matches more, so it can keep dead ends,
  // but never prunes a live state.
  std::unordered_map<Id, Id> live_proxies;

  Id LiveProxy(Id t) {
    if (!nodes[t].has_group) return t;
    auto found = live_proxies.find(t);
    if (found != live_proxies.end()) return found->second;
    const Node n = nodes[t];
    Id out = t;
    switch (n.kind) {
      case K_GREF: out = GroupPattern(t); break;
      case K_GCAP: out = Cat(LiveProxy(n.a), LiveProxy(n.b)); break;
      case K_CAT: out = Cat(LiveProxy(n.a), LiveProxy(n.b)); break;
      case K_STAR: out = Star(LiveProxy(n.a)); break;
      case K_OR: case K_AND: {
        std::vector<Id> kids;
        for (Id k : n.kids) kids.push_back(LiveProxy(k));
        out = (n.kind == K_OR) ? Or(kids) : And(kids);
        break;
      }
      default: break;  // (! and misprints of groups would flip; anagrams rare)
    }
    live_proxies[t] = out;
    return out;
  }

  bool Live(Id start) {
    signed char known = nodes[start].live;
    if (known != 0) return known > 0;
    if (live_work >= LIVE_TOTAL_BUDGET || live_nodes >= LIVE_TOTAL_NODES)
      return true;
    const Id proxy = LiveProxy(start);
    if (proxy != start) {
      const bool live = Live(proxy);
      nodes[start].live = live ? 2 : -1;
      return live;
    }

    ++live_checks;
    if (++generation == 0) {
      for (Node& n : nodes) n.visit = 0;
      generation = 1;
    }

    struct Frame { Id node; int slot; };
    std::vector<Frame> stack;
    std::vector<Id> visited;
    nodes[start].visit = generation;
    visited.push_back(start);
    stack.push_back({start, 0});

    int64_t work = 0;
    const size_t nodes_before = nodes.size();
    bool found = false, gave_up = false;
    while (!stack.empty()) {
      Frame& top = stack.back();
      if (top.slot == NSLOTS) {
        stack.pop_back();
        continue;
      }
      Id next = LiveProxy(Next(top.node, top.slot++));
      if (nodes[next].live < 0 || nodes[next].visit == generation) continue;
      if (nodes[next].live > 0) {
        found = true;
        break;
      }
      if (++work > LIVE_CHECK_BUDGET ||
          nodes.size() - nodes_before > LIVE_NODE_BUDGET) {
        gave_up = true;
        break;
      }
      nodes[next].visit = generation;
      visited.push_back(next);
      stack.push_back({next, 0});
    }
    live_work += work;
    live_nodes += nodes.size() - nodes_before;

    if (found) {
      for (Frame const& f : stack) nodes[f.node].live = 1;
      return true;
    }
    if (gave_up) {
      ++live_giveups;
      nodes[start].live = 2;
      return true;
    }
    // Exhausted everything reachable without finding a match.
    for (Id v : visited) nodes[v].live = -1;
    return false;
  }

  //
  // Parser: mirrors expr-parse.cpp, building terms instead of FSTs, plus
  // pattern words (=...=) and the Qat-style operators in ParseFactor.
  //

  bool in_block = false;  // inside =...=, where letters are variables

  const char* ParseExpr(const char* p, Id* out, bool quoted) {
    p = ParseBranch(p, out, quoted);
    while (p != NULL && *p == '|') {
      Id branch = EMPTY;
      p = ParseBranch(p + 1, &branch, quoted);
      *out = Or(*out, branch);
    }
    return p;
  }

  const char* ParseBranch(const char* p, Id* out, bool quoted) {
    std::vector<Id> factors;
    Id first = EMPTY;
    p = ParseFactor(p, &first, quoted);
    factors.push_back(first);
    while (p != NULL && *p == '&') {
      Id next = EMPTY;
      p = ParseFactor(p + 1, &next, quoted);
      factors.push_back(next);
    }
    *out = And(factors);
    return p;
  }

  // A sequence of pieces, optionally with (as in Qat) prefix operators,
  // which apply to the rest of the sequence:
  //   !p    anything p doesn't match
  //   ~p    p backwards
  //   `p    p with exactly one letter wrong (a misprint), ?`p at most one
  //   7:p   p with 7 letters (spaces aren't counted); also 7-:, -7:, 5-7:
  // and an optional anagram part after a slash:
  //   /abc  an anagram of abc (as <abc>)
  //   p/abc p, using only the letters (parts) of abc, each at most once
  const char* ParseFactor(const char* p, Id* out, bool quoted) {
    struct Prefix { char op; int min, max; };
    std::vector<Prefix> prefixes;
    for (;;) {
      int min, max;
      const char* n;
      if (*p == '!' || *p == '~' || *p == '`') {
        prefixes.push_back({*p++, 0, 0});
      } else if (p[0] == '?' && p[1] == '`') {
        prefixes.push_back({'?', 0, 0});
        p += 2;
      } else if ((n = ParseLength(p, &min, &max)) != NULL) {
        prefixes.push_back({':', min, max});
        p = n;
      } else {
        break;
      }
    }

    // (Lists under a "!" are noted as such: a match isn't made of them.)
    const int nots = std::count_if(prefixes.begin(), prefixes.end(),
                                   [](Prefix const& pre) { return pre.op == '!'; });
    negations += nots;
    std::vector<Id> pieces;
    ParsePieces(&p, &pieces, quoted);
    *out = EPS;
    for (size_t i = pieces.size(); i > 0; --i) *out = Cat(pieces[i - 1], *out);

    if (*p == '/') {
      // (The letters to use ignore spaces, as if unquoted, since the
      // pattern before the slash says where the spaces go.)
      ++p;
      std::vector<Id> parts;
      int loose = -1;
      const bool tight = quoted && pieces.empty();
      for (;;) {
        Id part = EMPTY;
        const bool list = (p[0] == '@' && p[1] == '@');
        const char* n = list ? ParseLoose(p, !pieces.empty(), &loose)
                             : ParsePiece(p, &part, tight);
        if (n == NULL) break;
        if (!list) parts.push_back(part);
        p = n;
      }
      if ((parts.empty() && loose < 0) || parts.size() > 0xFFFF) return NULL;
      if (pieces.empty()) {
        *out = NewPerm(parts, loose, !tight);
      } else {
        for (Id& part : parts) part = Or(EPS, part);
        *out = And(*out, Cat(space_star, NewPerm(parts, loose, true)));
      }
    }

    // A container or deletion: "A%B", B inside A, or "A\B", A with B taken
    // out (B is a sequence like this one, with prefixes of its own; the
    // prefixes before A apply to the result).
    if (*p == '%' || *p == '\\') {
      const char op = *p;
      Id inner = EMPTY;
      const char* n = ParseFactor(p + 1, &inner, quoted);
      if (n == NULL) return NULL;
      for (Id part : {*out, inner}) {
        if (nodes[part].has_var || nodes[part].has_group) {
          error = std::string("A") + op + "B (a " +
                  (op == '%' ? "container" : "deletion") +
                  ") can't have groups or pattern words in it";
          return NULL;
        }
      }
      if (*out == EPS || inner == EPS) return NULL;
      *out = (op == '%') ? Ins(*out, inner, false) : Del(*out, inner);
      p = n;
    }

    negations -= nots;
    for (size_t i = prefixes.size(); i > 0; --i) {
      Prefix const& pre = prefixes[i - 1];
      if (pre.op != '~' && pre.op != ':' && nodes[*out].has_var)
        return NULL;  // can't negate or misprint pattern words
      switch (pre.op) {
        case '!': *out = Not(*out); break;
        case '~': *out = Reverse(*out); break;
        case '`': {
          // (`{X} is {`X}, a misprint of the group's text, which can't be
          // the text itself.)
          const Id group = MisprintedGroup(*out);
          *out = group >= 0 ? group : And(Ham(*out), Not(*out));
          break;
        }
        case '?': {
          const Id group = MisprintedGroup(*out);
          *out = Or(*out, group >= 0 ? group : Ham(*out));
          break;
        }
        case ':': *out = And(*out, Letters(pre.min, pre.max)); break;
      }
    }
    return p;
  }

  void ParsePieces(const char** p, std::vector<Id>* pieces, bool quoted) {
    for (;;) {
      Id piece = EMPTY;
      const char* n = ParsePiece(*p, &piece, quoted);
      if (n == NULL) return;
      pieces->push_back(piece);
      *p = n;
    }
  }

  // A length prefix: "7:", "7-:", "-7:" or "5-7:" (nothing else has a colon).
  static const char* ParseLength(const char* p, int* min, int* max) {
    const char* q = p;
    while (*q >= '0' && *q <= '9') ++q;
    const bool has_min = (q > p);
    *min = has_min ? atoi(p) : 0;
    *max = *min;
    if (*q == '-') {
      const char* r = ++q;
      while (*q >= '0' && *q <= '9') ++q;
      *max = (q > r) ? atoi(r) : INT_MAX;
      if (!has_min && q == r) return NULL;
    } else if (!has_min) {
      return NULL;
    }
    if (*q != ':' || *max < *min || (*max > 255 && *max < INT_MAX)) return NULL;
    return q + 1;
  }

  // Any string with min to max letters or digits (and any spaces).
  Id Letters(int min, int max) {
    Id one = Cat(space_star, Set(NONSPACE)), tail = EPS;
    if (max == INT_MAX) {
      tail = Star(one);
    } else {
      for (int i = min; i < max; ++i) tail = Or(EPS, Cat(one, tail));
    }
    for (int i = 0; i < min; ++i) tail = Cat(one, tail);
    return Cat(tail, space_star);
  }

  const char* ParsePiece(const char* p, Id* out, bool quoted) {
    Id one = EMPTY;
    p = ParseAtom(p, &one, quoted);
    if (p == NULL) return NULL;

    int min, max;
    if (*p == '*') {
      min = 0;
      max = INT_MAX;
      ++p;
    } else if (*p == '+') {
      min = 1;
      max = INT_MAX;
      ++p;
    } else if (*p == '?') {
      min = 0;
      max = 1;
      ++p;
    } else if (*p == '{' && !IsGroupStart(p)) {
      min = strtoul(p + 1, (char**) &p, 10);
      if (*p == ',' && *(p + 1) == '}') {
        max = INT_MAX;
        ++p;
      } else if (*p == ',') {
        max = strtoul(p + 1, (char**) &p, 10);
      } else {
        max = min;
      }
      if (*p != '}' || max < min || (max > 255 && max < INT_MAX)) return NULL;
      ++p;
    } else {
      min = max = 1;
    }

    Id tail;
    if (max == INT_MAX) {
      tail = Star(one);
    } else {
      tail = EPS;
      for (int i = min; i < max; ++i) tail = Or(EPS, Cat(one, tail));
    }
    for (int i = 0; i < min; ++i) tail = Cat(one, tail);
    *out = tail;
    return p;
  }

  const char* ParseAtom(const char* p, Id* out, bool quoted) {
    if (p == NULL) return NULL;

    if (*p == '"' && !quoted) {
      p = ParseExpr(p + 1, out, true);
      if (p == NULL || *p != '"') return NULL;
      return p + 1;
    } else if (*p == '(') {
      p = ParseExpr(p + 1, out, quoted);
      if (p == NULL || *p != ')') return NULL;
      return p + 1;
    } else if (*p == '<') {
      p = ParseAnagram(p + 1, out, quoted);
      if (p == NULL || *p != '>') return NULL;
      return p + 1;
    } else if (*p == '=') {
      // A pattern-word block; inside, a '=' ends it (the caller sees it).
      if (in_block) return NULL;
      in_block = true;
      p = ParseExpr(p + 1, out, quoted);
      in_block = false;
      if (p == NULL || *p != '=') return NULL;
      return p + 1;
    } else if (*p == '{' && IsGroupStart(p)) {
      // A group: {X} or {X:pattern}, or {~X} (reversed), {`X} (misprinted).
      bool reversed = false, misprinted = false;
      for (++p; *p == '~' || *p == '`'; ++p) {
        if (*p == '~') reversed = !reversed;
        if (*p == '`') {
          if (misprinted) return NULL;
          misprinted = true;
        }
      }
      if (!(*p >= 'A' && *p <= 'Z')) return NULL;
      const int g = *p - 'A';
      if (in_group_def) {
        error = "groups can't be inside a group's {X:pattern}";
        return NULL;
      }
      if (p[1] == ':') {
        if (reversed || misprinted) {
          error = std::string("{X:pattern} defines a group; write {~X} or {`X} "
                              "for it reversed or misprinted elsewhere");
          return NULL;
        }
        if (group_expr[g] >= 0) {
          error = std::string("group ") + *p + " is defined twice";
          return NULL;
        }
        Id def = EMPTY;
        in_group_def = true;
        p = ParseExpr(p + 2, &def, quoted);
        in_group_def = false;
        if (p == NULL || *p != '}') return NULL;
        group_expr[g] = def;
        ++p;
        if (*p == '^') {  // {X:pattern}^3: at most 3 results per capture
          const char* digits = ++p;
          while (*p >= '0' && *p <= '9') ++p;
          if (p == digits || p - digits > 6 || atoi(digits) < 1) {
            error = "^ after a group is how many results can share what it "
                    "captures, a number: {X:_+}^3";
            return NULL;
          }
          group_limits.emplace_back('A' + g, atoi(digits));
        }
      } else if (p[1] == '}') {
        p += 2;
      } else {
        return NULL;
      }
      Id atom = GRef(g + (reversed ? 26 : 0) + (misprinted ? 52 : 0));
      if (!quoted) atom = Cat(space_star, Cat(atom, space_star));
      *out = atom;
      return p;
    } else if (*p == '@') {
      // A word list: one whole entry (which may have spaces of its own).
      int list;
      const char* q = ParseListName(p, &list);
      if (q == NULL) return NULL;
      Id atom = Dict(list, lists[list]->root(false));
      if (!quoted) atom = Cat(space_star, Cat(atom, space_star));
      *out = atom;
      return q;
    } else if (in_block && *p >= 'a' && *p <= 'z') {
      Id atom = Var(*p - 'a');
      if (!quoted) atom = Cat(space_star, Cat(atom, space_star));
      *out = atom;
      return p + 1;
    }

    std::vector<char> chars;
    bool negate = false;

    if (*p == '[') {
      if (*++p == '^') {
        negate = true;
        ++p;
      }
      while (*p != ']') {
        // In a pattern-word block letters are variables, which can't be
        // in a character set.
        if (in_block && *p >= 'a' && *p <= 'z') return NULL;
        if (*p == '-') {
          int first = (unsigned char) *(p - 1);
          int last = (unsigned char) *(p + 1);
          if (in_block && last >= 'a' && last <= 'z') return NULL;
          for (int c = first + 1; c <= last; ++c) {
            if ((c < 'a' || c > 'z') && (c < '0' || c > '9') && c != ' ') {
              return NULL;
            } else {
              chars.push_back(c);
            }
          }
          p += 2;
        } else {
          p = ParseCharClass(p, &chars);
          if (p == NULL) return p;
        }
      }
      ++p;
    } else {
      p = ParseCharClass(p, &chars);
      if (p == NULL) return NULL;
    }

    uint64_t bits = 0;
    bool epsilon = false;
    if (negate) {
      std::vector<char> all;
      ParseCharClass(".", &all);
      for (char c : all)
        if (std::find(chars.begin(), chars.end(), c) == chars.end())
          bits |= uint64_t(1) << SlotOf(c);
    } else {
      for (char c : chars) {
        if (c == 0) {
          epsilon = true;
        } else {
          bits |= uint64_t(1) << SlotOf(c);
        }
      }
    }

    Id atom = Set(bits);
    if (epsilon) atom = Or(EPS, atom);
    if (!quoted) atom = Cat(space_star, Cat(atom, space_star));
    *out = atom;
    return p;
  }

  const char* ParseAnagram(const char* p, Id* out, bool quoted) {
    if (p == NULL) return NULL;
    std::vector<Id> parts;
    int loose = -1;
    while (*p != '>') {
      if (p[0] == '@' && p[1] == '@') {
        p = ParseLoose(p, false, &loose);
        if (p == NULL) return NULL;
        continue;
      }
      Id part = EMPTY;
      p = ParsePiece(p, &part, quoted);
      if (p == NULL) return NULL;
      parts.push_back(part);
    }
    if (parts.size() > 0xFFFF) return NULL;
    *out = NewPerm(parts, loose, !quoted);
    return p;
  }

  // The name of a word list at p ("@name", with any ":qualifier"s, and
  // "^500" for only the best known entries): loads the list, and returns
  // where the name ends (or NULL). With best_known, a list without "^"
  // whose best known entries can be told is cut down to that many.
  const char* ParseListName(const char* p, int* list, int best_known = 0) {
    const char* q = p + 1;
    while ((*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9')) ++q;
    if (q == p + 1) return NULL;
    const std::string category(p + 1, q);
    while (*q == ':') {  // @rhymes:word, @actor:american:male...
      const char* arg = ++q;
      while ((*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9')) ++q;
      if (q == arg) return NULL;
    }
    std::string name(p + 1, q);
    if (*q == '^') {
      const char* arg = ++q;
      if (!strncmp(q, "all", 3)) {
        q += 3;  // (all of them: the name alone)
      } else {
        while (*q >= '0' && *q <= '9') ++q;
        if (q == arg || q - arg > 8 || atoi(arg) == 0) return NULL;
        name += "^" + std::string(arg, q);
      }
    } else if (best_known > 0 && HasFame(category)) {
      // (Only if it's big: @herb is Wiktionary's herbs too, "sage" among
      // them, which the best known of Wikidata's leave out.)
      const int whole = name.find(':') == std::string::npos ? LoadList(name) : -1;
      if (whole < 0 || lists[whole]->entries() > kWholeLooseEntries)
        name += "^" + std::to_string(best_known);
    }
    *list = LoadList(name);
    if (*list < 0) return NULL;
    auto swap = list_swaps.find(list_uses.size());
    list_uses.push_back(ListUse{std::string(p, q), *list, false, 0, negations % 2 == 1});
    if (swap != list_swaps.end()) *list = swap->second;
    return q;
  }

  // A list in an anagram whose letters are loose (see NewPerm): "@@name",
  // or "@@name-2" for all but two of an entry's letters. With `some`, any
  // of its letters (the list after the slash in p/letters). Sets *loose
  // (from NewLoose).
  const char* ParseLoose(const char* p, bool some, int* loose) {
    if (*loose >= 0) {
      error = "an anagram can have the letters of one list (@@) only; "
              "others can be whole entries in it (@name)";
      return NULL;
    }
    int list;
    const char* q = ParseListName(p + 1, &list, kLooseItems);
    if (q == NULL) return NULL;
    const std::string name(p, q);
    int spare = some ? -1 : 0;
    if (*q == '-' && q[1] >= '0' && q[1] <= '9') {
      const long n = strtol(q + 1, (char**) &q, 10);
      if (some || n < 1 || n > LetterTree::kMaxSize) {
        error = some ? "after a slash, any of the letters of " + name +
                       " can be left out already"
                     : "the letters to leave out of " + name +
                       " have to be 1 or more (and not too many)";
        return NULL;
      }
      spare = n;
    }
    if (*q == '*' || *q == '+' || *q == '?' || (*q == '{' && !IsGroupStart(q))) {
      error = name + " is the letters of one entry, which can't be optional "
              "or repeated (a whole entry can: (" + name.substr(1) + ")" + *q + ")";
      return NULL;
    }
    list_uses.back().loose = true;
    list_uses.back().spare = spare;
    if (lists[list]->entries() > kMaxLooseEntries) {
      error = name + " has too many entries to anagram (" +
              std::to_string(lists[list]->entries()) + "; the most is " +
              std::to_string(kMaxLooseEntries) + ")";
      if (HasFame(name.substr(2, name.find_first_of(":^-", 2) - 2)))
        error += ": use fewer of the best known, like " +
                 name.substr(0, name.find_first_of("^-")) + "^5000";
      return NULL;
    }
    const int id = NewLoose(list, spare);
    if (spare > 0 && LooseStart(id) < 0) {
      error = "no entry of " + name + " has " + std::to_string(spare) +
              " letters to leave out";
      return NULL;
    }
    *loose = id;
    return q;
  }

  static const char* ParseCharClass(const char* p, std::vector<char>* out) {
    if (p == NULL) return NULL;
    if ((*p >= 'a' && *p <= 'z') || (*p >= '0' && *p <= '9') || *p == ' ') {
      out->push_back(*p);
    } else if (*p == '-') {
      out->push_back(0);
      out->push_back(' ');
    } else if (*p == '.') {
      for (int ch = '0'; ch <= '9'; ++ch) out->push_back(ch);
      for (int ch = 'a'; ch <= 'z'; ++ch) out->push_back(ch);
      out->push_back(' ');
    } else if (*p == '_') {
      for (int ch = '0'; ch <= '9'; ++ch) out->push_back(ch);
      for (int ch = 'a'; ch <= 'z'; ++ch) out->push_back(ch);
    } else if (*p == '#') {
      for (int ch = '0'; ch <= '9'; ++ch) out->push_back(ch);
    } else if (*p == 'A') {
      for (int ch = 'a'; ch <= 'z'; ++ch) out->push_back(ch);
    } else if (*p == 'C') {
      for (int ch = 'a'; ch <= 'z'; ++ch)
        if (!strchr("aeiou", ch)) out->push_back(ch);
    } else if (*p == 'V') {
      for (int ch = 'a'; ch <= 'z'; ++ch)
        if (strchr("aeiou", ch)) out->push_back(ch);
    } else {
      return NULL;
    }
    return p + 1;
  }
};

LazyExprFilter::LazyExprFilter()
    : engine(new LazyExprEngine), start_state(EMPTY), pattern(EMPTY) {}

LazyExprFilter::~LazyExprFilter() {}

void LazyExprFilter::SetListDirectory(std::string const& dir) {
  engine->list_dir = dir;
}

std::string const& LazyExprFilter::Error() const { return engine->error; }

const char* LazyExprFilter::Parse(const char* expr, bool trailing_space) {
  pattern = EMPTY;
  engine->error.clear();
  engine->list_uses.clear();
  engine->negations = 0;
  engine->group_expr.assign(engine->group_expr.size(), -1);
  engine->group_limits.clear();
  const char* p = engine->ParseExpr(expr, &pattern, false);
  this->trailing_space = trailing_space;
  if (p != NULL && *p == '\0' && engine->nodes[pattern].has_group) {
    if (engine->nodes[pattern].has_var) {
      engine->error = "groups ({X}) and pattern words (=...=) can't be mixed";
      return NULL;
    }
    if (!engine->CheckGroups(pattern)) return NULL;
  }
  SetReversed(false);
  return p;
}

std::vector<LazyExprFilter::Parts> LazyExprFilter::Explain(
    const char* expr, std::string const& text, size_t most) {
  std::vector<Parts> found;
  auto matches = [&]() {
    const char* p = Parse(expr, true);
    if (p == NULL || *p != '\0') return false;
    State state = start();
    for (char c : text)
      if (!has_transition(state, c, &state)) return false;
    return has_transition(state, ' ', &state) && is_accepting(state);
  };
  engine->list_swaps.clear();
  if (!matches() || engine->list_uses.empty()) return found;

  // The entries each list could have given, then every way to choose one
  // each that still matches (trying a list at a time, the others as they
  // were, so most wrong entries are dropped before they multiply).
  const std::vector<LazyExprEngine::ListUse> uses = engine->list_uses;
  std::string letters;
  for (char c : text) if (c != ' ') letters += c;
  std::vector<std::vector<std::string>> entries(uses.size());
  for (size_t i = 0; i < uses.size(); ++i)
    if (!uses[i].negated) engine->FindEntries(uses[i], letters, &entries[i]);

  long tries = 0;
  std::vector<size_t> chosen(uses.size(), 0);
  std::vector<std::pair<int, Parts>> ranked;
  size_t at = 0;
  std::vector<size_t> next(uses.size() + 1, 0);
  while (tries < 4000 && ranked.size() < 200) {
    if (at == uses.size()) {
      Parts parts;
      int shortest = INT_MAX;
      for (size_t i = 0; i < uses.size(); ++i) {
        if (entries[i].empty()) continue;  // (a list that isn't explained)
        std::string const& entry = entries[i][chosen[i]];
        parts.emplace_back((uses[i].loose ? "@" : "") + uses[i].name, entry);
        shortest = std::min<int>(shortest, entry.size());
      }
      if (!parts.empty()) ranked.emplace_back(-shortest, parts);
      if (at == 0) break;
      --at;
      continue;
    }
    if (entries[at].empty() && next[at] == 0) {  // nothing to choose
      next[at] = 1;
      engine->list_swaps.erase(at);
      ++at;
      next[at] = 0;
      continue;
    }
    bool went = false;
    while (!entries[at].empty() && next[at] < entries[at].size() && tries < 4000) {
      chosen[at] = next[at]++;
      engine->list_swaps[at] = engine->EntryList(entries[at][chosen[at]]);
      ++tries;
      if (matches()) {
        went = true;
        break;
      }
    }
    if (went) {
      ++at;
      next[at] = 0;
    } else {
      engine->list_swaps.erase(at);
      if (at == 0) break;
      --at;
    }
  }
  engine->list_swaps.clear();

  std::stable_sort(ranked.begin(), ranked.end(),
                   [](std::pair<int, Parts> const& x,
                      std::pair<int, Parts> const& y) { return x.first < y.first; });
  for (size_t i = 0; i < ranked.size() && found.size() < most; ++i)
    found.push_back(ranked[i].second);
  return found;
}

std::vector<std::pair<char, int>> LazyExprFilter::GroupLimits() const {
  return engine->group_limits;
}

std::string LazyExprFilter::Capture(const char* expr, std::string const& text,
                                    char group) {
  // The group's definition, "{X:pattern}", and whether it's inside quotes.
  const std::string e(expr);
  const std::string open = std::string("{") + group + ":";
  const size_t def = e.find(open);
  if (def == std::string::npos) return "";
  size_t close = def;
  for (int depth = 0; close < e.size(); ++close) {
    if (e[close] == '{') ++depth;
    if (e[close] == '}' && --depth == 0) break;
  }
  if (close >= e.size()) return "";
  const std::string inner = e.substr(def + 3, close - def - 3);
  const bool quoted = std::count(e.begin(), e.begin() + def, '"') % 2 == 1;

  // Stretches the group's pattern matches by itself (checked with a filter
  // of their own, parsed once), then whether the whole expression matches
  // with the group pinned to one: "{X:(pattern)&text}".
  if (capture_piece == nullptr || capture_for != e + group) {
    // (Loads the pattern's lists into this filter's engine once, for the
    // checks below to share.)
    Parse(expr, true);
    capture_piece.reset(new LazyExprFilter);
    capture_piece->SetListDirectory(engine->list_dir);
    capture_piece->engine->ShareLists(*engine);
    capture_whole.reset();
    const std::string piece = quoted ? "\"" + inner + "\"" : inner;
    const char* p = capture_piece->Parse(piece.c_str(), false);
    if (p == NULL || *p != '\0') capture_piece.reset();
    capture_for = e + group;
  }
  if (capture_piece == nullptr) return "";
  auto piece_matches = [&](size_t from, size_t to) {
    State state = capture_piece->start();
    for (size_t i = from; i < to; ++i)
      if (!capture_piece->has_transition(state, text[i], &state)) return false;
    return capture_piece->is_accepting(state);
  };
  // A group used once (the usual way to limit by it) is pinned as a plain
  // "((pattern)&text)", checked with one filter whose work carries over
  // from check to check. If it's used again ({X}, {~X}...), it stays a
  // group, with a filter of its own each time: transitions are cached by
  // term, and a group's term is the same whatever it was pinned to.
  size_t after = close + 1;
  if (after < e.size() && e[after] == '^')
    for (++after; after < e.size() && e[after] >= '0' && e[after] <= '9'; ++after) {}
  bool used_again = false;
  for (size_t at = 0; (at = e.find('{', at)) != std::string::npos; ++at) {
    size_t i = at + 1;
    while (i < e.size() && (e[i] == '~' || e[i] == '`')) ++i;
    if (i + 1 < e.size() && e[i] == group && e[i + 1] == '}') used_again = true;
  }
  if (!used_again && capture_whole == nullptr) {
    capture_whole.reset(new LazyExprFilter);
    capture_whole->SetListDirectory(engine->list_dir);
    capture_whole->engine->ShareLists(*engine);
  }
  auto whole_matches = [&](std::string const& pinned) {
    std::unique_ptr<LazyExprFilter> own;
    LazyExprFilter* check = capture_whole.get();
    std::string x;
    if (used_again) {
      x = e.substr(0, def) + open + "(" + inner + ")&" + pinned + e.substr(close);
      own.reset(new LazyExprFilter);
      own->SetListDirectory(engine->list_dir);
      own->engine->ShareLists(*engine);
      check = own.get();
    } else {
      x = e.substr(0, def) + "((" + inner + ")&" + pinned + ")" + e.substr(after);
    }
    const char* p = check->Parse(x.c_str(), true);
    if (p == NULL || *p != '\0') return false;
    State state = check->start();
    for (char c : text)
      if (!check->has_transition(state, c, &state)) return false;
    return check->has_transition(state, ' ', &state) && check->is_accepting(state);
  };
  for (size_t from = 0; from < text.size(); ++from) {
    if (text[from] == ' ') continue;
    for (size_t to = text.size(); to > from; --to) {
      if (text[to - 1] == ' ' || !piece_matches(from, to)) continue;
      const std::string s = text.substr(from, to - from);
      if (whole_matches(s)) return s;
    }
  }
  return "";
}

void LazyExprFilter::SetReversed(bool reverse) {
  Id root = reverse ? engine->Reverse(pattern) : pattern;
  if (trailing_space) root = engine->Cat(root, engine->space);
  start_state = root;
}

bool LazyExprFilter::PreferReversed() const {
  // Compare how much the pattern branches in its first few characters,
  // going forward vs backward. Only switch when it's clearly better.
  const int kDepth = 3;
  std::unordered_map<int64_t, double> memo;
  Id forward = pattern, backward = engine->Reverse(pattern);
  if (trailing_space) {
    forward = engine->Cat(forward, engine->space);
    backward = engine->Cat(backward, engine->space);
  }
  double f = engine->Branching(forward, kDepth, &memo);
  double b = engine->Branching(backward, kDepth, &memo);
  if (getenv("NUTRIMATIC_DEBUG") != NULL)
    fprintf(stderr, "branching: forward %g, reversed %g\n", f, b);
  return b * 4 < f;
}

int LazyExprFilter::MinLetters() const {
  std::unordered_map<Id, int> memo;
  return engine->MinLetters(start_state, &memo);
}

bool LazyExprFilter::is_accepting(State state) const {
  return engine->nodes[state].nullable;
}

bool LazyExprFilter::has_transition(State from, char ch, State* to) const {
  int slot = SlotOf((unsigned char) ch);
  if (slot < 0) return false;
  if (!((engine->nodes[from].first >> slot) & 1)) return false;
  Id next = engine->Next(from, slot);
  if (next == EMPTY || !engine->Live(next)) return false;
  *to = next;
  return true;
}

int LazyExprFilter::quick_transition(State from, char ch) const {
  int slot = SlotOf((unsigned char) ch);
  if (slot < 0) return 0;
  Node const& n = engine->nodes[from];
  if (!((n.first >> slot) & 1)) return 0;
  if (n.trans < 0) return -1;
  Id next = engine->trans.at(n.trans, LazyExprEngine::TransIndex(n, slot));
  if (next == UNKNOWN) return -1;
  if (next == EMPTY) return 0;
  signed char live = engine->nodes[next].live;
  return live == 0 ? -1 : live > 0 ? 1 : 0;
}

IndexReader::CharSet LazyExprFilter::next_chars(State from) const {
  // (Slots are a-z, 0-9 and space, in that order.)
  const uint64_t first = engine->nodes[from].first;
  IndexReader::CharSet out;
  out.bits[0] = (((first >> 26) & 0x3FF) << '0') | (((first >> 36) & 1) << ' ');
  out.bits[1] = (first & LETTERS) << ('a' - 64);
  return out;
}

long long LazyExprFilter::LivenessGiveups() const {
  return engine->live_giveups + (engine->live_work >= LIVE_TOTAL_BUDGET ||
                                 engine->live_nodes >= LIVE_TOTAL_NODES);
}

void LazyExprFilter::PrintStats(FILE* fp) const {
  fprintf(fp, "lazy expr: %zu terms, %zu derivatives, "
              "%lld liveness checks (%lld gave up, %lld work), "
              "%lld deletions cut short\n",
          engine->nodes.size(), (size_t) engine->trans.size(),
          (long long) engine->live_checks, (long long) engine->live_giveups,
          (long long) engine->live_work, (long long) engine->skip_giveups);
}
