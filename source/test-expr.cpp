#include "index.h"
#include "search.h"
#include "expr-lazy.h"
#include "normalize.h"
#include "word-list.h"

#include <algorithm>
#include <string>
#include <vector>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Builds a tiny index containing yes and no, and checks that searching it
// for expr finds yes (or nothing, if yes is NULL) and not no. With reversed,
// does the same with a reversed index and the reversed pattern; with
// context, with context splicing on (as find-expr runs); with lookahead,
// with the lookahead for long patterns on (which holds results back).
static void TestIndexDirection(const char *expr, const char *yes,
                               const char *no, bool reversed,
                               bool context, bool lookahead = false) {
  // Write index

  FILE *fp = fopen("test-expr.index", "wb");
  if (fp == NULL) {
    fprintf(stderr, "FAIL: can't write test-expr.index\n");
    exit(1);
  }

  IndexWriter writer(fp);
  std::vector<std::string> str;
  if (yes != NULL) str.push_back(yes);
  if (no != NULL) str.push_back(no);
  if (reversed) for (std::string& s : str) s = ReverseNormalized(s);
  std::sort(str.begin(), str.end());
  for (size_t i = 0; i < str.size(); ++i) writer.next(str[i].c_str(), 0, 1);
  writer.next(NULL, 0, 0);
  fclose(fp);

  // Parse expression (a final space means "followed by a word break")

  std::string pattern(expr);
  bool trailing_space = !pattern.empty() && pattern.back() == ' ';
  if (trailing_space) pattern.pop_back();

  LazyExprFilter filter;
  const char *p = filter.Parse(pattern.c_str(), trailing_space);
  if (p == NULL || *p != '\0') {
    fprintf(stderr, "FAIL: can't parse \"%s\"\n", p ? p : expr);
    exit(1);
  }
  filter.SetReversed(reversed);
  const char* dir = reversed ? "reversed" : "forward";

  // Read index

  fp = fopen("test-expr.index", "rb");
  if (fp == NULL) {
    fprintf(stderr, "FAIL: can't open test-expr.index\n");
    exit(1);
  }

  IndexReader reader(fp);
  SearchDriver sd(&reader, &filter, filter.start(), 1e-6);
  if (context) sd.set_context_splicing(1e-2, 3);
  if (lookahead) sd.set_lookahead(0.2, filter.MinLetters());
  // (Splicing makes the search endless, and the lookahead holds results
  // until the search stops, so stop it as find-expr's node limit would.)
  long steps = 0;
  auto next = [&]() { while (!sd.step()) if (++steps == 100000) sd.finish(); };
  next();

  // Verify results

  std::string found;
  if (sd.text != NULL) {
    found = sd.text;
    if (reversed) found = ReverseNormalized(found);
  }

  if (sd.text == NULL && yes == NULL) {
    // ok
  } else if (sd.text == NULL) {
    fprintf(stderr, "FAIL: [%s] %s -> NULL (expected \"%s\")\n", expr, dir,
            yes);
    exit(1);
  } else if (yes == NULL) {
    fprintf(stderr, "FAIL: [%s] %s -> \"%s\" (expected NULL)\n", expr, dir,
            found.c_str());
    exit(1);
  } else if (found != yes) {
    fprintf(stderr, "FAIL: [%s] %s -> \"%s\" (expected \"%s\")\n", expr, dir,
            found.c_str(), yes);
    exit(1);
  } else {
    double score = sd.score;
    next();
    if (sd.text != NULL && sd.score >= score) {
      fprintf(stderr, "FAIL: [%s] %s -> \"%s\" (extra)\n", expr, dir, sd.text);
      exit(1);
    }
  }

  fclose(fp);
  remove("test-expr.index");
}

static void TestIndex(const char *expr, const char *yes, const char *no) {
  for (bool context : {false, true}) {
    TestIndexDirection(expr, yes, no, false, context);
    TestIndexDirection(expr, yes, no, true, context);
  }
  TestIndexDirection(expr, yes, no, false, false, true);
  TestIndexDirection(expr, yes, no, true, false, true);
}

static void TestMinLetters(const char* expr, int want) {
  LazyExprFilter filter;
  const char *p = filter.Parse(expr, true);
  if (p == NULL || *p != '\0') {
    fprintf(stderr, "FAIL: can't parse \"%s\"\n", expr);
    exit(1);
  }
  if (filter.MinLetters() != want) {
    fprintf(stderr, "FAIL: [%s] min letters %d (expected %d)\n", expr,
            filter.MinLetters(), want);
    exit(1);
  }
}

static void WriteList(const char* name, std::vector<const char*> words) {
  std::vector<std::vector<uint8_t>> entries;
  for (const char* w : words) {
    entries.emplace_back();
    for (const char* c = w; *c; ++c) entries.back().push_back(WordList::Slot(*c));
  }
  std::string error;
  if (!WordList::Write(entries, std::string(name) + ".list", &error)) {
    fprintf(stderr, "FAIL: %s\n", error.c_str());
    exit(1);
  }
}

static void TestParseFails(const char* expr) {
  LazyExprFilter filter;
  const char *p = filter.Parse(expr, false);
  if (p != NULL && *p == '\0') {
    fprintf(stderr, "FAIL: [%s] parsed (expected an error)\n", expr);
    exit(1);
  }
}

// Checks which list entries a match is made of: `want` is the first way
// found, as "list=entry" with commas between ("" if there should be none).
static void TestExplain(const char* expr, const char* text, const char* want) {
  LazyExprFilter filter;
  std::vector<LazyExprFilter::Parts> ways = filter.Explain(expr, text, 3);
  std::string got;
  if (!ways.empty()) {
    for (auto const& part : ways[0])
      got += (got.empty() ? "" : ",") + part.first + "=" + part.second;
  }
  if (got != want) {
    fprintf(stderr, "FAIL: explain [%s] \"%s\" -> \"%s\" (expected \"%s\")\n",
            expr, text, got.c_str(), want);
    exit(1);
  }
}

static void TestNormalize(const char* in, const char* want) {
  std::string got = NormalizeText(in, strlen(in));
  if (got != want) {
    fprintf(stderr, "FAIL: normalize \"%s\" -> \"%s\" (expected \"%s\")\n",
            in, got.c_str(), want);
    exit(1);
  }
}

int main(int argc, char *argv[]) {
  TestNormalize("Hello, World!", "hello world ");
  TestNormalize("  Pok\u00e9mon  Beyonc\u00e9 ", "pokemon beyonce ");
  TestNormalize("Stra\u00dfe \u00c6sir na\u00efve", "strasse aesir naive ");
  TestNormalize("Jack's rock \u2019n\u2019 roll", "jacks rock n roll ");
  TestNormalize("e\u0301tude", "etude ");  // decomposed accent
  TestNormalize("\u0141\u00f3d\u017a \u00deor", "lodz thor ");
  TestNormalize("Coca-Cola\u2122 \u00bd", "coca cola ");
  TestNormalize("\u041c\u043e\u0441\u043a\u0432\u0430 x\xff\xfe" "9",
                "x 9 ");  // other scripts and invalid UTF-8
  TestNormalize("", "");
  TestNormalize("--", "");

  TestIndex(
      "foo&bar",
      NULL,
      " ");

  TestIndex(
      "\"(((((m?o)?c)?h)?i)t?)_(h(a(t(o(ry?)?)?)?)?)?&_{5,}\" ",
      "chitchat ",
      "itch ");

  TestIndex(
      "(\"<(-may)?(-sit)?(tit)?(ble)?(com)?(iks)?(ial)?(im-b)?(-mon)?>\"&_{18}) ",
      "mayim bialiks sitcom ",
      "mayim bialiks common ");

  TestIndex(
      "([aehimnprsw]*&_*a_*&_*e_*&_*h_*&_*i_*&_*m_*&_*n_*&_*p_*&_*r_*&_*s_*&_*w_*) ",
      "new hampshire ",
      "minesweeper ship ");

  TestIndex(
      "<eelqsuuu> ",
      "equuleus ",
      "equus ");

  TestIndex(
      "(c?h?a?r?m?&____)(e?l?t?o?n?&____)(c?h?e?s?t?&____)(o?n?e?&__) ",
      "charlton heston ",
      "charmton heston ");

  TestIndex(
      "(<(cerb)?(ecto)?(lonm)?(ddog)?(fblo)?(iero)?(skey)?(ells)?(dwhi)?(atra)?(subj)?(odan)?(thel)?>&_{24}) ",
      "subject of blood and whiskey ",
      "subject of blood and whisubj ");

  TestIndex(
      "\"<(cs)(dy)(er)(i)(mo)(n)(th)(__?)>\" ",
      "thermodynamics ",
      "thermodyanmics ");

  TestIndex(
      "(<waterhegm>&_*w_*a_*t_*e_*r_*) ",
      "wheat germ ",
      "merge what ");

  TestIndex(
      "<het><ral><seg><tan><rut><bla><oody><afl><ndi><cin><awe><ter> ",
      "the largest natural body of land in ice water ",
      "the largest natural body of water in iceland ");

  // Anagrams are exact: parts are used exactly once each, even when they
  // could overlap (the old FST construction got some of these wrong).
  TestIndex(
      "\"<(ab)_>\" ",
      "xab ",
      "abab ");

  TestIndex(  // the old engine matched "ramage" here
      "\"<(ag)(m)(ra)__>\" ",
      "anagram ",
      "ramage ");

  TestIndex(  // ...and "aaab" here
      "\"<(a)(aa)(b)(ab)>\" ",
      "aaabab ",
      "aaab ");

  // Long anagrams are built lazily, so they don't blow up.
  TestIndex(
      "<packmyboxwithfivedozenliquorjugs> ",
      "pack my box with five dozen liquor jugs ",
      "pack my box with five dozen liquor jug ");

  TestIndex(
      "<abcdefghijklmnopqrstuvwxyz>&\"_* _* _* _* _* _* _* _*\" ",
      "mr jock tv quiz phd bags few lynx ",
      "mr jock tv quiz phd bags fewer lynx ");

  // Patterns constrained at the end (searched backward when a reversed
  // index is available).
  TestIndex(
      "_*ology ",
      "biology ",
      "biologic ");

  TestIndex(
      "\"_* _*ing\" ",
      "there being ",
      "there beings ");

  // Pattern words: inside =...=, the same letter is always the same letter
  // and different letters are different letters.
  TestIndex(
      "\"=abccba=\" ",
      "redder ",
      "mammam ");  // a and c would both be m

  TestIndex(
      "\"=abcdb=\" ",
      "union ",
      "eerie ");  // a and b would both be e

  TestIndex(
      "\"=abcd= =dcba=\" ",
      "evil live ",
      "evil love ");

  TestIndex(  // with a literal letter and an enumeration
      "\"=ab=x=ba=\"&_{5} ",
      "sexes ",
      "eexee ");

  TestIndex(  // inside an anagram: "=aa=" is a doubled letter
      "\"<=aa=pl>\" ",
      "pool ",
      "plop ");

  TestIndex(  // shared across blocks, unquoted (spaces anywhere)
      "=ab= =ba= ",
      "no on ",
      "no no ");

  TestIndex(  // with a class: three different vowels
      "\"=abc=\"&V+ ",
      "eau ",
      "eae ");

  // Qat-style operators. Misprints: exactly one letter wrong, or at most one.
  TestIndex(
      "`bonge ",
      "binge ",
      "bonge ");

  TestIndex(
      "?`bonge ",
      "bodge ",
      "badge ");  // two letters wrong

  TestIndex(  // with a wildcard; the misprint applies up to the &
      "`str_ng&_{6} ",
      "spring ",
      "string ");

  // Containers (A%B: B inside A, not at either end) and deletions (A\B).
  TestIndex(
      "\"sped%top\" ",
      "stopped ",
      "topsped ");

  TestIndex(
      "\"sped%top\" ",
      "stopped ",
      "spedtop ");

  TestIndex(
      "\"(cat|dog)%(o|u)\" ",
      "coat ",
      "cato ");

  TestIndex(  // unquoted: spaces can go anywhere, as usual
      "sped%top ",
      "stop ped ",
      "sped ");

  TestIndex(
      "\"brain\\b\" ",
      "rain ",
      "brain ");

  TestIndex(  // anywhere: the start, the middle or the end
      "\"brain\\(b|i|n)\"&_{4} ",
      "bran ",
      "bain ");

  TestIndex(
      "\"cart\\_\" ",
      "car ",
      "ca ");

  TestIndex(  // with a length: 3:(the result), and a longer deletion
      "3:\"planet\\(an|lan)\" ",
      "pet ",
      "plet ");

  TestIndex(  // nested: "stopped" without "pp"
      "\"(sped%top)\\pp\" ",
      "stoed ",
      "stopped ");

  TestParseFails("{X:_+}%a");
  TestParseFails("a%{X:_+}");
  TestParseFails("\"=ab=\"\\a");
  TestParseFails("abc%");
  TestParseFails("\\abc");

  TestIndex(  // not
      "!_*s&_{4} ",
      "cart ",
      "cars ");

  TestIndex(  // not, quoted: no word breaks allowed inside
      "\"!_*s\"&_{4} ",
      "cart ",
      "cars ");

  TestIndex(  // reversed
      "~stop ",
      "pots ",
      "stop ");

  TestIndex(  // reversed, with a pattern word
      "~\"=abcd=\"&p_* ",
      "pots ",
      "poop ");

  TestIndex(  // length
      "5:p_*a ",
      "pizza ",
      "papaya ");

  TestIndex(  // length: at most
      "-4:_*s ",
      "cats ",
      "horses ");

  TestIndex(
      "4:\"_* _*\" ",
      "ab cd ",
      "abc de ");

  TestIndex(  // slash: anagram
      "/triangle ",
      "integral ",
      "triangles ");

  TestIndex(  // slash: made from these letters
      "_*/rpoyesdif&_{7} ",
      "periods ",
      "parodies ");

  TestIndex(  // made from these letters, with a fixed start
      "7-:p_*/rpoyesdif ",
      "perfidy ",
      "pride ");

  // Word lists: "@name" is one whole entry of name.list.
  WriteList("color", {"red", "green", "navy blue", "blue"});
  WriteList("thing", {"car", "big house", "sky"});

  TestIndex(
      "\"@color @thing\" ",
      "red car ",
      "red cars ");

  TestIndex(  // entries can have spaces
      "@thing ",
      "big house ",
      "big ");

  TestIndex(
      "\"@color\"&_{4} ",
      "blue ",
      "green ");

  TestIndex(  // with the Qat-style operators
      "~@thing ",
      "rac ",
      "car ");

  TestIndex(
      "`@thing ",
      "cat ",
      "car ");

  TestIndex(
      "!@color&\"_{3}\" ",
      "sky ",
      "red ");

  TestIndex(  // in an anagram, in parentheses: a whole entry
      "\"<(@color)s>\" ",
      "sred ",
      "redss ");

  // "@@name" in an anagram is the letters of an entry, which go anywhere
  // among the other parts.
  TestIndex(
      "\"<@@color>\" ",
      "der ",
      "ders ");

  TestIndex(  // (the entry's spaces don't count)
      "\"<@@color>\" ",
      "yvanbleu ",
      "yvanble ");

  TestIndex(  // unquoted, with spaces anywhere
      "<@@thing> ",
      "ho use gib ",
      "ho use gi ");

  TestIndex(
      "\"/@@color\" ",
      "eulb ",
      "eul ");

  TestIndex(  // with another letter
      "\"<s@@color>\" ",
      "ders ",
      "der ");

  TestIndex(
      "\"<s@@color>\" ",
      "drse ",
      "drxe ");

  TestIndex(  // with an unknown letter
      "\"<_@@color>\" ",
      "dxer ",
      "der ");

  TestIndex(  // with a chunk, which stays whole
      "\"<(xy)@@thing>\" ",
      "cxyar ",
      "cxayr ");

  TestIndex(  // with optional parts
      "\"<s?@@color>\" ",
      "der ",
      "derss ");

  TestIndex(  // with a whole entry of another list
      "\"<@@color@thing>\" ",
      "dcarer ",
      "dcraer ");

  TestIndex(  // with letters left out
      "\"<@@color-1>\" ",
      "nerg ",
      "neerg ");

  TestIndex(
      "\"<@@color-2>\" ",
      "ub ",
      "geer ");

  TestIndex(  // one letter changed
      "\"<_@@color-1>\" ",
      "xulb ",
      "xyulb ");

  TestIndex(  // made from an entry's letters, as p/letters
      "\"_{3}/@@thing\" ",
      "hub ",
      "hubs ");

  TestIndex(
      "\"g_*/@@color\" ",
      "gene ",
      "genes ");

  TestIndex(  // with the other operators
      "\"<@@color>\"&!@color ",
      "der ",
      "red ");

  TestIndex(
      "\"<@@color>ish\" ",
      "derish ",
      "derish ");

  TestIndex(
      "\"`<@@color>\"&_{3} ",
      "dxr ",
      "der ");

  TestIndex(  // in a pattern word: a color's letters and one more, twice
      "\"=<a@@color>a=\" ",
      "drxex ",
      "drxey ");

  TestIndex(  // in a group
      "\"{X:<@@color>}{X}\" ",
      "derder ",
      "derred ");

  TestMinLetters("<@@color>", 3);
  TestMinLetters("<s@@color>", 4);
  TestMinLetters("<@@color-1>", 2);
  TestMinLetters("<@@color@thing>", 4);  // (a whole entry counts as 1)
  TestMinLetters("_*/@@color", 0);

  TestParseFails("<@@color?>");
  TestParseFails("<@@color*>");
  TestParseFails("<@@color{2}>");
  TestParseFails("<@@color-0>");
  TestParseFails("<@@color-9>");  // no entry has that many letters to spare
  TestParseFails("<@@nosuchlist>");
  TestParseFails("<@@color@@thing>");  // (one loose list)

  // Which entries a match is made of.
  TestExplain("\"@color @thing\"", "red car", "@color=red,@thing=car");
  // (A list under "!" isn't what a match is made of.)
  TestExplain("\"@color _+\"&!\"@thing _+\"", "red sky", "@color=red");
  TestExplain("@color@thing", "navy blue sky", "@color=navy blue,@thing=sky");
  TestExplain("<@color@thing>", "big housered", "@color=red,@thing=big house");
  TestExplain("\"<@@color>\"", "der", "@@color=red");
  TestExplain("\"<@@color>\"", "yvanbleu", "@@color=navy blue");
  TestExplain("\"<s@@color>\"", "ders", "@@color=red");
  TestExplain("\"<@@color-1>\"", "nerg", "@@color=green");
  TestExplain("\"<@@color@thing>\"", "dcarer", "@@color=red,@thing=car");
  TestExplain("\"{X:@color}{X}\"", "redred", "@color=red");
  TestExplain("\"@color @thing\"", "red cars", "");
  TestExplain("\"_*\"", "red car", "");
  TestParseFails("a/@@color-1");

  // Groups: {X:pattern} captures, {X} repeats it.
  TestIndex(
      "\"{X:_+} {X}\" ",
      "bora bora ",
      "bora bara ");

  TestIndex(
      "\"{X:___}{X}\" ",
      "murmur ",
      "murmor ");

  TestIndex(  // nested repeats
      "\"{X:_+}{Y:_+}{Y}{X}\"&_{4} ",
      "abba ",
      "abab ");

  TestIndex(  // used before it's defined
      "\"{X}a{X:b_}\" ",
      "bcabc ",
      "bcabd ");

  TestIndex(  // captured by whichever occurrence comes first
      "\"({X:a_}|q){X}\" ",
      "qab ",
      "qcd ");

  TestIndex(  // with &
      "\"{X:_+} {X}\"&_{6} ",
      "bye bye ",
      "bora bora ");

  TestIndex(  // reversed
      "~\"{X:ab_}{X}\" ",
      "cbacba ",
      "abcabc ");

  TestIndex(  // unquoted: spaces anywhere around
      "{X:_+}{X} ",
      "bora bora ",
      "bora bara ");

  TestIndex(  // quantifiers still work next to groups
      "\"{X:a{2}}b{X}\" ",
      "aabaa ",
      "aaba ");

  TestIndex(  // a reversed occurrence
      "\"{X:___}{~X}\" ",
      "redder ",
      "redred ");

  TestIndex(  // the same, with ~
      "\"{X:___+}(~{X})\" ",
      "drawward ",
      "references ");

  TestIndex(  // reversed occurrence first
      "\"{~X}{X:ab_}\" ",
      "cbaabc ",
      "abcabc ");

  TestIndex(  // whole pattern reversed too
      "~\"{X:ab_}{~X}\" ",
      "abccba ",
      "cbacba ");

  TestIndex(  // a misprinted occurrence: one letter changed
      "\"{X:_+} {`X}\" ",
      "tick tock ",
      "tick tick ");

  TestIndex(  // not two
      "\"{X:_+} {`X}\" ",
      "zig zag ",
      "tick tops ");

  TestIndex(  // the same, with `
      "\"{X:_+} (`{X})\" ",
      "ping pong ",
      "ping ping ");

  TestIndex(  // unquoted
      "{X:_+}(`{X}) ",
      "ping pong ",
      "ping ping ");

  TestIndex(  // misprinted occurrence first: the group still fits its pattern
      "\"{`X}{X:a_}\" ",
      "bbab ",
      "bbcb ");

  TestIndex(  // the others still agree when the misprint is read first
      "\"{~X}_*{X:_}{`X}\" ",
      "aac ",
      "abc ");

  TestIndex(  // misprinted and reversed
      "\"{X:___}{~`X}\" ",
      "abcdba ",
      "abccba ");

  TestIndex(  // at most one letter changed
      "\"{X:___} (?`{X})\" ",
      "cat cot ",
      "cat dog ");
  TestIndex(
      "\"{X:___} (?`{X})\" ",
      "cat cat ",
      "cat dog ");

  TestParseFails("{X}");              // never defined
  TestParseFails("{X:a}{`X}{`X}");    // misprinted twice
  TestParseFails("{~X:a}{X}");        // defined reversed
  TestParseFails("{X:a}{X:b}");       // defined twice
  TestParseFails("{X:a}b&{X}c");      // on both sides of &
  TestParseFails("<{X:a}{X}>");       // in two anagram parts
  TestParseFails("`{X:ab}{X}");       // misprinted
  TestParseFails("=ab={X:a}{X}");     // with pattern words
  TestParseFails("{X:{Y:a}}{X}{Y}");  // a group inside a group

  // Lists made from pronunciations (pron.dict).
  {
    FILE* fp = fopen("pron.dict", "w");
    fputs("cat K AE1 T\nhat HH AE1 T\ndog D AO1 G\nknight N AY1 T\n"
          "night N AY1 T\ndot D AA1 T\nkitten K IH1 T AH0 N\n", fp);
    fclose(fp);
  }
  TestIndex(
      "@rhymes:cat ",
      "hat ",
      "dog ");

  TestIndex(  // the word itself isn't included
      "@sounds:knight ",
      "night ",
      "knight ");

  TestIndex(
      "\"@syl:2\"|\"@syl:1\"&d_* ",
      "kitten ",
      "kit ");  // not in pron.dict

  TestParseFails("@rhymes:qqq");  // no pronunciation
  TestParseFails("@foo:bar");
  remove("pron.dict");

  // The most used entries (^N): by everyday frequency (freq.tsv), or in
  // the list's own order (NAME.order).
  {
    FILE* fp = fopen("freq.tsv", "w");
    fputs("blue\t600\nnavy\t300\nred\t500\ngreen\t400\n", fp);
    fclose(fp);
    fp = fopen("thing.order", "w");
    fputs("sky\ncar\n", fp);
    fclose(fp);
  }
  TestIndex(
      "@color^2 ",
      "red ",
      "green ");
  TestIndex(  // "navy blue" counts as navy, less a bit for the second word
      "\"@color^3\"&\"_+ _+\" ",
      NULL,
      "navy blue ");
  TestIndex(
      "\"@color^4\"&\"_+ _+\" ",
      "navy blue ",
      "red ");
  TestIndex(
      "@thing^1 ",
      "sky ",
      "car ");
  remove("freq.tsv");
  remove("thing.order");

  // Limits on results per capture of a group ({X:...}^N), and what a
  // group captures.
  {
    LazyExprFilter filter;
    const char* p = filter.Parse("\"{F:_+}^3 _+\"", true);
    std::vector<std::pair<char, int>> limits = filter.GroupLimits();
    if (p == NULL || *p != '\0' || limits.size() != 1 || limits[0].first != 'F' ||
        limits[0].second != 3) {
      fprintf(stderr, "FAIL: {F:_+}^3 limit not parsed\n");
      exit(1);
    }
    LazyExprFilter capturer;
    capturer.SetListDirectory(".");
    struct { const char* expr; const char* text; char group; const char* want; } cases[] = {
        {"\"{F:_+}^3 _+\"", "anna lopez", 'F', "anna"},
        {"\"_+ {L:_+}\"", "anna lopez", 'L', "lopez"},
        {"\"_+ {A:@color}^2(man|son)\"", "gary redman", 'A', "red"},
        {"{A:_+} {B:_+}", "x y", 'C', ""},
        {"\"{X:_+}^2 {X}\"", "bye bye", 'X', "bye"},  // (used again)
        {"\"{X:_+} {~X}\"", "ab ba", 'X', "ab"},
    };
    for (auto const& c : cases) {
      const std::string got = capturer.Capture(c.expr, c.text, c.group);
      if (got != c.want) {
        fprintf(stderr, "FAIL: %s captures \"%s\" in \"%s\", want \"%s\"\n",
                c.expr, got.c_str(), c.text, c.want);
        exit(1);
      }
    }
  }
  TestParseFails("{X:_+}^0 {X}");
  TestParseFails("{X:_+}^ {X}");

  // A list qualified by another: the entries in both.
  WriteList("blue", {"navy blue", "sky", "teal"});
  TestIndex(
      "@color:blue ",
      "navy blue ",
      "red ");
  TestIndex(
      "@thing:blue ",
      "sky ",
      "teal ");
  TestParseFails("@color:nosuchlist");
  TestParseFails("@nosuchlist:blue");
  remove("blue.list");

  // The thesaurus (thesaurus.tsv, sorted).
  {
    FILE* fp = fopen("thesaurus.tsv", "w");
    fputs("kindof:dog\thound\n"
          "kindof:dog\tpoodle\n"
          "kindof:hound\tbeagle\n"
          "opp:big\tsmall\n"
          "opp:small\tbig\n"
          "syn:big\tlarge\n"
          "syn:big\ttoo big\n"
          "syn:bigger\tlarger\n"
          "syn:large\tbig\n", fp);
    fclose(fp);
  }
  TestIndex(
      "@syn:big ",
      "large ",
      "larger ");
  TestIndex(
      "\"@syn:big\" ",
      "too big ",
      "big ");
  TestIndex(
      "@opp:small ",
      "big ",
      "small ");
  TestIndex(  // kinds of kinds
      "@kindof:dog ",
      "beagle ",
      "dog ");
  TestIndex(  // hidden words
      "@in:somesemestermaybe&4:_* ",
      "term ",
      "team ");
  TestIndex(  // across words
      "@in:swindontown&\"__ ___\" ",
      "on tow ",
      "in tow ");
  TestParseFails("@in:a:b");
  TestParseFails("@syn:qqq");    // not in it
  TestParseFails("@syn:a:b");    // one word
  remove("thesaurus.tsv");
  TestParseFails("@syn:big");    // no thesaurus

  TestParseFails("@nosuchlist");
  TestParseFails("@");
  remove("color.list");
  remove("thing.list");

  TestParseFails("!=ab=");     // pattern words can't be negated
  TestParseFails("`=ab=");     // or misprinted
  TestParseFails("5-3:abc");   // empty length range
  TestParseFails("abc/");      // nothing after the slash
  TestParseFails("ab`c");      // prefixes only at the start

  // Lookahead: the fewest letters in a match.
  TestMinLetters("7:_*", 7);
  TestMinLetters("!abc", 0);
  TestMinLetters("`abc", 3);
  TestMinLetters("\"a_b\"", 3);
  TestMinLetters("a b c", 3);
  TestMinLetters("<abc>", 3);
  TestMinLetters("<ab_>&\"__ _\"", 3);
  TestMinLetters("a|bc", 1);
  TestMinLetters("_*", 0);
  TestMinLetters("\"_* _*ing\"", 3);
  TestMinLetters("=abccba=", 6);

  // Results held by the lookahead still come out best first.
  {
    FILE *fp = fopen("test-expr.index", "wb");
    IndexWriter writer(fp);
    const char* phrases[] = {"pa ", "pab ", "pac ", "pad "};
    const int counts[] = {50, 7, 30, 1};
    for (int i = 0; i < 4; ++i) writer.next(phrases[i], 0, counts[i]);
    writer.next(NULL, 0, 0);
    fclose(fp);
    LazyExprFilter filter;
    filter.Parse("pa_|pa", true);
    fp = fopen("test-expr.index", "rb");
    IndexReader reader(fp);
    SearchDriver sd(&reader, &filter, filter.start(), 1e-6);
    sd.set_lookahead(0.2, 3);
    std::string order;
    for (sd.next(); sd.text != NULL; sd.next()) order += sd.text;
    if (order != "pa pac pab pad ") {
      fprintf(stderr, "FAIL: lookahead order \"%s\"\n", order.c_str());
      exit(1);
    }
    fclose(fp);
    remove("test-expr.index");
  }

  return 0;
}
