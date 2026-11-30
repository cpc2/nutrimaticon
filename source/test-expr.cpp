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

  TestIndex(  // in an anagram
      "\"<(@color)s>\" ",
      "sred ",
      "redss ");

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

  // Lists made from pronunciations (pron.txt).
  {
    FILE* fp = fopen("pron.txt", "w");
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
      "kit ");  // not in pron.txt

  TestParseFails("@rhymes:qqq");  // no pronunciation
  TestParseFails("@foo:bar");
  remove("pron.txt");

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
