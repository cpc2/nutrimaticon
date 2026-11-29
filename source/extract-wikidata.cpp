// Extracts English names of Wikidata entities from a JSON dump, for
// make-phrase-index:
//
//   bzcat latest-all.json.bz2 | extract-wikidata | make-phrase-index -w 5 wd
//
// For every item linked from at least one Wikipedia (by default), prints
// "count<TAB>name" for its English label and aliases (including the "mul"
// language-neutral ones Wikidata uses for names of people and places), with
// count based on how many Wikipedias have an article about it, so well-known
// entities rank higher. Wikimedia-internal items (categories, templates,
// disambiguation pages, list articles) and scholarly papers are skipped.
//
// With -c, prints what the items are instead, for make-lists.py: a line
// "S<TAB>Qid<TAB>Q1,Q2" (subclass of) for every class, and for items with
// names "I<TAB>Qid<TAB>sitelinks<TAB>instance-of<TAB>occupations<TAB>
// name|name...", which is enough to build lists such as all films.
//
// The dump has one entity per line; this is a small streaming JSON scanner
// that only decodes the fields it needs, since the dump is ~1.5 TB of JSON.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>
#include <string>
#include <vector>

namespace {

class Scanner {
 public:
  Scanner(const char* begin, const char* end) : p(begin), end(end) {}

  bool ok() const { return !failed; }

  void Ws() {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r'))
      ++p;
  }

  bool Peek(char c) {
    Ws();
    return p < end && *p == c;
  }

  bool Expect(char c) {
    Ws();
    if (p < end && *p == c) {
      ++p;
      return true;
    }
    failed = true;
    return false;
  }

  static void AppendUtf8(unsigned cp, std::string* out) {
    if (cp < 0x80) {
      *out += char(cp);
    } else if (cp < 0x800) {
      *out += char(0xC0 | (cp >> 6));
      *out += char(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
      *out += char(0xE0 | (cp >> 12));
      *out += char(0x80 | ((cp >> 6) & 0x3F));
      *out += char(0x80 | (cp & 0x3F));
    } else {
      *out += char(0xF0 | (cp >> 18));
      *out += char(0x80 | ((cp >> 12) & 0x3F));
      *out += char(0x80 | ((cp >> 6) & 0x3F));
      *out += char(0x80 | (cp & 0x3F));
    }
  }

  unsigned Hex4() {
    if (end - p < 4) {
      failed = true;
      return 0;
    }
    unsigned v = 0;
    for (int i = 0; i < 4; ++i) {
      char c = *p++;
      v <<= 4;
      if (c >= '0' && c <= '9') v |= c - '0';
      else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
      else failed = true;
    }
    return v;
  }

  // Reads a string; with out == NULL, just skips it.
  bool String(std::string* out) {
    if (!Expect('"')) return false;
    if (out) out->clear();
    while (p < end && *p != '"') {
      if (*p != '\\') {
        const char* run = p;
        while (p < end && *p != '"' && *p != '\\') ++p;
        if (out) out->append(run, p - run);
        continue;
      }
      if (++p >= end) break;
      char e = *p++;
      unsigned cp = 0;
      switch (e) {
        case 'n': cp = '\n'; break;
        case 't': cp = '\t'; break;
        case 'r': cp = '\r'; break;
        case 'b': cp = '\b'; break;
        case 'f': cp = '\f'; break;
        case 'u':
          cp = Hex4();
          if (cp >= 0xD800 && cp < 0xDC00 && end - p >= 6 && p[0] == '\\' &&
              p[1] == 'u') {
            p += 2;
            unsigned lo = Hex4();
            cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
          }
          break;
        default: cp = (unsigned char) e; break;
      }
      if (out) AppendUtf8(cp, out);
    }
    return Expect('"');
  }

  void SkipValue() {
    Ws();
    if (p >= end) {
      failed = true;
      return;
    }
    if (*p == '"') {
      String(NULL);
    } else if (*p == '{') {
      ++p;
      if (Peek('}')) {
        ++p;
        return;
      }
      do {
        String(NULL);
        Expect(':');
        SkipValue();
      } while (!failed && Peek(',') && ++p);
      Expect('}');
    } else if (*p == '[') {
      ++p;
      if (Peek(']')) {
        ++p;
        return;
      }
      do {
        SkipValue();
      } while (!failed && Peek(',') && ++p);
      Expect(']');
    } else {
      while (p < end && *p != ',' && *p != '}' && *p != ']' && *p != ' ' &&
             *p != '\n')
        ++p;
    }
  }

  // Calls fn(key) for each member of an object; fn must consume the value.
  template <class Fn>
  void Object(Fn fn) {
    if (Peek('[')) return SkipValue();  // Wikidata writes empty maps as []
    if (!Expect('{')) return;
    if (Peek('}')) {
      ++p;
      return;
    }
    std::string key;
    do {
      String(&key);
      Expect(':');
      if (failed) return;
      fn(key);
    } while (!failed && Peek(',') && ++p);
    Expect('}');
  }

  template <class Fn>
  void Array(Fn fn) {
    if (!Expect('[')) return;
    if (Peek(']')) {
      ++p;
      return;
    }
    do {
      fn();
    } while (!failed && Peek(',') && ++p);
    Expect(']');
  }

 private:
  const char* p;
  const char* const end;
  bool failed = false;
};

// P31 ("instance of") values that mark items we don't want.
const char* const kSkipClasses[] = {
    "Q4167836",   // Wikimedia category
    "Q11266439",  // Wikimedia template
    "Q4167410",   // Wikimedia disambiguation page
    "Q13406463",  // Wikimedia list article
    "Q15184295",  // Wikimedia module
    "Q14204246",  // Wikimedia project page
    "Q4663903",   // Wikimedia portal
    "Q17362920",  // Wikimedia duplicated page
    "Q13442814",  // scholarly article
    "Q22808320",  // Wikimedia human name disambiguation page
};

// Sitelinks that aren't language editions of Wikipedia.
bool IsWikipedia(std::string const& site) {
  static const char* const kNotWikipedia[] = {
      "commonswiki", "specieswiki", "metawiki", "mediawikiwiki",
      "wikidatawiki", "sourceswiki", "outreachwiki", "wikimaniawiki",
      "wikifunctionswiki", "incubatorwiki", "foundationwiki", "testwiki",
  };
  if (site.size() < 5 || site.compare(site.size() - 4, 4, "wiki") != 0)
    return false;  // wikiquote, wikivoyage, wiktionary, ...
  for (const char* s : kNotWikipedia)
    if (site == s) return false;
  return true;
}

struct Entity {
  bool is_item = false;
  int sitelinks = 0;
  bool skip_class = false;
  std::string id;
  std::vector<std::string> labels, aliases;
  std::vector<std::string> instance_of, subclass_of, occupation;  // P31, P279, P106
};

bool WantLanguage(std::string const& lang) {
  return lang == "en" || lang == "mul";
}

void ParseEntity(Scanner* s, Entity* e) {
  std::string tmp;
  s->Object([&](std::string const& key) {
    if (key == "type") {
      s->String(&tmp);
      e->is_item = (tmp == "item");
    } else if (key == "id") {
      s->String(&e->id);
    } else if (key == "labels") {
      s->Object([&](std::string const& lang) {
        bool want = WantLanguage(lang);
        s->Object([&](std::string const& field) {
          if (want && field == "value") {
            s->String(&tmp);
            e->labels.push_back(tmp);
          } else {
            s->SkipValue();
          }
        });
      });
    } else if (key == "aliases") {
      s->Object([&](std::string const& lang) {
        bool want = WantLanguage(lang);
        s->Array([&]() {
          s->Object([&](std::string const& field) {
            if (want && field == "value") {
              s->String(&tmp);
              e->aliases.push_back(tmp);
            } else {
              s->SkipValue();
            }
          });
        });
      });
    } else if (key == "sitelinks") {
      s->Object([&](std::string const& site) {
        if (IsWikipedia(site)) ++e->sitelinks;
        s->SkipValue();
      });
    } else if (key == "claims") {
      s->Object([&](std::string const& property) {
        std::vector<std::string>* values =
            property == "P31"    ? &e->instance_of
            : property == "P279" ? &e->subclass_of
            : property == "P106" ? &e->occupation
                                 : NULL;
        if (values == NULL) {
          s->SkipValue();
          return;
        }
        s->Array([&]() {  // statements
          s->Object([&](std::string const& f1) {
            if (f1 != "mainsnak") return s->SkipValue();
            s->Object([&](std::string const& f2) {
              if (f2 != "datavalue") return s->SkipValue();
              s->Object([&](std::string const& f3) {
                if (f3 != "value") return s->SkipValue();
                if (!s->Peek('{')) return s->SkipValue();
                s->Object([&](std::string const& f4) {
                  if (f4 != "id") return s->SkipValue();
                  s->String(&tmp);
                  values->push_back(tmp);
                  if (values != &e->instance_of) return;
                  for (const char* q : kSkipClasses)
                    if (tmp == q) e->skip_class = true;
                });
              });
            });
          });
        });
      });
    } else {
      s->SkipValue();
    }
  });
}

bool LooksInternal(std::string const& name) {
  static const char* const kPrefixes[] = {
      "Category:", "Template:", "Wikipedia:", "Portal:", "Module:", "Help:",
  };
  for (const char* prefix : kPrefixes)
    if (name.compare(0, strlen(prefix), prefix) == 0) return true;
  return false;
}

}  // namespace

int main(int argc, char* argv[]) {
  int min_sitelinks = 1;
  bool classes = false;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "-s") && i + 1 < argc) {
      min_sitelinks = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "-c")) {
      classes = true;
    } else {
      fprintf(stderr,
              "usage: bzcat latest-all.json.bz2 | %s [-s min_sitelinks] [-c]\n"
              "  prints count<TAB>name for English labels and aliases\n"
              "  -s n  only items with at least n Wikipedia articles "
              "(default 1)\n"
              "  -c    print classes and what items are instead (see above)\n",
              argv[0]);
      return 2;
    }
  }

  char* line = NULL;
  size_t line_alloc = 0;
  ssize_t len;
  long long entities = 0, kept = 0, errors = 0;
  while ((len = getline(&line, &line_alloc, stdin)) >= 0) {
    const char* begin = line;
    const char* end = line + len;
    while (begin < end && *begin != '{') ++begin;
    if (begin == end) continue;  // "[" or "]"
    while (end > begin && *(end - 1) != '}') --end;

    ++entities;
    Scanner scanner(begin, end);
    Entity e;
    ParseEntity(&scanner, &e);
    if (!scanner.ok()) {
      if (errors++ < 10) fprintf(stderr, "warning: bad JSON (entity %lld)\n", entities);
      continue;
    }
    if (classes) {
      if (!e.is_item || e.skip_class) continue;
      auto join = [](std::vector<std::string> const& v, char sep) {
        std::string out;
        for (std::string const& x : v) {
          if (!out.empty()) out += sep;
          for (char c : x) out += (c == '\t' || c == '\n' || c == '|') ? ' ' : c;
        }
        return out;
      };
      if (!e.subclass_of.empty())
        printf("S\t%s\t%s\n", e.id.c_str(), join(e.subclass_of, ',').c_str());
      if (e.sitelinks < min_sitelinks ||
          (e.instance_of.empty() && e.occupation.empty()))
        continue;
      std::vector<std::string> names;
      for (std::string const& n : e.labels)
        if (!n.empty() && !LooksInternal(n) &&
            std::find(names.begin(), names.end(), n) == names.end())
          names.push_back(n);
      for (std::string const& n : e.aliases)
        if (n.size() > 2 && std::find(names.begin(), names.end(), n) == names.end())
          names.push_back(n);
      if (names.empty()) continue;
      ++kept;
      printf("I\t%s\t%d\t%s\t%s\t%s\n", e.id.c_str(), e.sitelinks,
             join(e.instance_of, ',').c_str(), join(e.occupation, ',').c_str(),
             join(names, '|').c_str());
      if (entities % 1000000 == 0)
        fprintf(stderr, "%lld entities, %lld kept\n", entities, kept);
      continue;
    }
    if (!e.is_item || e.skip_class || e.sitelinks < min_sitelinks) continue;

    ++kept;
    std::vector<std::string> printed;
    auto print = [&](std::string const& name, long long count) {
      if (name.empty() || LooksInternal(name)) return;
      if (std::find(printed.begin(), printed.end(), name) != printed.end())
        return;
      printed.push_back(name);
      printf("%lld\t", count);
      for (char c : name) putchar(c == '\t' || c == '\n' ? ' ' : c);
      putchar('\n');
    };
    for (std::string const& label : e.labels) print(label, e.sitelinks + 1);
    for (std::string const& alias : e.aliases) {
      if (alias.size() <= 2) continue;  // mostly codes like "BE" for Belgium
      print(alias, (e.sitelinks + 2) / 2);
    }

    if (entities % 1000000 == 0)
      fprintf(stderr, "%lld entities, %lld kept\n", entities, kept);
  }
  free(line);
  fprintf(stderr, "%lld entities, %lld kept, %lld unparseable\n", entities,
          kept, errors);
  return 0;
}
