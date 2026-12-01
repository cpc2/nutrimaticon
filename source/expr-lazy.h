// Lazy pattern matcher for find-expr.
//
// Parses the same expression language as expr-parse.cpp, but instead of
// building the whole automaton up front with OpenFST (which is exponential
// for anagrams: the minimal DFA for an anagram of n distinct letters has 2^n
// states), it builds DFA states on demand as the search reaches them, using
// Brzozowski derivatives over hash-consed regular expression terms.
//
// Intersection (&) and anagrams (<...>) are first-class operators, so their
// cost is proportional to the states the search actually visits. Anagram
// matching is exact (each part used exactly once, in any order).
//
// To prune the search as aggressively as a minimized DFA would, each new
// state gets a memoized "can this still reach a match?" check (a bounded
// depth-first search); dead-end states are reported as having no transition.
//
// Include after index.h and search.h.

#include <stdio.h>
#include <memory>
#include <string>
#include <utility>
#include <vector>

class LazyExprEngine;

class LazyExprFilter: public SearchFilter {
 public:
  LazyExprFilter();
  ~LazyExprFilter();

  // Parses an expression. Returns where parsing stopped: it succeeded if the
  // result is non-NULL and points at '\0'. With trailing_space, matches must
  // be followed by a space (i.e. end on a word boundary), as in find-expr.
  const char* Parse(const char* expr, bool trailing_space);

  // Where "@name" finds its word list (name.list); "." by default.
  void SetListDirectory(std::string const& dir);

  // After a failed Parse, a description of what was wrong if it wasn't
  // the syntax (such as a missing word list), or "".
  std::string const& Error() const;

  // Which entries of an expression's word lists a match of it is made of:
  // each way found (the best `most`, those with the longest entries first)
  // is the lists as written ("@film", "@@book") with an entry each. Empty
  // if the text isn't a match or the expression has no lists. (Parses the
  // expression many times: use a filter of its own.)
  typedef std::vector<std::pair<std::string, std::string>> Parts;
  std::vector<Parts> Explain(const char* expr, std::string const& text,
                             size_t most);

  // The limits on groups the last Parse found ({X:pattern}^3: at most 3
  // results with each text the group captures), by group letter.
  std::vector<std::pair<char, int>> GroupLimits() const;

  // What group `group` ('A'-'Z') captures in a match of the expression:
  // the first stretch of the text (earliest, then longest) that the group's
  // pattern matches and that the whole expression then matches with; or ""
  // if none. (Parses the expression many times: use a filter of its own.)
  std::string Capture(const char* expr, std::string const& text, char group);

  // Switches to matching reversed text (for searching a reversed index).
  void SetReversed(bool reverse);

  // True if the pattern is much more constrained at its end than at its
  // start, so searching a reversed index would be faster.
  bool PreferReversed() const;

  State start() const { return start_state; }

  // The fewest letters (non-space characters) in any match (a lower bound).
  int MinLetters() const;
  bool is_accepting(State state) const override;
  bool has_transition(State from, char ch, State* to) const override;
  int quick_transition(State from, char ch) const override;
  IndexReader::CharSet next_chars(State from) const override;

  void PrintStats(FILE*) const;

  // How many liveness checks ran out of budget (and assumed a state could
  // still match). Until then, pruning is exact.
  long long LivenessGiveups() const;

 private:
  std::unique_ptr<LazyExprEngine> engine;
  State start_state;
  State pattern;  // parsed expression, without the trailing space
  bool trailing_space = false;
  std::unique_ptr<LazyExprFilter> capture_piece, capture_whole;  // (for Capture)
  std::string capture_for;
};
