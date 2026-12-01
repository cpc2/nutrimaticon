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
// With -i, prints items for make-itemdb.py: the "S" lines as with -c, "T<TAB>
// Qid<TAB>parent taxa" for every taxon, and for every item with names "I<TAB>
// Qid<TAB>sitelinks<TAB>description<TAB>name|name...<TAB>P31:Q1,Q2;P27:Q30;
// P569:1952;..." with the properties in kFacts (items as ids, dates as years,
// text in English, codes as they are).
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

// Properties -i prints: what an item is, who and where, when, and what it
// belongs to, for qualifiers such as @actor:american:male.
const char* const kFacts[] = {
    "P31",   // instance of
    "P106",  // occupation
    "P27",   // country of citizenship
    "P21",   // sex or gender
    "P17",   // country
    "P495",  // country of origin
    "P131",  // located in (administrative area)
    "P136",  // genre
    "P1080", // from narrative universe
    "P1441", // present in work
    "P179",  // part of the series
    "P361",  // part of
    "P50",   // author
    "P57",   // director
    "P86",   // composer
    "P161",  // cast member
    "P175",  // performer
    "P176",  // manufacturer
    "P39",   // position held
    "P54",   // member of sports team
    "P463",  // member of
    "P1303", // instrument
    "P166",  // award received
    "P140",  // religion
    "P569",  // date of birth
    "P570",  // date of death
    "P571",  // inception
    "P577",  // publication date
    "P1549", // demonym
    "P30",   // continent
    "P118",  // league
    "P641",  // sport
    // The tree of life: parent taxon, rank, scientific and English names.
    "P171", "P105", "P225", "P1843",
    // Codes (text): element symbols, country codes (ISO 3166-1 alpha-2 and
    // alpha-3, IOC), airport and airline codes (IATA, ICAO), currency codes,
    // ticker symbols, language codes (ISO 639-1, -2, -3) and subdivision
    // codes ("US-CA").
    "P246", "P297", "P298", "P984", "P238", "P239", "P229", "P230", "P498",
    "P249", "P218", "P219", "P220", "P300",
};

// Ticker symbols are mostly qualifiers of "stock exchange" (P414).
const char* const kQualifierFacts[] = {"P249"};

struct Entity {
  bool is_item = false;
  int sitelinks = 0;
  bool skip_class = false;
  std::string id, description;
  std::vector<std::string> labels, aliases;
  std::vector<std::string> instance_of, subclass_of, occupation;  // P31, P279, P106
  std::vector<std::pair<std::string, std::string>> facts;  // (property, value)
  bool want_facts = false;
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
    } else if (key == "descriptions" && e->want_facts) {
      s->Object([&](std::string const& lang) {
        bool want = (lang == "en");
        s->Object([&](std::string const& field) {
          if (want && field == "value") {
            s->String(&e->description);
          } else {
            s->SkipValue();
          }
        });
      });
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
        bool fact = false;
        if (e->want_facts)
          for (const char* f : kFacts) fact = fact || property == f;
        const bool qualified = e->want_facts && property == "P414";
        if (values == NULL && !fact && !qualified) {
          s->SkipValue();
          return;
        }
        s->Array([&]() {  // statements
          s->Object([&](std::string const& f1) {
            if (f1 == "qualifiers" && qualified) {
              return s->Object([&](std::string const& q) {
                bool want = false;
                for (const char* f : kQualifierFacts) want = want || q == f;
                if (!want) return s->SkipValue();
                s->Array([&]() {  // snaks
                  s->Object([&](std::string const& f2) {
                    if (f2 != "datavalue") return s->SkipValue();
                    s->Object([&](std::string const& f3) {
                      if (f3 != "value" || !s->Peek('"')) return s->SkipValue();
                      s->String(&tmp);
                      e->facts.push_back({q, tmp});
                    });
                  });
                });
              });
            }
            if (f1 != "mainsnak") return s->SkipValue();
            s->Object([&](std::string const& f2) {
              if (f2 != "datavalue") return s->SkipValue();
              s->Object([&](std::string const& f3) {
                if (f3 != "value") return s->SkipValue();
                if (s->Peek('"') && fact) {  // (codes, scientific names)
                  s->String(&tmp);
                  e->facts.push_back({property, tmp});
                  return;
                }
                if (!s->Peek('{')) return s->SkipValue();
                std::string text, language;
                s->Object([&](std::string const& f4) {
                  if (f4 == "id") {
                    s->String(&tmp);
                    if (fact) e->facts.push_back({property, tmp});
                    if (values == NULL) return;
                    values->push_back(tmp);
                    if (values != &e->instance_of) return;
                    for (const char* q : kSkipClasses)
                      if (tmp == q) e->skip_class = true;
                  } else if (f4 == "time" && fact) {  // "+1952-03-11T00:00:00Z"
                    s->String(&tmp);
                    size_t at = 1, end = tmp.find('-', 1);
                    if (tmp.size() > 1 && tmp[0] == '+' && end != std::string::npos)
                      e->facts.push_back({property, tmp.substr(at, end - at)});
                  } else if (f4 == "text" && fact) {
                    s->String(&text);
                  } else if (f4 == "language" && fact) {
                    s->String(&language);
                  } else {
                    s->SkipValue();
                  }
                });
                // ("en", "en-gb", "en-us"...)
                if (!text.empty() && language.compare(0, 2, "en") == 0 &&
                    (language.size() == 2 || language[2] == '-'))
                  e->facts.push_back({property, text});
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
  bool classes = false, items = false;
  for (int i = 1; i < argc; ++i) {
    if (!strcmp(argv[i], "-s") && i + 1 < argc) {
      min_sitelinks = atoi(argv[++i]);
    } else if (!strcmp(argv[i], "-c")) {
      classes = true;
    } else if (!strcmp(argv[i], "-i")) {
      classes = items = true;
    } else {
      fprintf(stderr,
              "usage: bzcat latest-all.json.bz2 | %s [-s min_sitelinks] [-c]\n"
              "  prints count<TAB>name for English labels and aliases\n"
              "  -s n  only items with at least n Wikipedia articles "
              "(default 1)\n"
              "  -c    print classes and what items are instead (see above)\n"
              "  -i    print classes and items with more facts (see above)\n",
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
    e.want_facts = items;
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
      // The tree of life, every taxon of it: "T<TAB>Qid<TAB>parent taxa".
      bool common_name = false;
      if (items) {
        std::vector<std::string> parents;
        for (auto const& f : e.facts) {
          if (f.first == "P171") parents.push_back(f.second);
          if (f.first == "P1843") common_name = true;
        }
        if (!parents.empty())
          printf("T\t%s\t%s\n", e.id.c_str(), join(parents, ',').c_str());
      }
      // (With -i, classes are printed whatever their articles, as their
      // names make qualifiers: "grass-type Pokémon" has no article; and so
      // are living things with an English name, the "lesser grison" too.)
      const bool is_class = items && (!e.subclass_of.empty() || common_name);
      if ((e.sitelinks < min_sitelinks && !is_class) ||
          (!items && e.instance_of.empty() && e.occupation.empty()))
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
      if (items) {
        auto clean = [](std::string const& x) {
          std::string out;
          for (char c : x)
            out += (c == '\t' || c == '\n' || c == '|' || c == ';' || c == ',' || c == ':')
                       ? ' ' : c;
          return out;
        };
        std::string facts;
        for (size_t i = 0; i < e.facts.size(); ++i) {
          if (i == 0 || e.facts[i].first != e.facts[i - 1].first) {
            if (!facts.empty()) facts += ';';
            facts += e.facts[i].first + ':';
          } else {
            facts += ',';
          }
          facts += clean(e.facts[i].second);
        }
        printf("I\t%s\t%d\t%s\t%s\t%s\n", e.id.c_str(), e.sitelinks,
               clean(e.description).c_str(), join(names, '|').c_str(), facts.c_str());
      } else {
        printf("I\t%s\t%d\t%s\t%s\t%s\n", e.id.c_str(), e.sitelinks,
               join(e.instance_of, ',').c_str(), join(e.occupation, ',').c_str(),
               join(names, '|').c_str());
      }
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
