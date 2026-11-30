#include "item-db.h"

#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>

ItemDb::~ItemDb() {
  if (map != nullptr) munmap(map, map_size);
}

bool ItemDb::Open(std::string const& path, std::string* error) {
  int fd = open(path.c_str(), O_RDONLY);
  if (fd < 0) {
    *error = "can't open " + path;
    return false;
  }
  struct stat st;
  size_t header = 8 + 3 * 8 + 8 * 8;
  if (fstat(fd, &st) != 0 || size_t(st.st_size) < header) {
    close(fd);
    *error = path + " is not an item database";
    return false;
  }
  map_size = st.st_size;
  map = mmap(nullptr, map_size, PROT_READ, MAP_SHARED, fd, 0);
  close(fd);
  if (map == MAP_FAILED) {
    map = nullptr;
    *error = "can't map " + path;
    return false;
  }
  const char* base = static_cast<const char*>(map);
  // (NMITEMS2 added how well known items are, as a ninth section.)
  const bool has_fame = memcmp(base, "NMITEMS2", 8) == 0;
  if (has_fame) header += 8;
  if ((!has_fame && memcmp(base, "NMITEMS1", 8) != 0) || map_size < header) {
    *error = path + " is not an item database";
    return false;
  }
  uint64_t counts[3], offsets[9] = {0};
  memcpy(counts, base + 8, sizeof(counts));
  memcpy(offsets, base + 32, (has_fame ? 9 : 8) * sizeof(*offsets));
  for (uint64_t o : offsets) {
    if (o > map_size || o % 8 != 0) {
      *error = path + " is damaged";
      return false;
    }
  }
  n_items = counts[0];
  n_keys = counts[1];
  n_aliases = counts[2];
  names_off = reinterpret_cast<const uint64_t*>(base + offsets[0]);
  names = base + offsets[1];
  post_off = reinterpret_cast<const uint64_t*>(base + offsets[2]);
  post = reinterpret_cast<const uint32_t*>(base + offsets[3]);
  alias_off = reinterpret_cast<const uint64_t*>(base + offsets[4]);
  alias_blob = base + offsets[5];
  alias_val_off = reinterpret_cast<const uint64_t*>(base + offsets[6]);
  alias_vals = reinterpret_cast<const uint32_t*>(base + offsets[7]);
  if (has_fame) {
    if (offsets[8] + 4 * n_items > map_size) {
      *error = path + " is damaged";
      return false;
    }
    fame = reinterpret_cast<const float*>(base + offsets[8]);
  }
  return true;
}

std::vector<uint32_t> ItemDb::Keys(std::string const& word) const {
  // Binary search over the sorted aliases.
  uint64_t lo = 0, hi = n_aliases;
  while (lo < hi) {
    const uint64_t mid = (lo + hi) / 2;
    const char* s = alias_blob + alias_off[mid];
    const size_t len = alias_off[mid + 1] - alias_off[mid];
    const int c = memcmp(s, word.data(), std::min(len, word.size()));
    const bool less = c < 0 || (c == 0 && len < word.size());
    if (less) lo = mid + 1; else hi = mid;
  }
  std::vector<uint32_t> out;
  if (lo < n_aliases && alias_off[lo + 1] - alias_off[lo] == word.size() &&
      memcmp(alias_blob + alias_off[lo], word.data(), word.size()) == 0) {
    for (uint64_t i = alias_val_off[lo]; i < alias_val_off[lo + 1]; ++i)
      if (alias_vals[i] < n_keys) out.push_back(alias_vals[i]);
  }
  return out;
}

std::vector<uint32_t> ItemDb::Items(std::vector<uint32_t> const& keys) const {
  std::vector<uint32_t> out;
  for (uint32_t k : keys) out.insert(out.end(), post + post_off[k], post + post_off[k + 1]);
  if (keys.size() > 1) {
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
  }
  return out;
}

std::string ItemDb::Names(uint32_t item) const {
  if (item >= n_items) return "";
  return std::string(names + names_off[item], names_off[item + 1] - names_off[item]);
}
