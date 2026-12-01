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
import json
import math
import mimetypes
import os
import re
import select
import signal
import socket
import subprocess
import threading
import time
import urllib.parse
import urllib.request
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
#results { flex: 1; min-height: 0; display: flex; flex-wrap: wrap;
  align-items: baseline; align-content: flex-start; gap: 0.1em 1.4em;
  overflow-y: auto; }
#results.cols { flex-direction: column; align-items: flex-start; gap: 0 2.5em;
  overflow-x: auto; overflow-y: hidden; }
#layout { font-size: 0.85em; }
#infobtn { position: absolute; z-index: 5; font-size: 0.8em; cursor: pointer;
  padding: 0 4px; border: 1px solid GrayText; border-radius: 8px;
  background: Canvas; color: CanvasText; }
#info { position: absolute; z-index: 20; max-width: min(36em, 90vw);
  max-height: 60vh; overflow-y: auto; background: Canvas; color: CanvasText;
  border: 1px solid GrayText; padding: 6px 10px; font-size: 0.9em; }
#info h4 { margin: 6px 0 2px 0; }
#info p { margin: 2px 0; }
#info p.way { margin: 0 0 4px 0; }
#info small { opacity: 0.75; }
.r { white-space: nowrap; cursor: copy; line-height: 1.25; }
.r.copied { background: Highlight; color: HighlightText; }
#end { white-space: nowrap; margin-top: 0.5em; }
form { position: relative; }
#tags { position: absolute; z-index: 10; left: 0; background: Canvas;
  color: CanvasText; border: 1px solid GrayText; max-height: 50vh;
  max-width: 100%%; box-sizing: border-box; overflow-y: auto; font-size: 0.9em; }
#tags div { padding: 2px 6px; cursor: pointer; white-space: nowrap;
  overflow: hidden; text-overflow: ellipsis; }
#tags div:hover { background: color-mix(in srgb, CanvasText 12%%, Canvas); }
#tags div.sel { background: Highlight; color: HighlightText; }
#tags small { opacity: 0.7; }
#suggest textarea { width: min(36em, 100%%); box-sizing: border-box; }
#suggest .hp { display: none; }
@media (max-width: 600px) {
  body.results { height: auto; display: block; }
  #results { display: block; overflow: visible; }
  /* (one result per line, only as wide as its text, so the "?" button
     goes by the text instead of at the screen's edge) */
  .r { width: fit-content; max-width: 100%%; }
  /* (and long ones wrap: one wider than the screen makes the phone zoom
     the whole page out, which shrinks everything, the button too) */
  .r { white-space: normal; overflow-wrap: anywhere; }
}
@media (pointer: coarse) {
  #infobtn { font-size: 1em; line-height: 1.9; padding: 0 0.8em; }
}
</style>
<script>
document.addEventListener("DOMContentLoaded", function () {
  var box = document.querySelector("input[name=q]");
  if (!box) return;
  var results = document.getElementById("results");

  // Recent searches, offered as suggestions in the search box.
  var recent = [];
  try {
    var stored = JSON.parse(localStorage.getItem("recent") || "[]");
    if (Array.isArray(stored)) recent = stored;
  } catch (e) {}
  box.form.addEventListener("submit", function () {
    var q = box.value.trim();
    if (!q) return;
    recent = [q].concat(recent.filter(function (r) { return r !== q; })).slice(0, 30);
    try { localStorage.setItem("recent", JSON.stringify(recent)); } catch (e) {}
  });

  // Typing "@" suggests word lists, and after "@list:" qualifiers (both
  // fetched from the server when first needed); otherwise recent searches.
  var tags = null, quals = {};
  var menu = document.getElementById("tags"), shown = [], mode = "", sel = -1, at = -1;
  function closeMenu() {
    menu.hidden = true; shown = []; mode = ""; sel = -1;
  }
  function setSel(i) {
    if (sel >= 0 && menu.children[sel]) menu.children[sel].className = "";
    sel = i;
    if (sel >= 0 && menu.children[sel]) {
      menu.children[sel].className = "sel";
      menu.children[sel].scrollIntoView({block: "nearest"});
    }
  }
  function openMenu(kind, items, initialSel) {
    if (!items.length) return closeMenu();
    mode = kind; shown = items; sel = initialSel;
    menu.innerHTML = "";
    shown.forEach(function (t, i) {
      var d = document.createElement("div");
      if (kind === "recent") {
        d.textContent = t;
      } else {
        d.innerHTML = "<b></b> <small></small>";
        d.firstChild.textContent = (t[2] === "q" ? "" : "@") + t[0];
        d.lastChild.textContent = t[1];
      }
      if (i === sel) d.className = "sel";
      d.addEventListener("mousedown", function (e) { e.preventDefault(); pick(i); });
      menu.appendChild(d);
    });
    menu.style.left = box.offsetLeft + "px";
    menu.style.top = (box.offsetTop + box.offsetHeight) + "px";
    menu.style.minWidth = Math.min(box.offsetWidth, box.form.clientWidth) + "px";
    menu.scrollTop = 0;
    menu.hidden = false;
  }
  function showRecent(allIfUnchanged) {
    var val = box.value.trim(), low = val.toLowerCase();
    var matches = (!val || (allIfUnchanged && box.value === box.defaultValue))
      ? recent
      : recent.filter(function (r) {
          return r.toLowerCase().indexOf(low) !== -1 && r !== box.value;
        });
    openMenu("recent", matches, -1);
  }
  var SOUNDS = {rhymes: 1, sounds: 1, syl: 1, syn: 1, opp: 1, kindof: 1, "in": 1};
  function updateMenu(allRecent) {
    var before = box.value.slice(0, box.selectionStart);
    var m = /@([a-z0-9]*)((?::[a-z0-9]*)*)$/.exec(before);
    if (!m) return showRecent(allRecent);
    var items;
    if (m[2]) {  // qualifiers: complete the last one
      var base = m[1], last = m[2].slice(m[2].lastIndexOf(":") + 1);
      if (SOUNDS[base] || last.length < 1) return closeMenu();
      at = m.index + 1 + m[1].length + m[2].lastIndexOf(":") + 1;
      var key = base + ":" + last;
      if (quals[key] === undefined) {
        quals[key] = null;
        fetch("/qualifiers.json?p=" + encodeURIComponent(last) + "&l=" + encodeURIComponent(base))
          .then(function (r) { return r.json(); })
          .then(function (list) {
            quals[key] = list;
            if (document.activeElement === box) updateMenu(false);
          }, function () {});
        return closeMenu();
      }
      if (!quals[key]) return closeMenu();
      items = quals[key].map(function (q) {
        return [q[0], q[2] || q[1].toLocaleString() + " items", "q"];
      });
    } else {
      if (tags === null) {
        tags = [];
        fetch("/tags.json").then(function (r) { return r.json(); })
          .then(function (list) {
            tags = list;
            if (document.activeElement === box) updateMenu(false);
          }, function () {});
        return closeMenu();
      }
      at = m.index + 1;
      items = tags.filter(function (t) { return t[0].indexOf(m[1]) === 0; }).slice(0, 15);
      if (items.length === 1 && items[0][0] === m[1]) {
        return allRecent ? showRecent(true) : closeMenu();
      }
    }
    openMenu("tag", items, 0);
  }
  function pick(i) {
    if (mode === "recent") {
      box.value = shown[i];
      box.setSelectionRange(box.value.length, box.value.length);
      closeMenu();
      return;
    }
    var name = shown[i][0], end = box.selectionStart;
    var rest = box.value.slice(end).replace(/^[a-z0-9]*:?/, "");
    box.value = box.value.slice(0, at) + name + rest;
    var caret = at + name.length;
    box.setSelectionRange(caret, caret);
    closeMenu();
    if (name.slice(-1) === ":") updateMenu(false);
  }
  menu.addEventListener("mousedown", function (e) { e.preventDefault(); });
  box.addEventListener("input", function () { updateMenu(false); });
  box.addEventListener("click", function () { updateMenu(true); });
  box.addEventListener("blur", closeMenu);
  box.addEventListener("keydown", function (e) {
    if (menu.hidden) {
      if (e.key === "ArrowDown") {
        updateMenu(true);
        if (!menu.hidden) {
          e.preventDefault();
          if (sel < 0) setSel(0);
        }
      }
      return;
    }
    if (e.key === "ArrowDown" || e.key === "ArrowUp") {
      e.preventDefault();
      var step = e.key === "ArrowDown" ? 1 : -1;
      if (mode === "recent") {
        var next = sel + step;
        if (next < -1) next = shown.length - 1;
        else if (next >= shown.length) next = -1;
        setSel(next);
      } else {
        setSel((sel + (step > 0 ? 1 : shown.length - 1)) %% shown.length);
      }
    } else if ((e.key === "Enter" || e.key === "Tab") && sel >= 0) {
      e.preventDefault(); pick(sel);
    } else if (e.key === "Escape") {
      e.preventDefault(); closeMenu();
    }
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

  // Results flow in reading order (best first, left to right, then down),
  // or optionally in columns; the choice is remembered.
  var layout = document.getElementById("layout");
  function setLayout(cols) {
    results.classList.toggle("cols", cols);
    layout.textContent = cols ? "show in reading order" : "show in columns";
    try { localStorage.setItem("layout", cols ? "cols" : "rows"); } catch (e) {}
  }
  var saved = null;
  try { saved = localStorage.getItem("layout"); } catch (e) {}
  setLayout(saved === "cols");
  layout.addEventListener("click", function (e) {
    e.preventDefault(); setLayout(!results.classList.contains("cols"));
  });

  // Columns run sideways, so the mouse wheel scrolls sideways.
  results.addEventListener("wheel", function (e) {
    if (results.classList.contains("cols") && e.deltaY && !e.deltaX && !e.shiftKey &&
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

  // An info button by the result under the pointer (or a long press, or
  // right-click) shows what it is: which entries of the search's @lists
  // it's made of, and the Wikidata items and Wiktionary entries named like
  // those, like it, or like runs of its words (the ones in the search's
  // lists first).
  var infoBtn = document.createElement("span"), infoBox = document.createElement("div");
  infoBtn.id = "infobtn"; infoBtn.textContent = "?"; infoBtn.title = "what is this?";
  infoBtn.hidden = true; infoBox.id = "info"; infoBox.hidden = true;
  document.body.appendChild(infoBtn); document.body.appendChild(infoBox);
  var infoFor = null, hideBtn = 0;
  function hideInfoBtnSoon() {
    clearTimeout(hideBtn);
    hideBtn = setTimeout(function () { infoBtn.hidden = true; }, 150);
  }
  function place(el, r, below) {  // (el must be showing, to measure it)
    var b = r.getBoundingClientRect();
    var left = below ? b.left : b.right + 2;
    // Kept on the screen: a long result can reach its right edge.
    var room = document.documentElement.clientWidth - el.offsetWidth - 4;
    el.style.left = (window.scrollX + Math.max(0, Math.min(left, room))) + "px";
    el.style.top = (window.scrollY + (below ? b.bottom + 2 : b.top)) + "px";
  }
  results.addEventListener("mouseover", function (e) {
    var r = e.target.closest(".r");
    if (!r) return;
    clearTimeout(hideBtn);
    infoFor = r; infoBtn.hidden = false; place(infoBtn, r, false);
  });
  results.addEventListener("mouseout", function (e) {
    var r = e.target.closest(".r");
    if (!r || (e.relatedTarget && (r.contains(e.relatedTarget) || infoBtn.contains(e.relatedTarget)))) return;
    hideInfoBtnSoon();
  });
  infoBtn.addEventListener("mouseenter", function () { clearTimeout(hideBtn); });
  infoBtn.addEventListener("mouseleave", function (e) {
    if (e.relatedTarget && infoFor && infoFor.contains(e.relatedTarget)) return;
    hideInfoBtnSoon();
  });
  results.addEventListener("scroll", function () { clearTimeout(hideBtn); infoBtn.hidden = true; });
  function showInfo(r) {
    infoBox.innerHTML = "<small>looking up&hellip;</small>";
    infoBox.hidden = false; place(infoBox, r, true);
    var query = new URLSearchParams(location.search).get("q") || "";
    fetch("/info.json?t=" + encodeURIComponent(r.textContent) +
          "&q=" + encodeURIComponent(query))
      .then(function (x) { return x.json(); })
      .then(function (data) {
        var spans = data.spans;
        infoBox.innerHTML = "";
        data.ways.forEach(function (way, i) {
          var p = document.createElement("p");
          p.className = "way";
          p.appendChild(document.createTextNode(i ? "or " : "made of "));
          way.forEach(function (part, j) {
            if (j) p.appendChild(document.createTextNode(" + "));
            var b = document.createElement("b");
            if (part.qid || part.word) {
              var a = document.createElement("a"); a.target = "_blank";
              a.href = part.qid ? "https://www.wikidata.org/wiki/" + part.qid
                  : "https://en.wiktionary.org/wiki/" + encodeURIComponent(part.word.replace(/ /g, "_"));
              a.textContent = part.entry; b.appendChild(a);
            } else {
              b.textContent = part.entry;
            }
            var s = document.createElement("small"); s.textContent = " " + part.list;
            p.appendChild(b); p.appendChild(s);
          });
          infoBox.appendChild(p);
        });
        if (!spans.length && !data.ways.length) {
          infoBox.innerHTML = "<p><small>Nothing in Wikidata or Wiktionary is named like this; it comes from Wikipedia's text.</small></p>";
        }
        spans.forEach(function (sp) {
          var h = document.createElement("h4"); h.textContent = sp.span;
          if (sp.list) {
            var from = document.createElement("small"); from.textContent = " " + sp.list;
            h.appendChild(from);
          }
          infoBox.appendChild(h);
          sp.wikidata.forEach(function (w) {
            var p = document.createElement("p"), a = document.createElement("a");
            a.href = "https://www.wikidata.org/wiki/" + w.qid; a.target = "_blank";
            a.textContent = w.name; p.appendChild(a);
            if (w.desc) p.appendChild(document.createTextNode(", " + w.desc));
            if (w.cats) {
              var c = document.createElement("small");
              c.textContent = " @" + w.cats.split(",").slice(0, 6).join(" @");
              p.appendChild(c);
            }
            infoBox.appendChild(p);
          });
          sp.wiktionary.forEach(function (w) {
            var p = document.createElement("p"), a = document.createElement("a");
            a.href = "https://en.wiktionary.org/wiki/" + encodeURIComponent(w.word.replace(/ /g, "_"));
            a.target = "_blank"; a.textContent = w.word; p.appendChild(a);
            p.appendChild(document.createTextNode(" (" + w.pos + ")" + (w.gloss ? ": " + w.gloss : "")));
            infoBox.appendChild(p);
          });
        });
        place(infoBox, r, true);  // (it's wider now)
      }, function () { infoBox.innerHTML = "<small>lookup failed</small>"; });
  }
  infoBtn.addEventListener("click", function (e) {
    e.stopPropagation(); if (infoFor) showInfo(infoFor);
  });
  results.addEventListener("contextmenu", function (e) {
    var r = e.target.closest(".r");
    if (!r) return;
    e.preventDefault(); showInfo(r);
  });
  document.addEventListener("click", function (e) {
    if (!infoBox.hidden && !infoBox.contains(e.target)) infoBox.hidden = true;
  });
  document.addEventListener("keydown", function (e) {
    if (e.key === "Escape") infoBox.hidden = true;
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
<input type="search" name="q" value="%(query)s" size="45"
 autocomplete="off" autocorrect="off" autocapitalize="off"
 spellcheck="false"%(autofocus)s>
<input type="submit" value="Go">%(extra)s
<div id="tags" hidden></div>
</form>
"""

# On the results page: at most N results with the same first, last or any
# word (find-expr -l). Groups can say it in the pattern: {X:_+}^3.
LIMIT_FORM = """<details%(open)s><summary>limit repeats</summary>
<form action="/" method="get"><input type="hidden" name="q" value="%(query)s">
at most <input type="number" name="lim" min="1" max="999" value="%(lim)s"
 style="width: 4em"> results per <select name="by">
<option value="first"%(first)s>first word</option>
<option value="last"%(last)s>last word</option>
<option value="word"%(word)s>any word</option></select>
<input type="submit" value="Apply">%(off)s</form>
<small>(or in the pattern, per group: <em>{X:_+}^3</em>)</small></details>
"""
LIMIT_BY = ("first", "last", "word")

HOME_INTRO = """<p><em>Not like tea at all.</em></p>
%(form)s
<p>Matches patterns against a dictionary of words and phrases
mined from Wikipedia.  Text is normalized to lowercase letters,
numbers and spaces.  More common results are returned first.</p>
"""

# The suggestions box on the home page (see Handler.suggest). The hidden
# "url" field is for bots, which fill in every field.
SUGGEST_FORM = """<h3>Suggestions</h3>
<form id="suggest" action="/suggest" method="post">
<p>Suggest missing lists, new features or improvements or report a bug.<br>
<textarea name="text" rows="3" maxlength="2000" required></textarea><br>
<input type="text" name="contact" size="30" maxlength="200"
 placeholder="your name or email (optional)">
<input class="hp" type="text" name="url" tabindex="-1" autocomplete="off">
<input type="submit" value="Send"></p>
</form>
"""

SUGGEST_DONE = """<body>
<p>%(message)s</p>
<p><a href="/">Back to Nutrimaxxer</a></p>
</body></html>
"""

HOME_END = """
<h3>More</h3>
<ul>
<li><a href="usage.html">Usage guide</a>: usage tips,
worked examples, why it's slow.
<li><a href="https://github.com/PuzzleTechHub/nutrimatic">Source code</a>:
not completely documented, but it's there!
</ul>
<p><small>Tips: press <kbd>/</kbd> to search, click a result to copy it, and
click the <b>?</b> by a result (or right-click it) to see what it is. Type
<kbd>@</kbd> for word lists.</small></p>
</body></html>
"""

RESULTS_TOP = """<body class="results">
<div id="top">
%(form)s
<details><summary>syntax</summary>%(syntax)s</details>
%(limit)s<p><a href="#" id="layout">show in columns</a></p>
<p id="status">searching&hellip;</p>
</div>
<div id="results">
"""

RESULT_ITEM = '<div class="r" style="font-size: %(size).2fem" title="%(title)s">%(text)s</div>\n'

END = '<div id="end">%s</div>\n'

# How far a search has got toward its computation limit, while it runs.
PROGRESS = ('<script>document.getElementById("status").textContent = '
            '"searching\\u2026 %d%%";</script>\n')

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
  ("{X:_+} {X}", "group: capture text, then the same text again "
   "(<a href=usage.html#syntax_groups>details</a>)"),
  ("{~X}, {`X}", "the group's text backwards; with one letter changed"),
  ("`bonge, ?`bonge", "misprint: exactly / at most one letter wrong "
   "(<a href=usage.html#syntax_qat>Qat-style operators</a>)"),
  ("!expr, ~expr", "doesn't match expr; expr backwards"),
  ("7:expr, 5-7:expr", "length in letters (also 7-: and -7:)"),
  ("/triangle, expr/letters", "anagram; expr made only from these letters"),
  ("@noun, @film", "one entry of a word list (<a href=/#lists>which lists</a>)"),
  ("@actor:american:male, @noun:slang", "a list narrowed by qualifiers or "
   "another list (<a href=usage.html#syntax_lists>details</a>)"),
  ("@syn:happy, @opp:big, @kindof:dog", "synonyms, opposites, kinds of a thing"),
  ("@in:swindontown", "hidden words: any run of the text's letters (\"on tow\")"),
  ("@film^100, @freq^5000, <@@film>", "the 100 best known (things) or 5,000 most "
   "used (words); an anagram of an entry's letters"),
  ("{X:_+}^3", "at most 3 results per text the group captures (also "
   "\"limit repeats\" on the results page)"),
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
  ("Kinds of words (from Wiktionary)", [
    ("freq", "words by how much they're used in everyday English (wordfreq; "
     "@freq^5000 is the 5,000 most used)"),
    ("common", "the 30,000 words used most in Wikipedia"), ("abbreviation", "abbreviations"),
    ("initialism", "initialisms"), ("acronym", "acronyms"), ("slang", "slang"),
    ("informal", "informal"), ("archaic", "archaic"), ("obsolete", "obsolete"),
    ("british", "British English"), ("american", "American English"),
    ("vulgar", "vulgar"), ("dated", "dated"), ("literary", "literary"),
  ]),
  ("Living things (Wiktionary, and Wikidata's tree of life by English name)", [
    ("animal", "animals"), ("mammal", "mammals"), ("bird", "birds"), ("fish", "fish"),
    ("reptile", "reptiles"), ("amphibian", "amphibians"), ("insect", "insects"),
    ("spider", "spiders"), ("dinosaur", "dinosaurs"), ("plant", "plants"),
    ("tree", "trees"), ("flower", "flowers"), ("fungus", "fungi"),
  ]),
  ("Short exact lists", [
    ("month", "months"), ("day", "days of the week"), ("planet", "the eight planets"),
    ("zodiacsign", "zodiac signs"), ("natoalphabet", "NATO alphabet"),
    ("greekletter", "Greek letters"), ("number", "numbers in words"),
    ("romannumeral", "I to MMMCMXCIX"), ("chesspiece", "chess pieces"),
    ("majorarcana", "tarot major arcana"),
  ]),
  ("Things (from Wikidata: names and aliases)", [
    ("wikidata", "anything with a Wikidata item (and articles in 2+ Wikipedias)"),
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
  ("People by position (from Wikidata)", [
    ("uspresident", "US presidents"), ("ukprimeminister", "UK prime ministers"),
    ("primeminister", "prime ministers"), ("president", "presidents"),
    ("pope", "popes"), ("monarch", "monarchs"), ("romanemperor", "Roman emperors"),
    ("pharaoh", "pharaohs"),
  ]),
  ("Codes (from Wikidata)", [
    ("elementsymbol", "element symbols"), ("countrycode", "ISO country codes (FR)"),
    ("countrycode3", "3-letter ones (FRA)"), ("ioccode", "Olympic country codes"),
    ("usstatecode", "US state codes"), ("airportcode", "IATA airport codes"),
    ("icaocode", "ICAO airport codes"), ("airlinecode", "airline codes"),
    ("currencycode", "currency codes"), ("ticker", "stock tickers"),
    ("languagecode", "ISO language codes (en)"), ("languagecode3", "3-letter ones (eng)"),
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


# Lists made on the fly from the pronunciation dictionary (pron.dict).
SOUND_TAGS = [
  ("rhymes:", "words that rhyme with a word: @rhymes:orange"),
  ("sounds:", "words that sound the same: @sounds:knight"),
  ("syl:", "words with this many syllables: @syl:3"),
]
# Lists made on the fly from the thesaurus (thesaurus.tsv).
THESAURUS_TAGS = [
  ("syn:", "synonyms of a word: @syn:happy"),
  ("opp:", "opposites (antonyms) of a word: @opp:happy"),
  ("kindof:", "kinds of a thing: @kindof:dog"),
]


_tags_cache = [None, None]


def tag_list():
  # [name, description] for the "@" suggestions: the curated lists, then
  # Wikidata categories by size, then the rest (Wiktionary's topics).
  lists_dir = Handler.config.lists_dir
  try:
    stamp = os.stat(lists_dir).st_mtime
  except OSError:
    stamp = None
  if _tags_cache[0] == stamp and _tags_cache[1] is not None:
    return _tags_cache[1]
  names = available_lists()
  tags = [[n, d] for _, entries in LIST_INFO for n, d in entries if n in names]
  if any(os.path.exists(os.path.join(lists_dir, f)) for f in ("pron.dict", "pron.txt")):
    tags += [list(t) for t in SOUND_TAGS]
  if os.path.exists(os.path.join(lists_dir, "thesaurus.tsv")):
    tags += [list(t) for t in THESAURUS_TAGS]
  tags.append(["in:", "words hidden in a text: @in:swindontown"])
  done = {t[0] for t in tags}
  extra = []
  try:
    with open(os.path.join(lists_dir, "categories.tsv"), encoding="utf-8") as f:
      for line in f:
        name, size, label = (line.rstrip("\n").split("\t") + ["", ""])[:3]
        if name in names and name not in done:
          extra.append((-int(size or 0), name, "%s (Wikidata, %s items)" % (label or name, size)))
          done.add(name)
  except OSError:
    pass
  tags += [[n, d] for _, n, d in sorted(extra)]
  tags += [[n, "Wiktionary topic"] for n in sorted(names - done - sublist_names())]
  _tags_cache[0], _tags_cache[1] = stamp, tags
  return tags


class SortedTsv:
  # A text file of lines sorted (bytewise) by their first field, searched in
  # place: lines(key) gives the fields of the lines with that key, and
  # prefixed(p) the first fields that start with p.
  def __init__(self, path):
    import mmap
    self.f = open(path, "rb")
    self.m = mmap.mmap(self.f.fileno(), 0, access=mmap.ACCESS_READ)

  def _start(self, key):
    # The offset of the first line whose first field is >= key. (lo is
    # always the start of a line, and the answer is in [lo, hi].)
    m = self.m
    lo, hi = 0, len(m)
    while lo < hi:
      mid = (lo + hi) // 2
      line = max(m.rfind(b"\n", lo, mid) + 1, lo)
      nl = m.find(b"\n", line)
      end = len(m) if nl < 0 else nl
      tab = m.find(b"\t", line, end)
      if m[line:end if tab < 0 else tab] < key:
        lo = end + 1
      else:
        hi = line
    return min(lo, len(m))

  def lines(self, key, limit=8):
    key = key.encode("utf-8")
    pos, out = self._start(key), []
    while pos < len(self.m) and len(out) < limit:
      end = self.m.find(b"\n", pos)
      end = len(self.m) if end < 0 else end
      fields = self.m[pos:end].decode("utf-8", "replace").split("\t")
      if fields[0].encode("utf-8") != key:
        break
      out.append(fields)
      pos = end + 1
    return out

  def prefixed(self, prefix, limit=200):
    p = prefix.encode("utf-8")
    pos, out = self._start(p), []
    while pos < len(self.m) and len(out) < limit:
      end = self.m.find(b"\n", pos)
      end = len(self.m) if end < 0 else end
      fields = self.m[pos:end].decode("utf-8", "replace").split("\t")
      if not fields[0].encode("utf-8").startswith(p):
        break
      out.append(fields)
      pos = end + 1
    return out


_tsv_cache = {}


def sorted_tsv(name):
  path = os.path.join(Handler.config.lists_dir, name)
  if path not in _tsv_cache:
    _tsv_cache[path] = SortedTsv(path) if os.path.exists(path) else None
  return _tsv_cache[path]


def qualifier_suggestions(prefix, base=""):
  # [word, items, description] for what can follow "@base:": the lists under
  # base (@bird:birdofprey, @noun:slang), then words for facts by how many
  # items they cover.
  if not prefix.isalnum() or not prefix.isascii():
    return []
  out = []
  subs = sorted_tsv("sublists.tsv")
  if subs is not None and base.isalnum() and base.isascii():
    names = available_lists()
    out = [[f[1], 0, "list"] for f in subs.lines(base, 5000)
           if len(f) > 1 and f[1].startswith(prefix) and f[1] in names][:10]
  tsv = sorted_tsv("qualifiers.tsv")
  if tsv is not None:
    taken = {o[0] for o in out}
    # (Read far: by the alphabet "ascomycota" and thousands more come before
    # "asia", and the suggestions are the ones with the most items.)
    found = [(int(f[1]), f[0]) for f in tsv.prefixed(prefix, 50000)
             if len(f) > 1 and f[0] not in taken]
    out += [[w, n] for n, w in sorted(found, reverse=True)[:15 - len(out)]]
  return out


_sublists_cache = [None, set()]


def sublist_names():
  # Lists folded into another (@birdofprey into @bird; see make-lists.py):
  # not offered on their own after "@", but as qualifiers of the list above.
  path = os.path.join(Handler.config.lists_dir, "sublists.tsv")
  try:
    stamp = os.stat(path).st_mtime
  except OSError:
    return set()
  if _sublists_cache[0] != stamp:
    folded = set()
    with open(path, encoding="utf-8") as f:
      for line in f:
        fields = line.rstrip("\n").split("\t")
        if len(fields) > 2 and fields[2] == "1":
          folded.add(fields[1])
    _sublists_cache[0], _sublists_cache[1] = stamp, folded
  return _sublists_cache[1]


def explain(query, text):
  # The ways a result is made of entries of the query's @lists, from
  # find-expr -x: [[{"list": "@film", "entry": "united"}, ...], ...].
  config = Handler.config
  if "@" not in query or not text:
    return []
  try:
    run = subprocess.run(
        [config.find_expr, "-x", text, config.index, query],
        stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, timeout=10,
        preexec_fn=config.limit_child)
  except (OSError, subprocess.SubprocessError):
    return []
  ways = []
  for line in run.stdout.decode("utf-8", "replace").splitlines():
    way = []
    for part in line.split("\t"):
      name, _, entry = part.partition("=")
      if entry:
        way.append({"list": name, "entry": entry})
    if way:
      ways.append(way)
  return ways[:3]


def info(text, query=""):
  # For the info popup: the ways the text is made of entries of the query's
  # lists, and the Wikidata items and Wiktionary entries named like those
  # entries, like the whole text, or like runs of its words (longest
  # first). Items in the lists the query uses come first: a name usually
  # has many, and the popup is there to say why this one is a result.
  ways = explain(query, text)
  category = lambda name: re.match(r"@*([a-z0-9]*)", name).group(1)
  wanted = {category(m) for m in re.findall(r"@+[a-z0-9]+", query)}
  wd, wt = sorted_tsv("lookup.tsv"), sorted_tsv("lookup-wikt.tsv")
  names = available_lists()
  shown = lambda cats: ",".join(c for c in cats.split(",") if c in names)

  def look_up(span, first):
    # (Items in `first`, then in any list of the query, then the rest.)
    def rank(f):
      cats = set(f[4].split(","))
      return 0 if cats & first else 1 if cats & wanted else 2
    found = [f for f in (wd.lines(span, 400) if wd else []) if len(f) >= 5]
    found.sort(key=rank)  # (stable: otherwise as they were)
    items = [{"qid": f[1], "name": f[2], "desc": f[3], "cats": shown(f[4])}
             for f in found[:6]]
    entries = []
    for f in (wt.lines(span, 4) if wt else []):
      if len(f) >= 4:
        entries.append({"word": f[1], "pos": f[2], "gloss": f[3]})
    # What the span is as an entry of `first`, to link to: the item in that
    # list, or else (for lists of words) its dictionary entry, the one
    # spelled like it and of that part of speech if there is one ("red" the
    # adjective for @adj, rather than "RED" the acronym).
    link = {}
    if found and rank(found[0]) == 0:
      link = {"qid": found[0][1]}
    elif first and entries:
      words = [f for f in wt.lines(span, 40) if len(f) >= 4]
      words.sort(key=lambda f: (f[2] not in first, f[1] != span))
      link = {"word": words[0][1]}
    return items, entries, link

  out, covered, links = [], set(), {}
  for way in ways:
    for part in way:
      key = (part["entry"], part["list"])
      if key not in covered:
        covered.add(key)
        items, entries, links[key] = look_up(part["entry"], {category(part["list"])})
        if items or entries:
          out.append({"span": part["entry"], "list": part["list"],
                      "wikidata": items, "wiktionary": entries})
      part.update(links[key])
  words = text.split()[:12]
  for size in range(len(words), 0, -1):
    for i in range(len(words) - size + 1):
      span = " ".join(words[i:i + size])
      if span in covered or any(span == p["entry"] for w in ways for p in w):
        continue
      items, entries, _ = look_up(span, set())
      if items or entries:
        covered.add(span)
        out.append({"span": span, "wikidata": items, "wiktionary": entries})
    if len(out) >= 12:
      break
  return {"ways": ways, "spans": out}


_lists_cache = [None, set()]


def available_lists():
  # (Cached until the directory changes: there can be thousands.)
  try:
    stamp = os.stat(Handler.config.lists_dir).st_mtime
    if _lists_cache[0] != stamp:
      _lists_cache[1] = {f[:-5] for f in os.listdir(Handler.config.lists_dir)
                         if f.endswith(".list")}
      _lists_cache[0] = stamp
    return set(_lists_cache[1])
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
    out.append("<p>Plus %s more (Wikidata categories and Wiktionary topics): type "
               "<em>@</em> and a few letters in the search box to find them. "
               "Categories of things take qualifiers: <a href=\"/?q=%s\">"
               "@actor:american:male</a>, <em>@pokemon:grass</em>, "
               "<em>@film:1990s</em>, <em>@country:asia</em>, <em>@bird:corvid</em>; "
               "and any list can be cut down to the entries of another, as in "
               "<em>@noun:slang</em> or <em>@bird:birdofprey</em> "
               "(<a href=usage.html#syntax_lists>more</a>).</p>\n"
               % ("{:,}".format(len(names)), urllib.parse.quote('"@actor:american:male"')))
  return "".join(out)


def home_page():
  out = [HEAD % {"title": "Nutrimaxxer"}, "<body>\n"]
  out.append(HOME_INTRO % {"form": FORM % {"query": "", "autofocus": " autofocus",
                                          "extra": ""}})
  if Handler.config.suggestions:
    out.append(SUGGEST_FORM)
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


# Suggestions are appended to a file, one JSON object per line ({"time",
# "text", "contact"}; addresses aren't kept), and posted to a Discord
# webhook if $NUTRIMAXXER_WEBHOOK has one (an environment variable, so the
# secret is in neither the code nor the process list). Nothing sent is
# shown on a page. A visitor can send a few per ten minutes, everyone
# together a few dozen an hour, and the file stops growing at a few MB.
SUGGEST_PER_VISITOR = 5
SUGGEST_WINDOW = 600
SUGGEST_PER_HOUR = 40
SUGGEST_MAX_BYTES = 5 * 1024 * 1024
_suggest_lock = threading.Lock()
_suggest_times = {}  # visitor address -> times of their recent suggestions
_suggest_all = []  # times of everyone's suggestions in the last hour

# Control characters, and invisible or direction-changing ones (zero-width
# spaces, right-to-left overrides) that could disguise what text says.
HIDDEN_CHARS = re.compile("[\x00-\x08\x0b-\x1f\x7f-\x9f\u00ad\u200b-\u200f"
                          "\u202a-\u202e\u2060-\u206f\ufeff\ufff9-\ufffb]")


def clean_text(text, limit, one_line=False):
  text = HIDDEN_CHARS.sub("", text.replace("\r\n", "\n").replace("\r", "\n"))
  if one_line:
    text = " ".join(text.split())
  return text.strip()[:limit]


def post_to_discord(url, text, contact):
  """Posts a suggestion to a Discord webhook, as plain text: in a code block
  (no links, formatting or emoji codes), with mentions (@everyone, users,
  roles) and link previews turned off. Failures are only logged."""
  fence = lambda t: t.replace("```", "`ˋ`")  # (can't end a code block early)
  parts = ["**New suggestion**"]
  if contact:
    parts.append("from ```%s```" % fence(contact))
  body = fence(text)
  room = 1900 - sum(len(p) for p in parts)  # (a message is at most 2,000)
  if len(body) > room:
    body = body[:room] + "…"
  parts.append("```\n%s\n```" % body)
  data = json.dumps({
      "content": "\n".join(parts),
      "allowed_mentions": {"parse": []},
      "flags": 4,  # (SUPPRESS_EMBEDS)
  }).encode("utf-8")
  request = urllib.request.Request(url, data=data, method="POST", headers={
      "Content-Type": "application/json",
      # (Discord refuses Python's default user agent.)
      "User-Agent": "Nutrimaxxer (https://nutrimaxxer.cpc2.org, 1)"})
  try:
    with urllib.request.urlopen(request, timeout=15) as response:
      response.read()
  except Exception as e:  # (network trouble, Discord's rate limit...)
    print("suggestion not posted to Discord: %s" % e, flush=True)


class Handler(http.server.BaseHTTPRequestHandler):
  server_version = "Nutrimaxxer"
  config = None  # set in main()
  # A connection that sends nothing for this long is dropped (else a slow
  # client could hold a thread, and keep --idle-exit from ever exiting).
  # (Long searches are fine: this is per read or write, not per request.)
  timeout = 60

  def do_POST(self):
    if urllib.parse.urlsplit(self.path).path != "/suggest" or not self.config.suggestions:
      return self.send_error(404)
    page = lambda message, status=200: self.send_text(
        HEAD % {"title": "Suggestions - Nutrimaxxer"} + SUGGEST_DONE % {"message": message},
        status)
    # Only from this site's own page: another site can't make its visitors'
    # browsers send suggestions here.
    origin = self.headers.get("Origin")
    if (self.headers.get("Sec-Fetch-Site") == "cross-site" or
        (origin and urllib.parse.urlsplit(origin).netloc != self.headers.get("Host"))):
      return page("Suggestions can only be sent from this site.", 403)
    if self.headers.get("Content-Type", "").split(";")[0].strip() != \
        "application/x-www-form-urlencoded":
      return self.send_error(415)
    try:
      length = int(self.headers.get("Content-Length", ""))
    except ValueError:
      return self.send_error(411)
    if not 0 < length <= 16384:
      return self.send_error(413)
    try:
      form = urllib.parse.parse_qs(self.rfile.read(length).decode("utf-8", "replace"),
                                   max_num_fields=10)
    except (ValueError, OSError):  # (too many fields; the client stalled)
      return self.send_error(400)
    text = clean_text(form.get("text", [""])[0], 2000)
    contact = clean_text(form.get("contact", [""])[0], 200, one_line=True)
    if not text:
      return page("The suggestion was empty.", 400)
    if form.get("url", [""])[0]:  # (only bots fill in the hidden field)
      return page("Thanks! Your suggestion was sent.")
    # (Behind Cloudflare every request comes from the tunnel's address, and
    # Cloudflare sets this header, so visitors can't choose it.)
    visitor = self.headers.get("CF-Connecting-IP") or self.client_address[0]
    now = time.time()
    line = json.dumps({"time": time.strftime("%Y-%m-%d %H:%M:%S"), "text": text,
                       "contact": contact}, ensure_ascii=False) + "\n"
    refused = None
    with _suggest_lock:
      for v in [v for v, ts in _suggest_times.items() if ts[-1] < now - SUGGEST_WINDOW]:
        del _suggest_times[v]
      _suggest_all[:] = [t for t in _suggest_all if t >= now - 3600]
      recent = [t for t in _suggest_times.get(visitor, []) if t >= now - SUGGEST_WINDOW]
      try:
        size = os.path.getsize(self.config.suggestions)
      except OSError:
        size = 0
      if len(recent) >= SUGGEST_PER_VISITOR:
        refused = ("That's a lot of suggestions at once; please try again in a "
                   "few minutes.", 429)
      elif len(_suggest_all) >= SUGGEST_PER_HOUR:
        refused = ("The suggestions box is busy; please try again later.", 429)
      elif size + len(line.encode("utf-8")) > SUGGEST_MAX_BYTES:
        refused = ("Sorry, the suggestions box is full.", 503)
      else:
        try:
          with open(self.config.suggestions, "a", encoding="utf-8") as f:
            f.write(line)
          _suggest_times[visitor] = recent + [now]
          _suggest_all.append(now)
        except OSError:
          refused = ("Sorry, the suggestion couldn't be saved.", 500)
    if refused:
      return page(*refused)
    if self.config.webhook:
      threading.Thread(target=post_to_discord, args=(self.config.webhook, text, contact),
                       daemon=True).start()
    page("Thanks! Your suggestion was sent.")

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
    if url.path in ("/tags.json", "/qualifiers.json", "/info.json"):
      params = urllib.parse.parse_qs(url.query)
      if url.path == "/tags.json":
        data = tag_list()
      elif url.path == "/qualifiers.json":
        data = qualifier_suggestions(params.get("p", [""])[0], params.get("l", [""])[0])
      else:
        data = info(params.get("t", [""])[0][:300], params.get("q", [""])[0][:1000])
      return self.send_text(json.dumps(data), content_type="application/json")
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
      lim = min(max(0, int(params.get("lim", [0])[0] or 0)), 999)
    except ValueError:
      return self.send_error(400, "Bad number")
    by = params.get("by", ["first"])[0]
    if by not in LIMIT_BY:
      by = "first"
    # (Kept in every link: "more", "try harder".)
    self.limit = {"lim": lim, "by": by} if lim else {}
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
    lim, by = self.limit.get("lim", 0), self.limit.get("by", "first")
    if not part:
      title = "%s - Nutrimaxxer" % html.escape(query)
      q = html.escape(query, quote=True)
      extra = "".join('\n<input type="hidden" name="%s" value="%s">' % (k, v)
                      for k, v in self.limit.items())
      form = FORM % {"query": q, "autofocus": "", "extra": extra}
      limit = LIMIT_FORM % dict(
          {b: " selected" if b == by else "" for b in LIMIT_BY},
          open=" open" if lim else "", query=q, lim=lim or 3,
          off=' <a href="%s">no limit</a>' % html.escape(search_link(query)) if lim else "")
      self.write(HEAD % {"title": title} +
                 RESULTS_TOP % {"form": form, "syntax": syntax_list(), "limit": limit})

    began = time.monotonic()
    args = [self.config.find_expr] + (["-l", "%s:%d" % (by, lim)] if lim else [])
    with self.server.searches:  # a few at a time; each can use a lot of memory
      proc = subprocess.Popen(
          args + [self.config.index, query],
          stdout=subprocess.PIPE, stderr=subprocess.PIPE,
          env=dict(os.environ, NUTRIMATIC_MAX_NODES=str(comp)),
          preexec_fn=self.config.limit_child)
      try:
        end = self.stream(proc, query, start, num, comp, part)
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

  def client_gone(self):
    """Whether the browser has closed the connection."""
    try:
      ready, _, _ = select.select([self.connection], [], [], 0)
      return bool(ready) and self.connection.recv(1, socket.MSG_PEEK) == b""
    except OSError:
      return True

  def stream(self, proc, query, start, num, comp, part):
    """Writes results; returns the closing status (with {time})."""
    rn = 0
    for line in proc.stdout:
      line = line.decode("utf-8", "replace").rstrip("\n")
      score, _, text = line.partition(" ")
      if score == "#":
        # (Searches that find little run a long time between results, and
        # one the browser left would otherwise hold its slot until done.)
        if self.client_gone():
          return ""
        if int(text) >= comp:  # node limit
          harder = "even harder" if comp > MAX_COMPUTATION else "harder"
          return ("%s &middot; {time} &middot; computation limit reached "
                  "&middot; <a href=\"%s\">try %s &raquo;</a>"
                  % (count(rn), html.escape(search_link(query, comp=comp * 2, **self.limit)),
                     harder))
        if not part:  # (scripts don't run in a "more" batch)
          self.write(PROGRESS % (100 * int(text) // comp))
        continue
      if rn >= start + num:
        link = search_link(query, start=start + num, num=num, comp=comp, **self.limit)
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

  def send_text(self, text, status=200, content_type="text/html; charset=utf-8"):
    body = text.encode("utf-8")
    try:
      self.send_response(status)
      self.send_header("Content-Type", content_type)
      self.send_header("Content-Length", str(len(body)))
      self.end_headers()
      if self.command != "HEAD":
        self.wfile.write(body)
    except (BrokenPipeError, ConnectionResetError):
      pass  # (the browser went away)

  def do_HEAD(self):
    self.send_text("")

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
  parser.add_argument("--memory-mb", type=int, default=3072,
                      help="working memory limit per search, not counting the "
                           "index (default 3072)")
  parser.add_argument("--idle-exit", type=int, default=0, metavar="SECONDS",
                      help="exit after this long without requests (for systemd "
                           "socket activation, which starts it again on demand)")
  parser.add_argument("--suggestions", metavar="FILE",
                      help="where the home page's suggestions box saves what "
                           "people send (default suggestions.jsonl next to the "
                           "index; \"none\" for no suggestions box); they're "
                           "also posted to the Discord webhook in "
                           "$NUTRIMAXXER_WEBHOOK, if set")
  parser.add_argument("--quiet", action="store_true", help="don't log requests")
  config = parser.parse_args()
  if not config.find_expr or not config.index:
    parser.error("needs --find-expr and --index (or $NUTRIMATIC_FIND_EXPR "
                 "and $NUTRIMATIC_INDEX)")
  for path in (config.find_expr, config.index):
    if not os.path.isfile(path):
      parser.error("not found: %s" % path)
  if config.suggestions is None:
    config.suggestions = os.path.join(os.path.dirname(os.path.abspath(config.index)),
                                      "suggestions.jsonl")
  elif config.suggestions.lower() == "none":
    config.suggestions = None
  # A Discord webhook to post suggestions to (see post_to_discord).
  config.webhook = os.environ.get("NUTRIMAXXER_WEBHOOK", "").strip() or None
  if config.webhook and not config.webhook.startswith("https://"):
    parser.error("$NUTRIMAXXER_WEBHOOK must be an https:// URL")

  def limit_child():
    signal.signal(signal.SIGPIPE, signal.SIG_DFL)
    resource.setrlimit(resource.RLIMIT_CPU, (config.cpu_seconds, config.cpu_seconds + 5))
    # (RLIMIT_DATA, not RLIMIT_AS: the index is mapped into memory, and its
    # 1.4 GB would count against an address-space limit.)
    limit = config.memory_mb * 1024 * 1024
    resource.setrlimit(resource.RLIMIT_DATA, (limit, limit))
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
