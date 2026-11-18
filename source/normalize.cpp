#include "normalize.h"

#include <stdint.h>

#include <algorithm>

#include "fold-table.h"

namespace {

// Decodes one UTF-8 sequence at p (with end), returning the code point or
// -1 for invalid input, and advancing p past what was consumed.
int32_t DecodeUtf8(const unsigned char** p, const unsigned char* end) {
  const unsigned char* s = *p;
  unsigned char c = *s++;
  int32_t cp;
  int extra;
  if (c < 0x80) {
    *p = s;
    return c;
  } else if (c >= 0xC2 && c <= 0xDF) {
    cp = c & 0x1F;
    extra = 1;
  } else if (c >= 0xE0 && c <= 0xEF) {
    cp = c & 0x0F;
    extra = 2;
  } else if (c >= 0xF0 && c <= 0xF4) {
    cp = c & 0x07;
    extra = 3;
  } else {
    *p = s;
    return -1;
  }
  for (int i = 0; i < extra; ++i) {
    if (s == end || (*s & 0xC0) != 0x80) {
      *p = s;
      return -1;
    }
    cp = (cp << 6) | (*s++ & 0x3F);
  }
  *p = s;
  return cp;
}

// Returns the ASCII folding of a non-ASCII code point: letters/digits, ""
// for characters to drop, or NULL for a word break.
const char* Fold(int32_t cp) {
  const FoldEntry* begin = kFoldTable;
  const FoldEntry* end = kFoldTable + sizeof(kFoldTable) / sizeof(*kFoldTable);
  const FoldEntry* found = std::lower_bound(
      begin, end, cp,
      [](FoldEntry const& e, int32_t c) { return int32_t(e.code) < c; });
  if (found != end && int32_t(found->code) == cp) return found->ascii;
  return NULL;
}

}  // namespace

std::string NormalizeText(const char* text, size_t len) {
  std::string out;
  out.reserve(len + 1);
  bool pending_space = false;

  auto add = [&](char c) {
    if (pending_space && !out.empty()) out += ' ';
    pending_space = false;
    out += c;
  };

  const unsigned char* p = (const unsigned char*) text;
  const unsigned char* end = p + len;
  while (p < end) {
    int32_t cp = DecodeUtf8(&p, end);
    if (cp >= 'a' && cp <= 'z') {
      add(cp);
    } else if (cp >= 'A' && cp <= 'Z') {
      add(cp - 'A' + 'a');
    } else if (cp >= '0' && cp <= '9') {
      add(cp);
    } else if (cp == '\'') {
      // dropped: "jack's" -> "jacks"
    } else if (cp >= 0x80) {
      const char* folded = Fold(cp);
      if (folded == NULL) {
        pending_space = true;
      } else {
        for (const char* f = folded; *f; ++f) add(*f);
      }
    } else {
      pending_space = true;
    }
  }

  if (!out.empty()) out += ' ';
  return out;
}

std::string ReverseNormalized(std::string const& normalized) {
  if (normalized.empty()) return normalized;
  // Drop the trailing space, reverse, and put it back.
  std::string out(normalized.rbegin() + 1, normalized.rend());
  out += ' ';
  return out;
}
