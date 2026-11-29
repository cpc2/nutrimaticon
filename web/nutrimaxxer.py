#!/usr/bin/env python3
#
# Nutrimaxxer: web interface to Nutrimatic find-expr, as a small standalone
# server (Python standard library only; replaces the old CGI script).
#
#   web/nutrimaxxer.py --find-expr build/find-expr --index wiki-merged.index
#
# then open http://localhost:8080/. The binary and index can also be given
# as $NUTRIMATIC_FIND_EXPR and $NUTRIMATIC_INDEX. Results stream in as
# find-expr finds them, and fill columns left to right.

import argparse
import html
import http.server
import math
import mimetypes
import os
import signal
import socket
import subprocess
import threading
import time
import urllib.parse
from pathlib import Path

try:
  import resource  # not on Windows
except ImportError:
  resource = None

# When find-expr reports searching this many nodes, give up and offer to
# try harder (twice as many).
MAX_COMPUTATION = 1000000

# Results per batch ("more" fetches the next batch)
PER_PAGE = 200

STATIC_DIR = Path(__file__).resolve().parent.parent / "web_static"

#####
# Page templates. Plain HTML with browser default styling: the only CSS
# lays results out in columns, and the only script adds conveniences
# (everything works without it).

HEAD = """<!doctype html>
<html lang="en"><head>
<meta charset="utf-8">
<title>%(title)s</title>
<link rel="icon" type="image/vnd.microsoft.icon" href="/favicon.ico">
<meta name="viewport" content="width=device-width, initial-scale=1">
<meta name="color-scheme" content="light dark">
<style>
body.results { box-sizing: border-box; height: 100vh; margin: 0;
  padding: 8px; display: flex; flex-direction: column; }
#top { flex: none; }
#top form, #top p { margin: 0 0 6px 0; }
#status { color: GrayText; }
#status a { color: LinkText; }
details { margin-bottom: 6px; }
details ul { margin: 4px 0; }
#results { flex: 1; min-height: 0; display: flex; flex-direction: column;
  flex-wrap: wrap; align-content: flex-start; column-gap: 2.5em;
  overflow-x: auto; overflow-y: hidden; }
.r { white-space: nowrap; cursor: copy; line-height: 1.25; }
.r.copied { background: Highlight; color: HighlightText; }
#end { white-space: nowrap; margin-top: 0.5em; }
@media (max-width: 600px) {
  body.results { height: auto; display: block; }
  #results { display: block; overflow: visible; }
}
</style>
<script>
document.addEventListener("DOMContentLoaded", function () {
  var box = document.querySelector("input[name=q]");
  var results = document.getElementById("results");

  // Recent searches, offered as suggestions in the search box.
  var recent = [];
  try { recent = JSON.parse(localStorage.getItem("recent") || "[]"); } catch (e) {}
  var list = document.getElementById("recent");
  recent.forEach(function (q) {
    var o = document.createElement("option"); o.value = q; list.appendChild(o);
  });
  box.form.addEventListener("submit", function () {
    var q = box.value.trim();
    if (!q) return;
    recent = [q].concat(recent.filter(function (r) { return r !== q; })).slice(0, 30);
    try { localStorage.setItem("recent", JSON.stringify(recent)); } catch (e) {}
  });

  // "/" jumps to the search box.
  document.addEventListener("keydown", function (e) {
    if (e.key === "/" && document.activeElement !== box) {
      e.preventDefault(); box.focus(); box.select();
    }
  });

  if (!results) return;

  // The status (count, "more", "try harder") also shows above the results.
  function showStatus() {
    var end = document.getElementById("end");
    document.getElementById("status").innerHTML = end ? end.innerHTML : "";
    // (It comes after the last result, for browsers without scripts.)
    if (end) end.hidden = true;
  }
  showStatus();

  // Columns run sideways, so the mouse wheel scrolls sideways.
  results.addEventListener("wheel", function (e) {
    if (e.deltaY && !e.deltaX && !e.shiftKey &&
        results.scrollWidth > results.clientWidth) {
      results.scrollLeft += e.deltaY;
      e.preventDefault();
    }
  }, { passive: false });

  // Click a result to copy it (selecting text still works as usual).
  results.addEventListener("click", function (e) {
    var r = e.target.closest(".r");
    if (!r || String(window.getSelection())) return;
    function flash() {
      r.classList.add("copied");
      setTimeout(function () { r.classList.remove("copied"); }, 600);
    }
    function fallback() {  // older browsers, or clipboard access refused
      var t = document.createElement("textarea");
      t.value = r.textContent; document.body.appendChild(t); t.select();
      if (document.execCommand("copy")) flash();
      t.remove();
    }
    if (navigator.clipboard) navigator.clipboard.writeText(r.textContent).then(flash, fallback);
    else fallback();
  });

  // "more" adds the next batch to the columns instead of loading a page.
  document.addEventListener("click", function (e) {
    var a = e.target.closest("a.more");
    if (!a) return;
    e.preventDefault();
    document.getElementById("status").textContent = "searching…";
    fetch(a.href + "&part=1").then(function (r) { return r.text(); })
      .then(function (text) {
        var end = document.getElementById("end");
        end.insertAdjacentHTML("beforebegin", text);
        end.remove();
        showStatus();
      });
  });
});
</script>
</head>
"""

FORM = """<form action="/" method="get">
<input type="search" name="q" value="%(query)s" size="45" list="recent"
 autocomplete="off" autocorrect="off" autocapitalize="off"
 spellcheck="false"%(autofocus)s>
<input type="submit" value="Go">
<datalist id="recent"></datalist>
</form>
"""

HOME_INTRO = """<p><em>Not like tea at all.</em></p>
%(form)s
<p>Matches patterns against a dictionary of words and phrases
mined from Wikipedia.  Text is normalized to lowercase letters,
numbers and spaces.  More common results are returned first.</p>
"""

HOME_END = """
<h3>More</h3>
<ul>
<li><a href="usage.html">Usage guide</a>: usage tips,
worked examples, why it's slow.
<li><a href="https://github.com/PuzzleTechHub/nutrimatic">Source code</a>:
not completely documented, but it's there!
</ul>
<p><small>Tips: press <kbd>/</kbd> to search, click a result to copy it.
Results run in columns; scroll sideways for more.</small></p>
</body></html>
"""

RESULTS_TOP = """<body class="results">
<div id="top">
%(form)s
<details><summary>syntax</summary>%(syntax)s</details>
<p id="status">searching&hellip;</p>
</div>
<div id="results">
"""

RESULT_ITEM = '<div class="r" style="font-size: %(size).2fem" title="%(title)s">%(text)s</div>\n'

END = '<div id="end">%s</div>\n'

#####
# Syntax and examples for the home page (and the results page's "syntax")

SYNTAX = [
  ("a-z, 0-9, space", "literal match"),
  ("[], (), {}, |, ., ?, *, +", "same as regexp"),
  ("\"expr\"", "forbid word breaks without a space or hyphen"),
  ("expr&expr", "both expressions must match"),
  ("<aaagmnr>, <(gram)(ana)>",
   "anagram of contents (<a href=usage.html#syntax_anagram>note warnings</a>)"),
  ("=abccba=",
   "pattern word: same letters same, different letters different "
   "(<a href=usage.html#syntax_pattern>details</a>)"),
  ("`bonge, ?`bonge", "misprint: exactly / at most one letter wrong "
   "(<a href=usage.html#syntax_qat>Qat-style operators</a>)"),
  ("!expr, ~expr", "doesn't match expr; expr backwards"),
  ("7:expr, 5-7:expr", "length in letters (also 7-: and -7:)"),
  ("/triangle, expr/letters", "anagram; expr made only from these letters"),
  ("@noun, @film", "one entry of a word list (<a href=/#lists>which lists</a>)"),
  ("_ (underscore)", "alphanumeric, not space: [a-z0-9]"),
  ("# (number sign)", "digit: [0-9]"),
  ("- (hyphen)", "optional space: ( ?)"),
  ("A", "alphabetic: [a-z]"),
  ("C", "consonant (including y)"),
  ("V", "vowel ([aeiou], not y)"),
]

EXAMPLES = [
  ("\"C*aC*eC*iC*oC*uC*yC*\"", "facetiously"),
  ("867-####", "for a good time call"),
  ("\"_ ___ ___ _*burger\"", "lol"),
]

# What the standard word lists are (make-lists.py); others are listed bare.
LIST_INFO = [
  ("Word types (from Wiktionary; a word can be several)", [
    ("noun", "nouns, with plurals"), ("verb", "verbs, all forms"),
    ("adj", "adjectives"), ("adv", "adverbs"), ("name", "proper names"),
    ("word", "any dictionary word or phrase"), ("phrase", "idioms and proverbs"),
    ("pron", "pronouns"), ("prep", "prepositions"), ("conj", "conjunctions"),
    ("det", "determiners"), ("intj", "interjections"), ("num", "numbers"),
  ]),
  ("Things (from Wikidata: names and aliases)", [
    ("person", "people"), ("character", "fictional characters"),
    ("film", "films"), ("tvseries", "TV series"), ("book", "books and literary works"),
    ("album", "albums"), ("song", "songs and singles"), ("band", "bands"),
    ("videogame", "video games"), ("boardgame", "board games"),
    ("painting", "paintings"), ("country", "countries"), ("city", "cities"),
    ("river", "rivers"), ("mountain", "mountains"), ("lake", "lakes"),
    ("island", "islands"), ("element", "chemical elements"),
    ("language", "languages"), ("company", "companies"), ("brand", "brands"),
    ("sportsteam", "sports teams"), ("deity", "deities"), ("food", "foods and dishes"),
    ("constellation", "constellations"),
  ]),
  ("People by occupation (from Wikidata)", [
    ("actor", "actors"), ("singer", "singers"), ("musician", "musicians"),
    ("composer", "composers"), ("writer", "writers"), ("poet", "poets"),
    ("painter", "painters"), ("politician", "politicians"),
    ("scientist", "scientists"), ("athlete", "athletes"),
    ("footballer", "footballers"), ("comedian", "comedians"),
    ("director", "film directors"),
  ]),
]

EDITIONS = [
  ("https://nutrimatic.org/2016/", "'classic' original"),
  ("https://nutrimatic.org/2024/", "current edition (refreshed index)"),
]


def nbsp(text):
  return html.escape(text).replace(" ", "&nbsp;")


def syntax_list():
  rows = "".join("<li><em>%s</em> - %s\n" % (nbsp(s), t) for s, t in SYNTAX)
  return "<ul>\n%s</ul>\n" % rows


def available_lists():
  try:
    return {f[:-5] for f in os.listdir(Handler.config.lists_dir) if f.endswith(".list")}
  except OSError:
    return set()


def lists_section():
  names = available_lists()
  if not names:
    return ""
  out = ['<h3><a id="lists">Word lists</a></h3>\n'
         '<p><em>@name</em> matches one whole entry of a list, e.g. '
         '<a href="/?q=%s">"@adj @noun"&amp;&lt;daredevil&gt;</a> '
         '(<a href=usage.html#syntax_lists>more</a>).</p>\n'
         % urllib.parse.quote('"@adj @noun"&<daredevil>')]
  for title, entries in LIST_INFO:
    shown = [(n, d) for n, d in entries if n in names]
    if not shown:
      continue
    names -= {n for n, _ in shown}
    out.append("<p>%s: %s</p>\n" % (html.escape(title), ", ".join(
        "<em>@%s</em> %s" % (n, html.escape(d)) for n, d in shown)))
  if names:
    out.append("<p>Other: %s</p>\n" % ", ".join("<em>@%s</em>" % n for n in sorted(names)))
  return "".join(out)


def home_page():
  out = [HEAD % {"title": "Nutrimaxxer"}, "<body>\n"]
  out.append(HOME_INTRO % {"form": FORM % {"query": "", "autofocus": " autofocus"}})
  out.append("<h3>Syntax</h3>\n" + syntax_list())
  out.append("<h3>Examples</h3>\n<ul>\n")
  for query, text in EXAMPLES:
    out.append('<li><a style="text-decoration: none" href="/?q=%s">%s</a> - %s\n'
               % (urllib.parse.quote(query), nbsp(query), html.escape(text)))
  out.append("</ul>\n")
  out.append(lists_section())
  out.append("<h3>Editions</h3>\n<ul>\n")
  for url, text in EDITIONS:
    link = urllib.parse.urlparse(url)._replace(scheme="").geturl().strip("/")
    out.append('<li><a href="%s">%s</a> - %s\n'
               % (url, html.escape(link), html.escape(text)))
  out.append("</ul>\n" + HOME_END)
  return "".join(out)


def font_size(score):
  # As on nutrimatic.org, more common results are bigger (capped here, so a
  # very common result doesn't fill a column by itself).
  if score >= 1.0:
    size = 1.5 + math.log(score) / 5.0
  elif score > 0.0:
    size = 1.5 + math.log(score) / 50.0
  else:
    size = 0
  return min(max(size, 0.75), 2.6)


def count(n):
  return "1 result" if n == 1 else "{:,} results".format(n)


def search_link(query, **params):
  return "/?" + urllib.parse.urlencode(dict(q=query, **params))


class Handler(http.server.BaseHTTPRequestHandler):
  server_version = "Nutrimaxxer"
  config = None  # set in main()

  def handle(self):
    self.server.activity(+1)
    try:
      super().handle()
    finally:
      self.server.activity(-1)

  def log_message(self, format, *args):
    if not self.config.quiet:
      super().log_message(format, *args)

  def do_GET(self):
    url = urllib.parse.urlsplit(self.path)
    if url.path != "/":
      return self.send_static(url.path)
    params = urllib.parse.parse_qs(url.query)
    query = params.get("q", [""])[0].strip()
    if not query:
      return self.send_text(home_page())
    try:
      start = max(0, int(params.get("start", [0])[0]))
      num = min(max(1, int(params.get("num", [PER_PAGE])[0])), 5000)
      comp = min(max(1, int(params.get("comp", [MAX_COMPUTATION])[0])),
                 MAX_COMPUTATION * 64)
    except ValueError:
      return self.send_error(400, "Bad number")
    part = "part" in params
    self.send_response(200)
    self.send_header("Content-Type", "text/html; charset=utf-8")
    # (no-transform: proxies that compress, like Cloudflare, would otherwise
    # hold results back instead of streaming them)
    self.send_header("Cache-Control", "no-store, no-transform")
    self.end_headers()
    try:
      self.search(query, start, num, comp, part)
    except (BrokenPipeError, ConnectionResetError):
      pass  # the browser went away; search() has stopped find-expr

  def write(self, text):
    self.wfile.write(text.encode("utf-8"))
    self.wfile.flush()

  def search(self, query, start, num, comp, part):
    if not part:
      title = "%s - Nutrimaxxer" % html.escape(query)
      form = FORM % {"query": html.escape(query, quote=True), "autofocus": ""}
      self.write(HEAD % {"title": title} +
                 RESULTS_TOP % {"form": form, "syntax": syntax_list()})

    began = time.monotonic()
    with self.server.searches:  # a few at a time; each can use a lot of memory
      proc = subprocess.Popen(
          [self.config.find_expr, self.config.index, query],
          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
          env=dict(os.environ, NUTRIMATIC_MAX_NODES=str(comp)),
          preexec_fn=self.config.limit_child)
      try:
        end = self.stream(proc, query, start, num, comp)
      finally:
        if proc.poll() is None:
          proc.kill()
        proc.wait()
        proc.stdout.close()
        proc.stderr.close()

    seconds = time.monotonic() - began
    self.write(END % end.replace("{time}", "%.2f s" % seconds))
    if not part:
      self.write("</div>\n</body></html>\n")

  def stream(self, proc, query, start, num, comp):
    """Writes results; returns the closing status (with {time})."""
    rn = 0
    for line in proc.stdout:
      line = line.decode("utf-8", "replace").rstrip("\n")
      score, _, text = line.partition(" ")
      if score == "#":
        if int(text) >= comp:  # node limit
          harder = "even harder" if comp > MAX_COMPUTATION else "harder"
          return ("%s &middot; {time} &middot; computation limit reached "
                  "&middot; <a href=\"%s\">try %s &raquo;</a>"
                  % (count(rn), html.escape(search_link(query, comp=comp * 2)), harder))
        continue
      if rn >= start + num:
        link = search_link(query, start=start + num, num=num, comp=comp)
        return ("%s &middot; {time} &middot; "
                "<a class=\"more\" href=\"%s\">more &raquo;</a>"
                % (count(rn), html.escape(link)))
      if rn >= start:
        # Hovering shows the score and the enumeration, e.g. "2,630 (6)".
        value = float(score)
        shown = "{:,.0f}".format(value) if value >= 1 else "%.3g" % value
        lengths = ",".join(str(len(w)) for w in text.split())
        self.write(RESULT_ITEM % {
            "size": font_size(value),
            "title": "%s (%s)" % (shown, lengths),
            "text": html.escape(text)})
      rn += 1

    error = proc.stderr.read().decode("utf-8", "replace").strip()
    code = proc.wait()
    if error:
      return '<b style="color: red">%s</b>' % html.escape(error).replace("\n", "<br>")
    xcpu = getattr(signal, "SIGXCPU", None)
    if xcpu is not None and code == -xcpu:
      return '<b style="color: red">find-expr killed: too much CPU time</b>'
    if code < 0:
      return '<b style="color: red">find-expr killed: signal %d</b>' % -code
    if code > 0:
      return '<b style="color: red">find-expr died: return code %d</b>' % code
    if rn == 0:
      return "No results found, sorry. ({time})"
    return "%s &middot; {time} &middot; no more" % count(rn)

  def send_text(self, text, status=200):
    body = text.encode("utf-8")
    self.send_response(status)
    self.send_header("Content-Type", "text/html; charset=utf-8")
    self.send_header("Content-Length", str(len(body)))
    self.end_headers()
    self.wfile.write(body)

  def send_static(self, path):
    name = urllib.parse.unquote(path).lstrip("/")
    file = (STATIC_DIR / name).resolve()
    if STATIC_DIR not in file.parents or not file.is_file():
      return self.send_error(404)
    body = file.read_bytes()
    kind = mimetypes.guess_type(file.name)[0] or "application/octet-stream"
    if kind.startswith("text/"):
      kind += "; charset=utf-8"  # (else browsers may guess Windows-1252)
    self.send_response(200)
    self.send_header("Content-Type", kind)
    self.send_header("Content-Length", str(len(body)))
    self.end_headers()
    self.wfile.write(body)


def main():
  parser = argparse.ArgumentParser(description="Nutrimaxxer web server")
  parser.add_argument("--find-expr", default=os.environ.get("NUTRIMATIC_FIND_EXPR"),
                      help="find-expr binary (default $NUTRIMATIC_FIND_EXPR)")
  parser.add_argument("--index", default=os.environ.get("NUTRIMATIC_INDEX"),
                      help="index file (default $NUTRIMATIC_INDEX); NAME.rev.index "
                           "next to it is used too")
  parser.add_argument("--host", default="127.0.0.1",
                      help="address to listen on (default 127.0.0.1, this machine only)")
  parser.add_argument("--port", type=int, default=8080)
  parser.add_argument("--searches", type=int, default=3,
                      help="searches run at once (default 3)")
  parser.add_argument("--cpu-seconds", type=int, default=30,
                      help="CPU limit per search (default 30)")
  parser.add_argument("--memory-mb", type=int, default=2048,
                      help="memory limit per search (default 2048)")
  parser.add_argument("--idle-exit", type=int, default=0, metavar="SECONDS",
                      help="exit after this long without requests (for systemd "
                           "socket activation, which starts it again on demand)")
  parser.add_argument("--quiet", action="store_true", help="don't log requests")
  config = parser.parse_args()
  if not config.find_expr or not config.index:
    parser.error("needs --find-expr and --index (or $NUTRIMATIC_FIND_EXPR "
                 "and $NUTRIMATIC_INDEX)")
  for path in (config.find_expr, config.index):
    if not os.path.isfile(path):
      parser.error("not found: %s" % path)

  def limit_child():
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    resource.setrlimit(resource.RLIMIT_CPU, (config.cpu_seconds, config.cpu_seconds + 5))
    limit = config.memory_mb * 1024 * 1024
    resource.setrlimit(resource.RLIMIT_AS, (limit, limit))
  config.limit_child = limit_child if resource else None

  # Where find-expr finds word lists ("@name"): see find-expr.cpp.
  config.lists_dir = os.environ.get("NUTRIMATIC_LISTS") or os.path.join(
      os.path.dirname(os.path.abspath(config.index)), "lists")
  Handler.config = config
  if (os.environ.get("LISTEN_PID") == str(os.getpid()) and
      os.environ.get("LISTEN_FDS") == "1"):
    # Started by systemd socket activation: the socket is fd 3.
    server = http.server.ThreadingHTTPServer(("", 0), Handler,
                                             bind_and_activate=False)
    server.socket.close()
    server.socket = socket.socket(fileno=3)
    server.server_address = server.socket.getsockname()[:2]
    server.server_name, server.server_port = "localhost", server.server_address[1]
  else:
    server = http.server.ThreadingHTTPServer((config.host, config.port), Handler)
  server.daemon_threads = True
  server.searches = threading.BoundedSemaphore(config.searches)

  lock = threading.Lock()
  busy, last = 0, time.monotonic()
  def activity(change):
    nonlocal busy, last
    with lock:
      busy += change
      last = time.monotonic()
  server.activity = activity

  def exit_when_idle():
    while True:
      time.sleep(min(15, config.idle_exit))
      with lock:
        idle = busy == 0 and time.monotonic() - last >= config.idle_exit
      if idle:
        server.shutdown()
        return
  if config.idle_exit > 0:
    threading.Thread(target=exit_when_idle, daemon=True).start()

  host, port = server.server_address[:2]
  print("Nutrimaxxer on http://%s:%d/ (Ctrl+C to stop)"
        % ("localhost" if host in ("127.0.0.1", "::1", "") else host, port),
        flush=True)
  try:
    server.serve_forever()
  except KeyboardInterrupt:
    pass


if __name__ == "__main__":
  main()
