// Differential tester: checks that the lazy expression engine (expr-lazy.cpp)
// accepts exactly the same strings as the original OpenFST-based engine
// (expr-*.cpp) on randomly generated expressions, and that anagrams of
// literal chunks match a brute-force reference.
//
// usage: fuzz-expr [iterations] [seed]

#include "index.h"
#include "search.h"
#include "expr.h"
#include "expr-lazy.h"
#include "word-list.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <functional>
#include <memory>
#include <random>
#include <string>
#include <vector>

static std::mt19937 rng;

static int Rand(int n) { return std::uniform_int_distribution<int>(0, n - 1)(rng); }

// Random expressions over a small alphabet, so short strings exercise them.
static std::string GenExpr(int depth, bool quoted, bool fancy_anagrams);

static std::string GenAtom(int depth, bool quoted, bool fancy_anagrams) {
  static const char* classes[] = {
      "a", "b", "c", "a", "b", " ", "_", ".", "-", "[ab]", "[^a]", "[a-c]",
      "A", "C", "V", "#",
  };
  int choice = depth <= 0 ? 0 : Rand(10);
  if (choice < 5) return classes[Rand(sizeof(classes) / sizeof(*classes))];
  if (choice < 7) return "(" + GenExpr(depth - 1, quoted, fancy_anagrams) + ")";
  if (choice < 8 && !quoted)
    return "\"" + GenExpr(depth - 1, true, fancy_anagrams) + "\"";

  std::string out = "<";
  int parts = 1 + Rand(4);
  for (int i = 0; i < parts; ++i) {
    if (fancy_anagrams && Rand(3) == 0) {
      out += "(" + GenExpr(depth - 2, quoted, fancy_anagrams) + ")";
    } else {
      out += "abc"[Rand(3)];
    }
  }
  return out + ">";
}

static std::string GenPiece(int depth, bool quoted, bool fancy) {
  static const char* ops[] = {"", "", "", "*", "+", "?", "{2}", "{1,2}", "{0,}"};
  std::string atom = GenAtom(depth, quoted, fancy);
  return atom + ops[Rand(sizeof(ops) / sizeof(*ops))];
}

static std::string GenExpr(int depth, bool quoted, bool fancy) {
  std::string out;
  int n = 1 + Rand(3);
  for (int i = 0; i < n; ++i) out += GenPiece(depth, quoted, fancy);
  if (depth > 0 && Rand(4) == 0) out += "|" + GenExpr(depth - 1, quoted, fancy);
  if (depth > 0 && Rand(4) == 0) out += "&" + GenExpr(depth - 1, quoted, fancy);
  return out;
}

template <class Filter>
static bool Accepts(Filter const& f, SearchFilter::State start,
                    std::string const& s) {
  SearchFilter::State state = start;
  for (char c : s)
    if (!f.has_transition(state, c, &state)) return false;
  return f.is_accepting(state);
}

// Does the filter consider this prefix completable? (Checks that the lazy
// engine prunes dead ends exactly like the minimized DFA.)
template <class Filter>
static bool Viable(Filter const& f, SearchFilter::State start,
                   std::string const& s) {
  SearchFilter::State state = start;
  for (char c : s)
    if (!f.has_transition(state, c, &state)) return false;
  return true;
}

static void AllStrings(std::string const& alphabet, size_t max_len,
                       std::vector<std::string>* out) {
  out->push_back("");
  for (size_t i = 0; i < out->size(); ++i) {
    if ((*out)[i].size() >= max_len) continue;
    for (char c : alphabet) out->push_back((*out)[i] + c);
  }
}

static int CompareWithLegacy(std::string const& expr,
                             std::vector<std::string> const& strings) {
  fst::StdVectorFst parsed;
  const char* p = ParseExpr(expr.c_str(), &parsed, false);
  LazyExprFilter lazy;
  const char* q = lazy.Parse(expr.c_str(), false);
  bool ok_old = (p != NULL && *p == '\0'), ok_new = (q != NULL && *q == '\0');
  if (ok_old != ok_new) {
    printf("PARSE MISMATCH [%s]: old %d new %d\n", expr.c_str(), ok_old, ok_new);
    return 1;
  }
  if (!ok_old) return 0;

  ExprFilter legacy(parsed);
  for (std::string const& s : strings) {
    bool a = Accepts(legacy, legacy.start(), s);
    bool b = Accepts(lazy, lazy.start(), s);
    bool va = Viable(legacy, legacy.start(), s);
    bool vb = Viable(lazy, lazy.start(), s);
    // A liveness check that ran out of budget keeps a dead end (by design:
    // weaker pruning instead of hanging).
    if (!va && vb && lazy.LivenessGiveups() > 0) vb = false;
    if (a != b || va != vb) {
      printf("MISMATCH [%s] on \"%s\": old accept=%d viable=%d, "
             "new accept=%d viable=%d\n",
             expr.c_str(), s.c_str(), a, va, b, vb);
      return 1;
    }
  }
  return 0;
}

// The reversed pattern (for searching a reversed index) must match exactly
// the reversed strings.
static int CheckReverse(std::string const& expr,
                        std::vector<std::string> const& strings) {
  LazyExprFilter forward, backward;
  const char* p = forward.Parse(expr.c_str(), false);
  if (p == NULL || *p != '\0') return 0;
  backward.Parse(expr.c_str(), false);
  backward.SetReversed(true);
  for (std::string const& s : strings) {
    std::string r(s.rbegin(), s.rend());
    bool a = Accepts(forward, forward.start(), s);
    bool b = Accepts(backward, backward.start(), r);
    if (a != b) {
      printf("REVERSE MISMATCH [%s] on \"%s\": forward %d, reversed %d\n",
             expr.c_str(), s.c_str(), a, b);
      return 1;
    }
  }
  return 0;
}

// Brute force: is s a concatenation of all the parts, in some order?
static bool IsAnagram(std::string const& s, std::vector<std::string> parts) {
  if (parts.empty()) return s.empty();
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0 && parts[i] == parts[i - 1]) continue;
    if (s.compare(0, parts[i].size(), parts[i]) != 0) continue;
    std::vector<std::string> rest = parts;
    rest.erase(rest.begin() + i);
    if (IsAnagram(s.substr(parts[i].size()), rest)) return true;
  }
  return false;
}

static int CheckAnagram(std::vector<std::string> const& strings) {
  std::vector<std::string> parts;
  int n = 1 + Rand(4);
  std::string expr = "\"<";
  for (int i = 0; i < n; ++i) {
    std::string part;
    int len = 1 + Rand(3);
    for (int j = 0; j < len; ++j) part += "ab"[Rand(2)];
    parts.push_back(part);
    expr += "(" + part + ")";
  }
  expr += ">\"";
  std::sort(parts.begin(), parts.end());

  LazyExprFilter lazy;
  const char* q = lazy.Parse(expr.c_str(), false);
  if (q == NULL || *q != '\0') {
    printf("PARSE FAIL [%s]\n", expr.c_str());
    return 1;
  }

  fst::StdVectorFst parsed;
  ParseExpr(expr.c_str(), &parsed, false);
  ExprFilter legacy(parsed);

  static int legacy_wrong = 0;
  for (std::string const& s : strings) {
    bool want = IsAnagram(s, parts);
    bool got = Accepts(lazy, lazy.start(), s);
    if (want != got) {
      printf("ANAGRAM WRONG [%s] on \"%s\": want %d got %d\n",
             expr.c_str(), s.c_str(), want, got);
      return 1;
    }
    bool old = Accepts(legacy, legacy.start(), s);
    if (old != want && legacy_wrong++ < 5) {
      printf("(legacy engine wrong on [%s] \"%s\": says %d)\n",
             expr.c_str(), s.c_str(), old);
    }
  }
  return 0;
}

// Pattern-word blocks: random expressions with =...= blocks whose letters
// are variables, checked against brute force over every assignment of
// distinct letters to the variables (substituted into the expression text,
// which leaves an expression without variables).
static std::string GenBlockExpr(int depth, bool quoted);

static std::string GenBlockAtom(int depth, bool quoted) {
  static const char* atoms[] = {"a", "b", "c", "d", "a", "b", "_", " ", "A", "-"};
  int choice = depth <= 0 ? 0 : Rand(8);
  if (choice < 6) return atoms[Rand(sizeof(atoms) / sizeof(*atoms))];
  if (choice < 7) return "(" + GenBlockExpr(depth - 1, quoted) + ")";
  std::string out = "<";
  int parts = 1 + Rand(3);
  for (int i = 0; i < parts; ++i) out += "abc"[Rand(3)];
  return out + ">";
}

static std::string GenBlockExpr(int depth, bool quoted) {
  static const char* ops[] = {"", "", "", "", "*", "?", "{2}"};
  std::string out;
  int n = 1 + Rand(4);
  for (int i = 0; i < n; ++i)
    out += GenBlockAtom(depth, quoted) + ops[Rand(sizeof(ops) / sizeof(*ops))];
  if (depth > 0 && Rand(5) == 0) out += "|" + GenBlockExpr(depth - 1, quoted);
  if (depth > 0 && Rand(5) == 0) out += "&" + GenBlockExpr(depth - 1, quoted);
  return out;
}

static std::string GenVarExpr() {
  bool quoted = Rand(2);
  std::string out;
  if (Rand(3) == 0) out += GenAtom(1, quoted, false);
  out += "=" + GenBlockExpr(2, quoted) + "=";
  if (Rand(3) == 0) out += GenAtom(1, quoted, false);
  if (Rand(3) == 0) out += "=" + GenBlockExpr(1, quoted) + "=";
  if (quoted) out = "\"" + out + "\"";
  if (Rand(3) == 0) out += "&" + GenExpr(2, false, false);
  if (Rand(5) == 0) out = "<(" + out + ")a>";
  return out;
}

// The expression with each block's letters replaced by assign[letter]
// (and the block, which groups like parentheses, in parentheses).
static std::string Substitute(std::string const& expr, std::string const& assign) {
  std::string out;
  bool in_block = false;
  for (char c : expr) {
    if (c == '=') {
      in_block = !in_block;
      out += in_block ? '(' : ')';
    } else if (in_block && c >= 'a' && c <= 'z') {
      out += assign[c - 'a'];
    } else {
      out += c;
    }
  }
  return out;
}

static int CheckVars(std::vector<std::string> const& strings) {
  std::string expr = GenVarExpr();
  LazyExprFilter lazy;
  const char* q = lazy.Parse(expr.c_str(), false);
  if (q == NULL || *q != '\0') {
    printf("PARSE FAIL [%s]\n", expr.c_str());
    return 1;
  }

  // Variables used, and every injective assignment to letters. The test
  // strings only use a, b and c; variables a match doesn't use can take one
  // of the extra letters. Expressions only tell other letters apart by
  // whether they're vowels (V, C), so as many extra vowels and extra
  // consonants as variables are enough. (With one extra vowel, =abc=&V+
  // looked like a dead end: it needs three different vowels.)
  std::string vars;
  bool in_block = false;
  for (char c : expr) {
    if (c == '=') in_block = !in_block;
    if (in_block && c >= 'a' && c <= 'z' && vars.find(c) == std::string::npos)
      vars += c;
  }
  const int n = vars.size();
  const int extra = std::min(n, 4);  // of each kind
  std::string letters = "abc" + std::string("eiou").substr(0, extra) +
                        std::string("dfgh").substr(0, extra);
  // Each substituted expression is built, run on every string and dropped
  // (there are thousands, and each has its own engine).
  std::vector<char> want(strings.size(), 0), want_viable(strings.size(), 0);
  std::vector<int> pick(n, 0);
  for (;;) {
    std::string assign(26, '?');
    bool use = true;
    int vowels = 0, consonants = 0;
    for (int i = 0; i < n && use; ++i) {
      for (int j = 0; j < i; ++j) use = use && pick[i] != pick[j];
      // Extras of one kind are interchangeable, so take them in order.
      if (pick[i] >= 3 && pick[i] < 3 + extra)
        use = use && pick[i] == 3 + vowels++;
      else if (pick[i] >= 3 + extra)
        use = use && pick[i] == 3 + extra + consonants++;
      assign[vars[i] - 'a'] = letters[pick[i]];
    }
    if (use) {
      std::string sub = Substitute(expr, assign);
      LazyExprFilter ref;
      const char* r = ref.Parse(sub.c_str(), false);
      if (r == NULL || *r != '\0') {
        printf("SUBSTITUTED PARSE FAIL [%s] -> [%s]\n", expr.c_str(), sub.c_str());
        return 1;
      }
      for (size_t k = 0; k < strings.size(); ++k) {
        if (want[k]) continue;
        if (Accepts(ref, ref.start(), strings[k]))
          want[k] = want_viable[k] = 1;
        else if (!want_viable[k] && Viable(ref, ref.start(), strings[k]))
          want_viable[k] = 1;
      }
    }
    size_t i = 0;
    while (i < pick.size() && ++pick[i] == (int) letters.size()) pick[i++] = 0;
    if (i == pick.size()) break;
  }

  for (size_t k = 0; k < strings.size(); ++k) {
    std::string const& s = strings[k];
    const bool want_accept = want[k], want_live = want_viable[k];
    bool got = Accepts(lazy, lazy.start(), s);
    bool got_viable = Viable(lazy, lazy.start(), s);
    // Variables multiply the states liveness checks explore, so they can
    // run out of budget and keep a dead end (only weakening pruning).
    if (!want_live && got_viable && lazy.LivenessGiveups() > 0) continue;
    if (want_accept != got || want_live != got_viable) {
      printf("VARIABLES WRONG [%s] on \"%s\": want accept=%d viable=%d, "
             "got accept=%d viable=%d\n", expr.c_str(), s.c_str(), want_accept,
             want_live, got, got_viable);
      return 1;
    }
  }
  return CheckReverse(expr, strings);
}

// The Qat-style operators, against brute force built on the plain pattern:
// !p, ~p, `p, ?`p, length prefixes and p/letters must accept exactly what
// their definitions say, and must never prune a prefix that a string here
// extends into a match.
static int Letters(std::string const& s) {
  return std::count_if(s.begin(), s.end(), [](char c) { return c != ' '; });
}

static int CheckOperators(std::vector<std::string> const& strings) {
  const std::string inner = GenExpr(2, false, true);
  // (Misprints follow every one-letter variation of a match, which is
  // exponential for anagrams of wildcards, so they get simpler patterns.)
  const std::string simple = GenExpr(1, false, false);
  LazyExprFilter plain, plain_simple;
  const char* p = plain.Parse(inner.c_str(), false);
  if (p == NULL || *p != '\0') return 0;
  p = plain_simple.Parse(simple.c_str(), false);
  if (p == NULL || *p != '\0') return 0;
  auto in_plain = [&](std::string const& s) {
    return Accepts(plain, plain.start(), s);
  };
  auto in_simple = [&](std::string const& s) {
    return Accepts(plain_simple, plain_simple.start(), s);
  };
  // (Substitutions use every index character, not just a, b and c.)
  static const std::string kChars = "abcdefghijklmnopqrstuvwxyz0123456789";
  auto one_off = [&](std::string const& s) {
    std::string t = s;
    for (size_t i = 0; i < s.size(); ++i) {
      if (s[i] == ' ') continue;
      for (char c : kChars) {
        if (c == s[i]) continue;
        t[i] = c;
        if (in_simple(t)) return true;
      }
      t[i] = s[i];
    }
    return false;
  };
  const int lo = Rand(3), hi = lo + Rand(3);
  const std::string pool = std::string("abcab").substr(0, 1 + Rand(5));

  struct Case {
    std::string expr;
    std::function<bool(std::string const&)> want;
  };
  std::vector<Case> cases = {
      {"!(" + inner + ")", [&](std::string const& s) { return !in_plain(s); }},
      {"~(" + inner + ")",
       [&](std::string const& s) { return in_plain(std::string(s.rbegin(), s.rend())); }},
      {"`(" + simple + ")",
       [&](std::string const& s) { return !in_simple(s) && one_off(s); }},
      {"?`(" + simple + ")",
       [&](std::string const& s) { return in_simple(s) || one_off(s); }},
      {std::to_string(lo) + "-" + std::to_string(hi) + ":(" + inner + ")",
       [&](std::string const& s) {
         return in_plain(s) && Letters(s) >= lo && Letters(s) <= hi;
       }},
      {"(" + inner + ")/" + pool,
       [&](std::string const& s) {
         if (!in_plain(s)) return false;
         std::string left = pool;
         for (char c : s) {
           if (c == ' ') continue;
           size_t at = left.find(c);
           if (at == std::string::npos) return false;
           left.erase(at, 1);
         }
         return true;
       }},
  };

  for (Case const& c : cases) {
    if (getenv("FUZZ_VERBOSE") != NULL) {
      fprintf(stderr, "  %s\n", c.expr.c_str());
      fflush(stderr);
    }
    LazyExprFilter f;
    const char* q = f.Parse(c.expr.c_str(), false);
    if (q == NULL || *q != '\0') {
      printf("OPERATOR PARSE FAIL [%s]\n", c.expr.c_str());
      return 1;
    }
    std::vector<char> want(strings.size());
    for (size_t k = 0; k < strings.size(); ++k) want[k] = c.want(strings[k]);
    for (size_t k = 0; k < strings.size(); ++k) {
      std::string const& s = strings[k];
      if (Accepts(f, f.start(), s) != bool(want[k])) {
        printf("OPERATOR WRONG [%s] on \"%s\": want accept=%d\n",
               c.expr.c_str(), s.c_str(), want[k]);
        return 1;
      }
      if (Viable(f, f.start(), s)) continue;
      for (size_t j = 0; j < strings.size(); ++j) {
        if (want[j] && strings[j].compare(0, s.size(), s) == 0) {
          printf("OPERATOR PRUNED [%s]: \"%s\" though \"%s\" matches\n",
                 c.expr.c_str(), s.c_str(), strings[j].c_str());
          return 1;
        }
      }
    }
    if (CheckReverse(c.expr, strings)) return 1;
  }
  return 0;
}

// Word lists: a pattern with "@fz" must match exactly what it does with
// "@fz" written out as an alternation of the list's entries.
static int CheckLists(std::vector<std::string> const& strings) {
  std::vector<std::string> words;
  std::vector<std::vector<uint8_t>> entries;
  const int n = 1 + Rand(5);
  for (int i = 0; i < n; ++i) {
    std::string w;
    const int len = 1 + Rand(4);
    for (int j = 0; j < len; ++j) {
      const bool space = j > 0 && j < len - 1 && w.back() != ' ' && Rand(4) == 0;
      w += space ? ' ' : "abc"[Rand(3)];
    }
    words.push_back(w);
    entries.emplace_back();
    for (char c : w) entries.back().push_back(WordList::Slot(c));
  }
  // (Named for this process, so fuzzers running side by side don't clash.)
  static const std::string name = "fz" + std::to_string(getpid());
  std::string error;
  if (!WordList::Write(entries, name + ".list", &error)) {
    printf("LIST WRITE FAIL: %s\n", error.c_str());
    return 1;
  }
  std::string alternation;
  for (std::string const& w : words) alternation += (alternation.empty() ? "" : "|") + w;

  static const char* templates[] = {
      "@fz", "@fz@fz", "@fz @fz", "@fz|ab", "<@fz c>", "!@fz", "`@fz",
      "~@fz", "a?@fz_*", "(@fz)+",
  };
  std::string t = templates[Rand(sizeof(templates) / sizeof(*templates))];
  const bool quoted = Rand(2);
  if (Rand(3) == 0) t += "&" + GenExpr(1, quoted, false);
  std::string with_list = quoted ? "\"" + t + "\"" : t;
  // Unquoted, a list entry is exact inside but may have spaces around it.
  const std::string written = quoted ? "(" + alternation + ")"
                                     : "( *\"(" + alternation + ")\" *)";
  for (size_t at = 0; (at = with_list.find("@fz", at)) != std::string::npos;) {
    with_list.replace(at, 3, "@" + name);
    at += name.size() + 1;
  }
  std::string without = with_list;
  for (size_t at; (at = without.find("@" + name)) != std::string::npos;)
    without.replace(at, name.size() + 1, written);

  LazyExprFilter a, b;
  const char* p = a.Parse(with_list.c_str(), false);
  const char* q = b.Parse(without.c_str(), false);
  if (p == NULL || *p != '\0' || q == NULL || *q != '\0') {
    printf("LIST PARSE FAIL [%s] / [%s]\n", with_list.c_str(), without.c_str());
    return 1;
  }
  for (std::string const& s : strings) {
    bool x = Accepts(a, a.start(), s), y = Accepts(b, b.start(), s);
    bool vx = Viable(a, a.start(), s), vy = Viable(b, b.start(), s);
    if (vx != vy && (a.LivenessGiveups() > 0 || b.LivenessGiveups() > 0)) vx = vy;
    if (x != y || vx != vy) {
      printf("LIST WRONG [%s] (list %s) on \"%s\": accept %d/%d viable %d/%d\n",
             with_list.c_str(), alternation.c_str(), s.c_str(), x, y, vx, vy);
      return 1;
    }
  }
  return CheckReverse(with_list, strings);
}

// Loose lists in anagrams: <@@fz> and the like (the letters of an entry,
// anywhere among the other parts, some of them left out with @@fz-N)
// against brute force.
struct LooseCase {
  std::vector<std::string> sorted;  // each entry's letters, in order
  std::vector<std::string> parts;   // letters, "_" or chunks: each used once
  int spare;                        // letters of the entry to leave out
  bool some;                        // any of its letters will do (p/@fz)
};

static bool LooseEnd(LooseCase const& c, std::string used) {
  std::sort(used.begin(), used.end());
  for (std::string const& entry : c.sorted) {
    if (!std::includes(entry.begin(), entry.end(), used.begin(), used.end()))
      continue;
    if (c.some || entry.size() == used.size() + c.spare) return true;
  }
  return false;
}

// Is s (from `at` on) the rest of an anagram, with these parts still to
// come and these letters used for the list so far?
static bool IsLoose(LooseCase const& c, std::string const& s, size_t at,
                    std::vector<bool>* done, std::string* used) {
  if (at == s.size()) {
    for (bool d : *done) if (!d) return false;
    return LooseEnd(c, *used);
  }
  used->push_back(s[at]);
  const bool as_letter = IsLoose(c, s, at + 1, done, used);
  used->pop_back();
  if (as_letter) return true;
  for (size_t i = 0; i < c.parts.size(); ++i) {
    std::string const& part = c.parts[i];
    if ((*done)[i]) continue;
    if (part != "_" && s.compare(at, part.size(), part) != 0) continue;
    (*done)[i] = true;
    const bool as_part = IsLoose(c, s, at + part.size(), done, used);
    (*done)[i] = false;
    if (as_part) return true;
  }
  return false;
}

static int CheckLoose(std::vector<std::string> const& strings) {
  LooseCase c;
  std::vector<std::vector<uint8_t>> entries;
  std::string shown;
  const int n = 1 + Rand(4);
  size_t longest = 0;
  for (int i = 0; i < n; ++i) {
    std::string w;
    const int len = 2 + Rand(4);
    for (int j = 0; j < len; ++j) {
      const bool space = j > 0 && j < len - 1 && w.back() != ' ' && Rand(5) == 0;
      w += space ? ' ' : "abc"[Rand(3)];
    }
    shown += (shown.empty() ? "" : "|") + w;
    entries.emplace_back();
    for (char ch : w) entries.back().push_back(WordList::Slot(ch));
    w.erase(std::remove(w.begin(), w.end(), ' '), w.end());
    std::sort(w.begin(), w.end());
    if (w.size() < 3) continue;  // (too short to anagram: see LetterTree)
    longest = std::max(longest, w.size());
    c.sorted.push_back(w);
  }
  static const std::string name = "fzl" + std::to_string(getpid());
  std::string error;
  if (!WordList::Write(entries, name + ".list", &error)) {
    printf("LIST WRITE FAIL: %s\n", error.c_str());
    return 1;
  }

  // Parts go before the list (a list's name ends at the first character
  // that isn't a letter or a digit).
  std::string inside;
  const int extra = Rand(3);
  for (int i = 0; i < extra; ++i) {
    static const char* kinds[] = {"a", "b", "c", "_", "(ab)", "(ca)"};
    std::string part = kinds[Rand(6)];
    inside += part;
    if (part[0] == '(') part = part.substr(1, part.size() - 2);
    c.parts.push_back(part);
  }
  inside += "@@" + name;
  c.spare = 0;
  c.some = false;
  const bool quoted = Rand(2);
  std::string expr;
  const int form = Rand(4);
  if (form == 0) {  // made from the letters: every part is optional
    c.some = true;
    expr = ".*/" + inside;
  } else {
    if (form == 1 && longest > 1) {
      c.spare = 1 + Rand(longest - 1);
      inside += "-" + std::to_string(c.spare);
    }
    expr = (form == 2) ? "/" + inside : "<" + inside + ">";
  }
  if (quoted) expr = "\"" + expr + "\"";

  LazyExprFilter lazy;
  const char* p = lazy.Parse(expr.c_str(), false);
  if (p == NULL || *p != '\0') {
    printf("LOOSE PARSE FAIL [%s] (list %s)\n", expr.c_str(), shown.c_str());
    return 1;
  }
  for (std::string const& s : strings) {
    // Unquoted, spaces can go anywhere (as they can where .* has them).
    std::string letters = s;
    if (!quoted || c.some)
      letters.erase(std::remove(letters.begin(), letters.end(), ' '), letters.end());
    bool want = letters.find(' ') == std::string::npos;
    if (want && c.some) {
      // (Any of the parts, as well as any of the letters.)
      want = false;
      for (int mask = 0; mask < (1 << c.parts.size()) && !want; ++mask) {
        std::vector<bool> done(c.parts.size());
        for (size_t i = 0; i < c.parts.size(); ++i) done[i] = (mask >> i) & 1;
        std::string used;
        want = IsLoose(c, letters, 0, &done, &used);
      }
    } else if (want) {
      std::vector<bool> done(c.parts.size(), false);
      std::string used;
      want = IsLoose(c, letters, 0, &done, &used);
    }
    const bool got = Accepts(lazy, lazy.start(), s);
    if (want != got) {
      printf("LOOSE WRONG [%s] (list %s) on \"%s\": want %d got %d\n",
             expr.c_str(), shown.c_str(), s.c_str(), want, got);
      return 1;
    }
  }
  return CheckReverse(expr, strings);
}

// Groups: a pattern with {X:E}...{X} must match exactly what it matches
// with every occurrence of X written out as some string E matches (one of
// them), for every such string short enough to matter.
static int CheckGroups(std::vector<std::string> const& strings) {
  static const char* templates[] = {
      "{X:E}{X}", "{X:E} {X}", "{X:E}_*{X}", "{X}{X:E}", "a?{X:E}b?{X}c?",
      "({X:E}|b){X}", "{X:E}{X}{X}", "({X:E}a)+", "{X:E}{Y:F}{Y}{X}",
      "{X:E}{Y:F}{X}{Y}", "{X:E}{~X}", "{~X}{X:E}", "{X:E} {`X}", "{`X}{X:E}",
      "{X:E}{~`X}", "({X:E}|b)(~{X})", "{X:E}(`{X})", "{X:E}a(?`{X})",
      "{X:E}{Y:F}{~Y}{`X}", "{~X}_*{X:E}{`X}",
  };
  std::string t = templates[Rand(sizeof(templates) / sizeof(*templates))];
  // (Unquoted, a ` prefix would also misprint the spaces around the
  // written-out occurrence, which {`X} doesn't.)
  const bool quoted = Rand(2) || t.find("(`") != std::string::npos ||
                      t.find("(?`") != std::string::npos;
  const std::string e = GenExpr(1, quoted, false), f = GenExpr(1, quoted, false);
  auto put = [](std::string s, std::string const& from, std::string const& to) {
    for (size_t at = 0; (at = s.find(from, at)) != std::string::npos; at += to.size())
      s.replace(at, from.size(), to);
    return s;
  };
  t = put(put(t, "{X:E}", "{X:" + e + "}"), "{Y:F}", "{Y:" + f + "}");
  if (Rand(3) == 0) t += "&" + GenExpr(1, quoted, false);
  std::string expr = quoted ? "\"" + t + "\"" : t;
  if (Rand(4) == 0) expr = "~(" + expr + ")";

  if (getenv("FUZZ_VERBOSE") != NULL) {
    fprintf(stderr, "  groups: %s\n", expr.c_str());
    fflush(stderr);
  }
  LazyExprFilter got;
  const char* p = got.Parse(expr.c_str(), false);
  if (p == NULL || *p != '\0') {
    printf("GROUP PARSE FAIL [%s]: %s\n", expr.c_str(), got.Error().c_str());
    return 1;
  }

  // Strings each group's pattern matches (as parsed where it is defined).
  const bool two = expr.find("{Y") != std::string::npos;
  std::vector<std::string> values;
  AllStrings("abc ", two ? 2 : 4, &values);
  values.erase(values.begin());  // (not the empty string)
  auto matching = [&](std::string const& pattern) {
    LazyExprFilter g;
    g.Parse(pattern.c_str(), false);
    std::vector<std::string> out;
    for (std::string const& v : values) if (Accepts(g, g.start(), v)) out.push_back(v);
    return out;
  };
  const std::vector<std::string> xs = matching(quoted ? "\"" + e + "\"" : e);
  const std::vector<std::string> ys = two ? matching(quoted ? "\"" + f + "\"" : f)
                                          : std::vector<std::string>{""};
  // An occurrence written out: exact inside quotes, else spaces around.
  // ("!" stands for no value at all, which matches nothing, so that the
  // rest of the pattern, such as alternatives after "|", is still tried.)
  // (Reversed, or misprinted with "`".)
  auto literal = [&](std::string v, bool reversed = false, bool misprinted = false) {
    if (v == "!") return std::string("(a&b)");
    if (reversed) std::reverse(v.begin(), v.end());
    if (misprinted) v = "`" + v;
    return quoted ? "(" + v + ")" : "( *\"" + v + "\" *)";
  };
  std::vector<std::string> xs_all = xs, ys_all = ys;
  xs_all.push_back("!");
  if (two) ys_all.push_back("!");
  std::vector<char> want(strings.size(), 0), want_viable(strings.size(), 0);
  for (std::string const& x : xs_all) {
    for (std::string const& y : ys_all) {
      std::string written = put(put(expr, "{X:" + e + "}", "{X}"), "{Y:" + f + "}", "{Y}");
      for (char g : {'X', 'Y'}) {
        std::string const& v = (g == 'X') ? x : y;
        const std::string G(1, g);
        written = put(written, "{~`" + G + "}", literal(v, true, true));
        written = put(written, "{~" + G + "}", literal(v, true));
        written = put(written, "{`" + G + "}", literal(v, false, true));
        written = put(written, "{" + G + "}", literal(v));
      }
      LazyExprFilter ref;
      const char* q = ref.Parse(written.c_str(), false);
      if (q == NULL || *q != '\0') {
        printf("GROUP REFERENCE PARSE FAIL [%s]\n", written.c_str());
        return 1;
      }
      for (size_t k = 0; k < strings.size(); ++k) {
        if (want[k]) continue;
        if (Accepts(ref, ref.start(), strings[k])) want[k] = want_viable[k] = 1;
        else if (!want_viable[k] && Viable(ref, ref.start(), strings[k])) want_viable[k] = 1;
      }
    }
  }
  for (size_t k = 0; k < strings.size(); ++k) {
    std::string const& s = strings[k];
    // (The written-out strings are short, so a prefix only longer captures
    // complete looks like a dead end to the reference: only check that the
    // engine never prunes a prefix the reference can complete.)
    const bool a = Accepts(got, got.start(), s), v = Viable(got, got.start(), s);
    if (a != bool(want[k]) || (!v && want_viable[k])) {
      printf("GROUP WRONG [%s] on \"%s\": want accept=%d viable=%d, got %d %d\n",
             expr.c_str(), s.c_str(), want[k], want_viable[k], a, v);
      return 1;
    }
  }
  return CheckReverse(expr, strings);
}

int main(int argc, char* argv[]) {
  int iterations = argc > 1 ? atoi(argv[1]) : 2000;
  rng.seed(argc > 2 ? atoi(argv[2]) : 1);

  std::vector<std::string> strings, ab_strings;
  AllStrings("abc ", 6, &strings);
  AllStrings("ab", 10, &ab_strings);
  std::vector<std::string> var_strings;
  AllStrings("abc ", 5, &var_strings);

  int failures = 0, skipped = 0;
  bool verbose = getenv("FUZZ_VERBOSE") != NULL;
  for (int i = 0; i < iterations && failures < 10; ++i) {
    // Legacy anagrams are inexact when parts can overlap, so only compare
    // single-letter anagram parts against it.
    std::string expr = GenExpr(3, false, false);
    if (verbose) {
      fprintf(stderr, "%d: %s\n", i, expr.c_str());
      fflush(stderr);
    }
    // The legacy engine can take exponential time on some expressions, so
    // run each comparison in a child process with a time limit.
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
      alarm(5);
      int result = CompareWithLegacy(expr, strings);
      fflush(stdout);  // (_exit doesn't)
      _exit(result);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    if (WIFSIGNALED(status) && WTERMSIG(status) == SIGALRM) {
      ++skipped;
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      if (WIFSIGNALED(status))
        printf("CRASH [%s]: signal %d\n", expr.c_str(), WTERMSIG(status));
      ++failures;
    }
    failures += CheckAnagram(ab_strings);
    failures += CheckReverse(expr, strings);
    failures += CheckReverse(GenExpr(3, false, true), strings);
    failures += CheckVars(var_strings);
    failures += CheckOperators(var_strings);
    failures += CheckLists(var_strings);
    failures += CheckLoose(var_strings);
    failures += CheckGroups(var_strings);
  }
  remove(("fz" + std::to_string(getpid()) + ".list").c_str());
  remove(("fzl" + std::to_string(getpid()) + ".list").c_str());

  printf("%s: %d iterations, %d failures, %d skipped (legacy too slow)\n",
         failures ? "FAIL" : "PASS", iterations, failures, skipped);
  return failures ? 1 : 0;
}
