// The item database for qualified word lists such as @actor:american:male
// (written by make-itemdb.py as itemdb.bin in the list directory): items
// (Wikidata items in some category), their names, how well known they are,
// and for each fact key ("cat:actor", a nationality, a decade...) the
// sorted items that have it.
// Words (qualifiers, and "cat:NAME" for categories) map to keys. The file is
// mapped into memory.

#ifndef ITEM_DB_H
#define ITEM_DB_H

#include <stdint.h>

#include <string>
#include <vector>

class ItemDb {
 public:
  ItemDb() {}
  ~ItemDb();
  ItemDb(ItemDb const&) = delete;
  ItemDb& operator=(ItemDb const&) = delete;

  bool Open(std::string const& path, std::string* error);

  // The keys a word stands for (none if it isn't known).
  std::vector<uint32_t> Keys(std::string const& word) const;

  // The items with any of these keys, sorted.
  std::vector<uint32_t> Items(std::vector<uint32_t> const& keys) const;

  // An item's names (normalized), one per line. Names its lists leave out
  // (nicknames: only in @NAME:aka) come last, each marked with a "+".
  std::string Names(uint32_t item) const;

  // How well known an item is (more is better known), if the database
  // says: ones written before it did have has_fame() false.
  bool has_fame() const { return fame != nullptr; }
  float Fame(uint32_t item) const { return fame[item]; }

 private:
  void* map = nullptr;
  size_t map_size = 0;
  uint64_t n_items = 0, n_keys = 0, n_aliases = 0;
  const uint64_t* names_off = nullptr;
  const char* names = nullptr;
  const uint64_t* post_off = nullptr;
  const uint32_t* post = nullptr;
  const uint64_t* alias_off = nullptr;
  const char* alias_blob = nullptr;
  const uint64_t* alias_val_off = nullptr;
  const uint32_t* alias_vals = nullptr;
  const float* fame = nullptr;
};

#endif  // ITEM_DB_H
