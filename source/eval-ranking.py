#!/usr/bin/env python3
"""Measures how well find-expr ranks known puzzle answers.

For each answer (e.g. from past MIT Mystery Hunts), builds queries like the
ones solvers run, and records where the answer ranks among find-expr's
results:

  partial   word lengths with ~40% of letters revealed: "s__ t_ s_y"
  anagram   the letters plus the word lengths: <aeksstoy>&"_{3} _{2} _{3}"
  letters   ~70% of letters in order, word breaks unknown: s_a_o__y
  scramble  the letters alone, word breaks unknown: <aeksstoy>
  segment   all the letters in order, word breaks unknown: seatosky

Answers are grouped by how the index knows them: single words, phrases it
contains whole ("seen"), and phrases it can only build by splicing shorter
phrases together ("novel") -- the hard case for ranking.

  python3 eval-ranking.py --find-expr build/find-expr --index wiki.index \\
      mh_answers/mystery*.txt

Answer files have one answer per line; anything after a comma or tab is
ignored (the format of github.com/dgulotta/mh_answers).

With --cases FILE, runs real queries instead: one "answer<TAB>query<TAB>
source" line per case, e.g. the letters a solver actually extracted.
"""

import argparse
import collections
import os
import random
import re
import subprocess
import sys
import unicodedata
from concurrent.futures import ThreadPoolExecutor


def normalize(text):
    text = unicodedata.normalize("NFKD", text)
    text = "".join(c for c in text if not unicodedata.combining(c))
    text = text.lower().replace("'", "").replace("’", "")
    return " ".join(re.findall(r"[a-z0-9]+", text))


def load_answers(paths, min_letters=4, max_letters=24):
    answers = set()
    for path in paths:
        for line in open(path, encoding="utf-8", errors="replace"):
            fields = re.split(r"[,\t]", line.rstrip("\n"))
            if len(fields) > 1 and fields[-1].strip() not in (
                    "Puzzle", "Meta", "Capstone", "Clue", "Quest"):
                continue
            answer = normalize(fields[0].replace("/", " "))
            letters = answer.replace(" ", "")
            if (min_letters <= len(letters) <= max_letters and
                    answer.count(" ") <= max(5, (max_letters - 4) // 4)):
                answers.add(answer)
    return sorted(answers)


def partial_query(answer, rng, reveal=0.4):
    out = []
    for c in answer:
        if c == " ":
            out.append(" ")
        else:
            out.append(c if rng.random() < reveal else "_")
    return '"%s"' % "".join(out)


def anagram_query(answer):
    letters = "".join(sorted(answer.replace(" ", "")))
    lengths = " ".join("_{%d}" % len(w) for w in answer.split())
    return '<%s>&"%s"' % (letters, lengths)


def letters_query(answer, rng, reveal=0.7):
    # Extracted letters in order, some missing, word breaks unknown.
    return "".join(c if rng.random() < reveal else "_"
                   for c in answer.replace(" ", ""))


def scramble_query(answer):
    # Letters to anagram, word breaks unknown.
    return "<%s>" % "".join(sorted(answer.replace(" ", "")))


def segment_query(answer):
    # All the extracted letters, word breaks unknown (the most common final
    # step in Mystery Hunt solutions: e.g. BOARTHORAX -> "boar thorax").
    return answer.replace(" ", "")


QUERY_TYPES = ("partial", "anagram", "letters", "scramble", "segment")


def make_queries(answer, types):
    rng = random.Random(answer)  # same queries whatever the sample
    queries = {
        "partial": partial_query(answer, rng),
        "anagram": anagram_query(answer),
        "letters": letters_query(answer, rng),
        "scramble": scramble_query(answer),
        "segment": segment_query(answer),
    }
    return [(t, queries[t]) for t in types]


def run(args, query, nodes, extra_env=None):
    env = dict(os.environ, NUTRIMATIC_MAX_NODES=str(nodes))
    env.update(extra_env or {})
    proc = subprocess.run([args.find_expr, args.index, query],
                          capture_output=True, text=True, env=env)
    results = []
    for line in proc.stdout.splitlines():
        if line.startswith("#"):
            continue
        score, _, text = line.partition(" ")
        results.append((float(score), text))
    return results


def rank_of(answer, results, ignore_spaces=False):
    if not ignore_spaces:
        for i, (_, text) in enumerate(results):
            if text == answer:
                return i + 1
        return None
    # Rank among distinct letter strings: "tow rope" finds "towrope", and
    # "cowrote" after "co wrote" doesn't count as another result.
    want = answer.replace(" ", "")
    seen = set()
    for _, text in results:
        letters = text.replace(" ", "")
        if letters == want:
            return len(seen) + 1
        seen.add(letters)
    return None


def classify(args, answer):
    if " " not in answer:
        return "word"
    # A phrase the index contains whole has a real count (>= 1); spliced
    # phrases get the restart penalty and score far below 1.
    results = run(args, '"%s"' % answer, 2000, {"NUTRIMATIC_SPLICE": "root"})
    for score, text in results:
        if text == answer:
            return "seen" if score >= 1 else "novel"
    return "novel"


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--find-expr", required=True)
    parser.add_argument("--index", required=True)
    parser.add_argument("--sample", type=int, default=600)
    parser.add_argument("--seed", type=int, default=1)
    parser.add_argument("--nodes", type=int, default=1000000)
    parser.add_argument("--jobs", type=int, default=os.cpu_count())
    parser.add_argument("--details", help="write per-query ranks to this TSV")
    parser.add_argument("--types", default=",".join(QUERY_TYPES),
                        help="query types: " + ", ".join(QUERY_TYPES))
    parser.add_argument("--cases",
                        help="TSV of real cases (answer, query, ...) to run "
                             "instead of generating queries from answers")
    parser.add_argument("--ignore-spaces", action="store_true",
                        help="count a result with the answer's letters as a "
                             "hit, whatever its word breaks (as when hunt "
                             "answers are entered without spaces)")
    parser.add_argument("--min-letters", type=int, default=4)
    parser.add_argument("--max-letters", type=int, default=24,
                        help="answers with more or fewer letters are skipped")
    parser.add_argument("answers", nargs="*")
    args = parser.parse_args()

    if args.cases:
        cases = collections.defaultdict(list)
        for line in open(args.cases, encoding="utf-8"):
            if line.startswith("#") or not line.strip():
                continue
            fields = line.rstrip("\n").split("\t")
            cases[normalize(fields[0])].append(("real", fields[1]))
        answers = sorted(cases)
        types = ["real"]
    else:
        answers = load_answers(args.answers, args.min_letters,
                               args.max_letters)
        rng = random.Random(args.seed)
        if args.sample and args.sample < len(answers):
            answers = rng.sample(answers, args.sample)
        types = args.types.split(",")

    def evaluate(answer):
        kind = classify(args, answer)
        queries = cases[answer] if args.cases else make_queries(answer, types)
        out = []
        for qtype, query in queries:
            out.append((answer, kind, qtype, query,
                        rank_of(answer, run(args, query, args.nodes),
                                args.ignore_spaces)))
        return out

    with ThreadPoolExecutor(args.jobs) as pool:
        rows = [r for rs in pool.map(evaluate, answers) for r in rs]

    if args.details:
        with open(args.details, "w") as f:
            for answer, kind, qtype, query, rank in rows:
                f.write(f"{answer}\t{kind}\t{qtype}\t{query}\t{rank or ''}\n")

    groups = collections.defaultdict(list)
    for _, kind, qtype, _, rank in rows:
        groups[(qtype, kind)].append(rank)
        groups[(qtype, "all")].append(rank)

    print(f"{len(answers)} answers, {args.nodes} node limit\n")
    print(f"{'query':8} {'answers':8} {'n':>5} {'found':>6} {'top1':>6} "
          f"{'top10':>6} {'top100':>6} {'MRR':>6}")
    for qtype in types:
        for kind in ("word", "seen", "novel", "all"):
            ranks = groups[(qtype, kind)]
            if not ranks:
                continue
            n = len(ranks)
            pct = lambda k: 100.0 * sum(1 for r in ranks if r and r <= k) / n
            mrr = sum(1.0 / r for r in ranks if r) / n
            print(f"{qtype:8} {kind:8} {n:5d} {pct(10**9):5.1f}% {pct(1):5.1f}% "
                  f"{pct(10):5.1f}% {pct(100):5.1f}% {mrr:6.3f}")


if __name__ == "__main__":
    main()
