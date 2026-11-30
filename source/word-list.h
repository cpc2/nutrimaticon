// Word lists for "@name" in patterns: a set of normalized words or phrases
// (such as all nouns, or all film titles), stored as two minimized letter
// trees (DAWGs), one of the entries and one of the entries reversed (for
// searching a reversed index). The file is mapped into memory, so only the
// parts a search visits are read.
//
// Letters are numbered as in the pattern engine: a-z are 0-25, digits 26-35
// and space 36.

#ifndef WORD_LIST_H
#define WORD_LIST_H

#include <stdint.h>

#include <string>
#include <vector>

class WordList {
 public:
  WordList() {}
  ~WordList();
  WordList(WordList const&) = delete;
  WordList& operator=(WordList const&) = delete;

  // Maps a list file; on failure returns false and sets *error.
  bool Open(std::string const& path, std::string* error);

  // Builds a list in memory from entries (as for Write).
  void Build(std::vector<std::vector<uint8_t>> entries);

  uint32_t root(bool reversed) const { return reversed ? rev_root : fwd_root; }
  uint32_t entries() const { return num_entries; }

  // Bits 0-36: the letters that can follow; bit 63: an entry ends here.
  uint64_t mask(uint32_t node) const { return nodes[node].mask; }
  static bool terminal(uint64_t mask) { return (mask >> 63) & 1; }

  // The node after letter `slot` (which must be in mask(node)).
  uint32_t child(uint32_t node, int slot) const {
    const uint64_t below = nodes[node].mask & ((uint64_t(1) << slot) - 1);
    return edges[nodes[node].first + __builtin_popcountll(below)];
  }

  // Writes a list of entries, each a sequence of letters 0-36 (no leading,
  // trailing or double spaces; duplicates are fine).
  static bool Write(std::vector<std::vector<uint8_t>> entries,
                    std::string const& path, std::string* error);

  // The contents of a list file for these entries.
  static std::vector<char> Image(std::vector<std::vector<uint8_t>> entries);

  // The letter number of a character, or -1.
  static int Slot(unsigned char c) {
    if (c >= 'a' && c <= 'z') return c - 'a';
    if (c >= '0' && c <= '9') return 26 + (c - '0');
    if (c == ' ') return 36;
    return -1;
  }

 private:
  struct Node {
    uint64_t mask;
    uint32_t first, unused;
  };

  bool Init(const char* data, size_t size);

  void* map = nullptr;
  size_t map_size = 0;
  std::vector<char> owned;  // for lists built in memory
  const Node* nodes = nullptr;
  const uint32_t* edges = nullptr;
  uint32_t fwd_root = 0, rev_root = 0, num_entries = 0;
};

#endif  // WORD_LIST_H
