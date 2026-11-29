#include "index.h"
#include "search.h"
#include "expr-lazy.h"
#include "word-list.h"

#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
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
};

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

// Transition table storage: rows of NSLOTS entries, allocated in chunks so
// growing it never copies existing rows.
class TransTable {
 public:
  int64_t AddRow() {
    if (used % ROWS_PER_CHUNK == 0)
      chunks.emplace_back(new int[ROWS_PER_CHUNK * NSLOTS]);
    int* row = chunks.back().get() + (used % ROWS_PER_CHUNK) * NSLOTS;
    std::fill(row, row + NSLOTS, UNKNOWN);
    return used++;
  }
  int& at(int64_t row, int slot) {
    return chunks[row / ROWS_PER_CHUNK][(row % ROWS_PER_CHUNK) * NSLOTS + slot];
  }
  int64_t size() const { return used * NSLOTS; }

 private:
  static const int64_t ROWS_PER_CHUNK = 4096;
  std::vector<std::unique_ptr<int[]>> chunks;
  int64_t used = 0;
};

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
  LazyExprEngine() {
    Node n = {};
    n.kind = K_EMPTY;
    Intern(n);
    n.kind = K_EPS;
    Intern(n);
    space = Set(uint64_t(1) << SlotOf(' '));
    space_star = Star(space);
    all_star = Star(Set(ALL_SLOTS));
  }

  std::vector<Node> nodes;
  TransTable trans;
  NodeSet interned;
  uint32_t generation = 0;
  int64_t live_work = 0;
  size_t live_nodes = 0;  // terms created by liveness checks
  int64_t live_checks = 0, live_giveups = 0;
  Id space, space_star, all_star;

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
        break;
    }

    // The constructors below never let K_EMPTY appear inside another term,
    // and every operator except K_AND matches something if all its operands
    // do. So any term without K_AND (other than K_EMPTY) can still match.
    n.has_and = (n.kind == K_AND);
    n.vars = (n.kind == K_VAR) ? uint32_t(1) << n.a : 0;
    if (n.kind == K_CAT || n.kind == K_STAR || n.kind == K_EXCL ||
        n.kind == K_NOT || n.kind == K_HAM) {
      n.has_and = nodes[n.a].has_and || (n.b >= 0 && nodes[n.b].has_and);
      n.vars = nodes[n.a].vars | (n.b >= 0 ? nodes[n.b].vars : 0);
      // (Like K_AND, these can match nothing even when a matches something.)
      if (n.kind == K_NOT || n.kind == K_HAM) n.has_and = true;
    } else if (n.kind == K_PERM) {
      for (size_t i = 0; i < perm_parts[n.a].size(); ++i) {
        if (PermCount(n, i) > 0) {
          n.has_and = n.has_and || nodes[perm_parts[n.a][i]].has_and;
          n.vars |= nodes[perm_parts[n.a][i]].vars;
        }
      }
    } else if (n.kind != K_VAR) {
      for (Id k : n.kids) {
        n.has_and = n.has_and || nodes[k].has_and;
        n.vars |= nodes[k].vars;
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
        break;
    }

    // (Variables can run out of letters, so terms with them get checked.)
    n.live = (n.kind == K_EMPTY) ? -1
           : (n.nullable || !(n.has_and || n.has_var)) ? 1 : 0;
    n.trans = -1;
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
    n.kids = flat;
    return Intern(n);
  }

  Id Or(Id a, Id b) { return Or(std::vector<Id>{a, b}); }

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

  // Word lists ("@name"), loaded from list_dir as patterns use them.
  std::string list_dir = ".";
  std::vector<std::unique_ptr<WordList>> lists;
  std::unordered_map<std::string, int> list_ids;
  std::string error;  // why parsing failed, if it wasn't a syntax error

  int LoadList(std::string const& name) {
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
    n.kids = flat;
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

  // A new anagram of the given parts (any order, possibly repeated).
  Id NewPerm(std::vector<Id> parts) {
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
    perm_parts.push_back(unique);
    return Perm(perm_parts.size() - 1, counts);
  }

  Id Perm(int def, std::vector<int> const& counts) {
    int total = 0, last = -1;
    for (size_t i = 0; i < counts.size(); ++i) {
      assert(counts[i] >= 0 && counts[i] <= 0xFFFF);
      total += counts[i];
      if (counts[i] > 0) last = i;
    }
    if (total == 0) return EPS;
    if (total == 1) return perm_parts[def][last];

    Node n = {};
    n.kind = K_PERM;
    n.a = def;
    n.b = -1;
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
          perm_parts.push_back(rparts);
          new_def = perm_parts.size() - 1;
          reversed_perm[def] = new_def;
        }
        std::vector<int> counts;
        for (size_t i = 0; i < perm_parts[def].size(); ++i)
          counts.push_back(PermCount(nodes[n], i));
        out = Perm(new_def, counts);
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
      case K_DICT: out = WordList::terminal(node.set) ? 0 : 1; break;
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
    if (nodes[n].trans < 0) nodes[n].trans = trans.AddRow();
    Id memo = trans.at(nodes[n].trans, slot);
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
    trans.at(nodes[n].trans, slot) = out;
    return out;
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
        bool all_same = true;
        for (size_t i = 0; i < num; ++i) {
          counts.push_back(PermCount(nodes[n], i));
          if (counts.back() == 0) continue;
          Id part = perm_parts[a][i];
          dparts[i] = DerivePairs(part, slot);
          if (!(dparts[i].size() == 1 && dparts[i][0].vars == 0 &&
                dparts[i][0].term == part))
            all_same = false;
        }
        if (all_same) {  // as in Derive
          out.push_back({0, n});
          break;
        }
        for (size_t i = 0; i < num; ++i) {
          if (dparts[i].empty()) continue;
          --counts[i];
          Id rest = Perm(a, counts);
          ++counts[i];
          for (Pair const& p : dparts[i])
            out.push_back({p.vars, Cat(p.term, rest)});
        }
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
          perm_parts.push_back(bparts);
          def = perm_parts.size() - 1;
          bound_perm[key] = def;
        }
        std::vector<int> counts;
        out = EPS;
        for (size_t i = 0; i < perm_parts[def].size(); ++i) {
          counts.push_back(PermCount(nodes[t], i));
          if (counts.back() > 0 && perm_parts[def][i] == EMPTY) out = EMPTY;
        }
        if (out != EMPTY) out = Perm(def, counts);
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
    if (nodes[n].trans < 0) nodes[n].trans = trans.AddRow();
    Id memo = trans.at(nodes[n].trans, slot);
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

      case K_DICT:
        if ((nodes[n].set >> slot) & 1)
          out = Dict(nodes[n].a, lists[nodes[n].a]->child(nodes[n].b, slot));
        break;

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
        const int def = nodes[n].a;
        const size_t num = perm_parts[def].size();
        std::vector<int> counts;
        std::vector<Id> dparts;
        bool all_same = true;
        for (size_t i = 0; i < num; ++i) {
          counts.push_back(PermCount(nodes[n], i));
          Id part = perm_parts[def][i];
          dparts.push_back(counts.back() > 0 ? Derive(part, slot) : EMPTY);
          if (counts.back() > 0 && dparts.back() != part) all_same = false;
        }

        // If c leaves every part unchanged (like a space in unquoted
        // parts, which allow spaces anywhere) it leaves the anagram unchanged.
        if (all_same) {
          out = n;
          break;
        }

        std::vector<Id> terms;
        for (size_t i = 0; i < num; ++i) {
          if (dparts[i] == EMPTY) continue;
          --counts[i];
          terms.push_back(Cat(dparts[i], Perm(def, counts)));
          ++counts[i];
        }
        out = Or(terms);
        break;
      }
    }

    trans.at(nodes[n].trans, slot) = out;
    return out;
  }

  //
  // Liveness: can this state still reach a match? Memoized depth-first
  // search over derivatives, with a work budget.
  //

  bool Live(Id start) {
    signed char known = nodes[start].live;
    if (known != 0) return known > 0;
    if (live_work >= LIVE_TOTAL_BUDGET || live_nodes >= LIVE_TOTAL_NODES)
      return true;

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
      Id next = Next(top.node, top.slot++);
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

    std::vector<Id> pieces;
    ParsePieces(&p, &pieces, quoted);
    *out = EPS;
    for (size_t i = pieces.size(); i > 0; --i) *out = Cat(pieces[i - 1], *out);

    if (*p == '/') {
      // (The letters to use ignore spaces, as if unquoted, since the
      // pattern before the slash says where the spaces go.)
      ++p;
      std::vector<Id> parts;
      ParsePieces(&p, &parts, quoted && pieces.empty());
      if (parts.empty() || parts.size() > 0xFFFF) return NULL;
      if (pieces.empty()) {
        *out = NewPerm(parts);
      } else {
        for (Id& part : parts) part = Or(EPS, part);
        *out = And(*out, Cat(space_star, NewPerm(parts)));
      }
    }

    for (size_t i = prefixes.size(); i > 0; --i) {
      Prefix const& pre = prefixes[i - 1];
      if (pre.op != '~' && pre.op != ':' && nodes[*out].has_var)
        return NULL;  // can't negate or misprint pattern words
      switch (pre.op) {
        case '!': *out = Not(*out); break;
        case '~': *out = Reverse(*out); break;
        case '`': *out = And(Ham(*out), Not(*out)); break;
        case '?': *out = Or(*out, Ham(*out)); break;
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
    } else if (*p == '{') {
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
    } else if (*p == '@') {
      // A word list: one whole entry (which may have spaces of its own).
      const char* q = p + 1;
      while ((*q >= 'a' && *q <= 'z') || (*q >= '0' && *q <= '9')) ++q;
      if (q == p + 1) return NULL;
      const int list = LoadList(std::string(p + 1, q));
      if (list < 0) return NULL;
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
    while (*p != '>') {
      Id part = EMPTY;
      p = ParsePiece(p, &part, quoted);
      if (p == NULL) return NULL;
      parts.push_back(part);
    }
    if (parts.size() > 0xFFFF) return NULL;
    *out = NewPerm(parts);
    return p;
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
  const char* p = engine->ParseExpr(expr, &pattern, false);
  this->trailing_space = trailing_space;
  SetReversed(false);
  return p;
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
  Id next = engine->trans.at(n.trans, slot);
  if (next == UNKNOWN) return -1;
  if (next == EMPTY) return 0;
  signed char live = engine->nodes[next].live;
  return live == 0 ? -1 : live > 0 ? 1 : 0;
}

long long LazyExprFilter::LivenessGiveups() const {
  return engine->live_giveups + (engine->live_work >= LIVE_TOTAL_BUDGET ||
                                 engine->live_nodes >= LIVE_TOTAL_NODES);
}

void LazyExprFilter::PrintStats(FILE* fp) const {
  fprintf(fp, "lazy expr: %zu terms, %zu derivatives, "
              "%lld liveness checks (%lld gave up, %lld work)\n",
          engine->nodes.size(), (size_t) engine->trans.size(),
          (long long) engine->live_checks, (long long) engine->live_giveups,
          (long long) engine->live_work);
}
