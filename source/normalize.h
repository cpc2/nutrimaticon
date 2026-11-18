#ifndef NUTRIMATIC_NORMALIZE_H
#define NUTRIMATIC_NORMALIZE_H

#include <stddef.h>
#include <string>

// Converts UTF-8 text to the index alphabet: lowercase a-z, 0-9 and single
// spaces between words. Accented Latin letters are folded to ASCII
// ("Pokémon" -> "pokemon", "Straße" -> "strasse", "Æsir" -> "aesir"),
// apostrophes are removed ("Jack's" -> "jacks"), and everything else
// (punctuation, symbols, other scripts, invalid UTF-8) becomes a word break.
//
// The result has no leading space, and ends with a single space unless it
// is empty, so every word in it is followed by a space.
std::string NormalizeText(const char* text, size_t len);

inline std::string NormalizeText(std::string const& text) {
  return NormalizeText(text.data(), text.size());
}

// Reverses the order of the characters in normalized text, keeping it in
// normalized form: "the cat " -> "tac eht ".
std::string ReverseNormalized(std::string const& normalized);

#endif
