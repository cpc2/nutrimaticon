#!/bin/bash
# Builds a full Nutrimatic index from English Wikipedia, Wikidata and English
# Wiktionary: downloads the dumps, extracts text and names, builds forward and
# reversed index pieces, and merges them into WORK/final/wiki.index and
# WORK/final/wiki.rev.index.
#
#   tools/build-index.sh WORK [STEP...]
#
# STEPs, in order (default: all of them):
#   download  fetch the dumps into WORK/dumps, checking md5 sums
#   text      Wikipedia articles -> WORK/text -> index pieces in WORK/pieces
#   names     Wikidata and Wiktionary -> phrase index pieces in WORK/names
#   merge     pieces -> WORK/merged (cutoff 2) -> WORK/final (cutoff 5)
#
# Every step can be stopped and rerun: finished work is marked with a .done
# file and skipped, so after a crash or reboot just run the same command.
#
# Settings (environment variables):
#   BIN=build        built tools (make-index, merge-indexes, ...)
#   JOBS=$(nproc)    Wikipedia parts processed at once (each runs two
#                    make-index processes; lower it if memory runs short)
#   MIRROR=https://dumps.wikimedia.org
#   WIKIDATA_MIRRORS="$MIRROR"   space-separated; the Wikidata dump is fetched
#                    over CONNECTIONS connections, spread over these mirrors
#   CONNECTIONS=4
#   ENWIKI=latest WIKIDATA=latest WIKTIONARY=latest   dump dates (YYYYMMDD);
#                    older dated dumps are deleted from the servers after a
#                    few months, so "latest" is usually what you want
#   STAGE=           a directory on a fast disk with ~15 GB free. If WORK is
#                    on a hard drive (especially an SMR one), merging hundreds
#                    of pieces straight from it is seek-bound and very slow;
#                    with STAGE set, each batch is copied there and merged.
#   MERGE_JOBS=1     batches merged at once. Each maps its ~12 GB of pieces,
#                    so more only helps with the memory to keep them cached
#                    and a fast disk (with STAGE, ~15 GB there for each).
#
# Space needed in WORK, as of late 2026: ~25 GB of Wikipedia dumps, ~160 GB
# of Wikidata dump, ~1.5 GB of Wiktionary dump, ~25 GB of text, ~105 GB of
# index pieces, ~16 GB of merged batches and ~3 GB for the final indexes.
# Everything but WORK/final can be deleted afterwards.

set -u
if [ $# -lt 1 ] || [[ "$1" == -* ]]; then
  sed -n '2,/^$/s/^# \{0,1\}//p' "$0"; exit 1
fi

SRC=$(cd "$(dirname "$0")/.." && pwd)
WORK=$(mkdir -p "$1" && cd "$1" && pwd); shift
STEPS=${*:-download text names merge}
BIN=$(cd "${BIN:-$SRC/build}" && pwd) || { echo "error: no BIN dir" >&2; exit 1; }
JOBS=${JOBS:-$(nproc)}
MIRROR=${MIRROR:-https://dumps.wikimedia.org}
WIKIDATA_MIRRORS=${WIKIDATA_MIRRORS:-$MIRROR}
CONNECTIONS=${CONNECTIONS:-4}
ENWIKI=${ENWIKI:-latest}
WIKIDATA=${WIKIDATA:-latest}
WIKTIONARY=${WIKTIONARY:-latest}
STAGE=${STAGE:-}
MERGE_JOBS=${MERGE_JOBS:-1}

for t in make-index make-phrase-index merge-indexes remove-markup extract-wikidata; do
  [ -x "$BIN/$t" ] || { echo "error: $BIN/$t not found (build first)" >&2; exit 1; }
done

log() { echo "$(date +%T) $*"; }
die() { echo "error: $*" >&2; exit 1; }

# Decompressors: the parallel ones are much faster when installed.
bz_cat() {
  if command -v lbzip2 > /dev/null; then lbzip2 -dc "$@"
  elif command -v bzip2 > /dev/null; then bzip2 -dc "$@"
  else python3 -c 'import bz2, shutil, sys
for f in sys.argv[1:]: shutil.copyfileobj(bz2.open(f), sys.stdout.buffer, 1 << 20)' "$@"
  fi
}
gz_cat() {
  if command -v pigz > /dev/null; then pigz -dc "$@"; else gzip -dc "$@"; fi
}
export -f bz_cat gz_cat

md5_of() { grep " $1\$" "$2" | cut -d' ' -f1; }

# fetch URL FILE [MD5]: download with resuming, check the md5 if known.
# (No curl --retry: combined with resuming it can write the same bytes
# twice. Each curl run resumes from the current file size instead, and curl
# refuses to resume if the server ignores the byte range.)
fetch() {
  local url=$1 file=$2 want=${3:-}
  [ -e "$file.ok" ] && return 0
  for attempt in 1 2 3 4 5; do
    until curl -sSL --fail --speed-limit 10000 --speed-time 120 -C - -o "$file" "$url"; do
      log "  $file: interrupted, resuming"; sleep 20
    done
    if [ -z "$want" ] || [ "$(md5sum < "$file" | cut -d' ' -f1)" = "$want" ]; then
      touch "$file.ok"; log "  $file ok"; return 0
    fi
    log "  $file: md5 mismatch, downloading it again"; rm -f "$file"
  done
  die "$file keeps failing its md5 check"
}
export -f fetch log die

# fetch_ranges FILE SIZE URL... : download a big file as numbered parts
# (FILE.parts/part.N), CONNECTIONS at a time, each connection owning a
# fixed set of parts. Requests are 256 MB each, and a reply is only kept if
# the server answered 206 Partial Content.
fetch_ranges() {
  local file=$1 size=$2; shift 2
  local urls=("$@") dir=$file.parts
  # The number of parts is fixed by the first run, so part boundaries stay
  # the same if a resumed run uses a different CONNECTIONS.
  local n=$(cat "$dir/count" 2>/dev/null || echo $(( CONNECTIONS * 4 )))
  local chunk=$(( (size + n - 1) / n )) step=$(( 256 * 1024 * 1024 ))
  mkdir -p "$dir"
  echo $n > "$dir/count"
  range() {  # url i
    local url=$1 i=$2 start=$(( $2 * chunk ))
    local want=$(( size - start < chunk ? size - start : chunk ))
    local part=$dir/part.$i tmp=$dir/part.$i.tmp
    while true; do
      local have=$(stat -c %s "$part" 2>/dev/null || echo 0)
      (( have == want )) && break
      (( have > want )) && { log "  part $i too big, restarting it"; rm -f "$part"; continue; }
      local from=$(( start + have )) to=$(( start + have + step - 1 ))
      (( to > start + want - 1 )) && to=$(( start + want - 1 ))
      rm -f "$tmp"
      local code=$(curl -s -L --speed-limit 10000 --speed-time 60 \
        -r $from-$to -o "$tmp" -w '%{http_code}' "$url")
      if [ "$code" = 206 ] && [ -s "$tmp" ]; then
        cat "$tmp" >> "$part"
      else
        log "  part $i: HTTP $code, retrying"; sleep 30
      fi
      rm -f "$tmp"
    done
  }
  local k
  for (( k = 0; k < CONNECTIONS; k++ )); do
    (
      url=${urls[$(( k % ${#urls[@]} ))]}
      for (( i = k; i < n; i += CONNECTIONS )); do range "$url" $i; done
    ) &
  done
  wait
}

# Prints the parts of the Wikidata dump in order.
cat_wikidata() {
  local dir=$WORK/dumps/wikidata.json.gz.parts
  local n=$(cat "$dir/count") i
  for (( i = 0; i < n; i++ )); do cat "$dir/part.$i"; done
}

# dump_date NAME DATE: turns "latest" into the date of the current dump
# (read from its md5 list), and remembers it in WORK/dumps/NAME-date so a
# run resumed after a newer dump comes out carries on with the same one.
dump_date() {
  local name=$1 date=$2
  if [ -s "$name-date" ]; then cat "$name-date"; return; fi
  if [ "$date" = latest ]; then
    date=$(curl -sSfL "$MIRROR/$name/latest/$name-latest-md5sums.txt" |
           grep -oE "$name-[0-9]{8}-" | head -n 1 | grep -oE '[0-9]{8}') ||
      die "can't find the date of the latest $name dump"
  fi
  echo "$date" | tee "$name-date"
}

step_download() {
  mkdir -p "$WORK/dumps" && cd "$WORK/dumps"
  ENWIKI=$(dump_date enwiki "$ENWIKI") || exit 1
  WIKTIONARY=$(dump_date enwiktionary "$WIKTIONARY") || exit 1
  local enwiki=$MIRROR/enwiki/$ENWIKI
  log "download: Wikipedia articles ($enwiki)"
  [ -s enwiki-md5sums.txt ] ||
    curl -sSfL -o enwiki-md5sums.txt "$enwiki/enwiki-$ENWIKI-md5sums.txt" ||
    die "can't get $enwiki/enwiki-$ENWIKI-md5sums.txt"
  grep -oE "enwiki-$ENWIKI-pages-articles[0-9]+\.xml-p[0-9]+p[0-9]+\.bz2" \
    enwiki-md5sums.txt | sort -u > enwiki-parts.txt
  [ -s enwiki-parts.txt ] || die "no article parts listed in enwiki-md5sums.txt"
  log "  $(wc -l < enwiki-parts.txt) parts"
  export enwiki
  # Two at a time: Wikimedia limits connections per client.
  < enwiki-parts.txt xargs -P 2 -I{} bash -c \
    'fetch "$enwiki/{}" "{}" "$(grep " {}\$" enwiki-md5sums.txt | cut -d" " -f1)"' ||
    die "Wikipedia download failed"

  local wikt=$MIRROR/enwiktionary/$WIKTIONARY
  local wname=enwiktionary-$WIKTIONARY-pages-articles.xml.bz2
  log "download: Wiktionary ($wikt)"
  curl -sSfL -o wikt-md5sums.txt "$wikt/enwiktionary-$WIKTIONARY-md5sums.txt" || true
  fetch "$wikt/$wname" wiktionary.xml.bz2 "$(md5_of $wname wikt-md5sums.txt 2>/dev/null)"

  local path=wikidatawiki/entities/$WIKIDATA/wikidata-$WIKIDATA-all.json.gz
  [ "$WIKIDATA" = latest ] && path=wikidatawiki/entities/latest-all.json.gz
  log "download: Wikidata ($MIRROR/$path)"
  if [ ! -e wikidata.json.gz.ok ]; then
    local size=$(curl -sSfIL "$MIRROR/$path" | tr -d '\r' |
                 awk 'tolower($1) == "content-length:" { n = $2 } END { print n }')
    [ -n "$size" ] || die "can't get the size of $MIRROR/$path"
    # "latest" has no date in its name: if it changed since the download
    # started, the parts already fetched belong to the old dump.
    local old=$(cat wikidata.json.gz.parts/size 2>/dev/null)
    [ -z "$old" ] || [ "$old" = "$size" ] || die "the Wikidata dump changed since" \
      "the download started; delete $WORK/dumps/wikidata.json.gz.parts and rerun"
    mkdir -p wikidata.json.gz.parts && echo "$size" > wikidata.json.gz.parts/size
    log "  $(( size / 1000000000 )) GB over $CONNECTIONS connections"
    local urls=() m
    for m in $WIKIDATA_MIRRORS; do urls+=("$m/$path"); done
    fetch_ranges wikidata.json.gz "$size" "${urls[@]}"
    local got=$(du -cb wikidata.json.gz.parts/part.* | tail -n 1 | cut -f1)
    [ "$got" = "$size" ] || die "Wikidata parts add up to $got bytes, not $size"
    # The md5 list is only published for dated dumps, and is deleted with
    # them; if it's missing, gzip's own checksum is verified while
    # extracting (names step).
    local want=""
    if [ "$WIKIDATA" != latest ]; then
      want=$(curl -sSfL "$MIRROR/wikidatawiki/entities/$WIKIDATA/md5sums.txt" |
             grep "${path##*/}" | cut -d' ' -f1)
    fi
    if [ -n "$want" ]; then
      log "  checking md5"
      [ "$(cat_wikidata | md5sum | cut -d' ' -f1)" = "$want" ] ||
        die "Wikidata md5 mismatch: delete $WORK/dumps/wikidata.json.gz.parts and rerun"
    fi
    touch wikidata.json.gz.ok
  fi
  log "download: done"
}

one_part() {  # dump part -> text -> forward and reversed index pieces
  local f=$1
  local n=$(echo "$f" | sed -E 's/.*articles([0-9]+)\.xml-p([0-9]+)p.*/\1_\2/')
  if [ ! -e "$WORK/text/$n.done" ]; then
    bz_cat "$WORK/dumps/$f" | "$BIN/remove-markup" > "$WORK/text/$n.txt" ||
      die "text extraction failed for $f"
    touch "$WORK/text/$n.done"
  fi
  if [ ! -e "$WORK/pieces/$n.done" ]; then
    (cd "$WORK/pieces/fwd" && rm -f p$n.*.index &&
     "$BIN/make-index" p$n < "$WORK/text/$n.txt") & local fwd=$!
    (cd "$WORK/pieces/rev" && rm -f p$n.*.index &&
     "$BIN/make-index" -r p$n < "$WORK/text/$n.txt") & local rev=$!
    wait $fwd && wait $rev || die "make-index failed for $f"
    touch "$WORK/pieces/$n.done"
  fi
  log "  $n done"
}
export -f one_part
export WORK BIN

step_text() {
  [ -e "$WORK/dumps/enwiki-parts.txt" ] || die "run the download step first"
  mkdir -p "$WORK/text" "$WORK/pieces/fwd" "$WORK/pieces/rev"
  log "text: $(wc -l < "$WORK/dumps/enwiki-parts.txt") parts, $JOBS at a time"
  < "$WORK/dumps/enwiki-parts.txt" xargs -P "$JOBS" -I{} bash -c 'one_part {}' ||
    die "text step failed"
  log "text: done"
}

step_names() {
  [ -e "$WORK/dumps/wikidata.json.gz.ok" ] && [ -e "$WORK/dumps/wiktionary.xml.bz2.ok" ] ||
    die "run the download step first"
  mkdir -p "$WORK/names" && cd "$WORK/names"
  if [ ! -e wikidata.done ]; then
    log "names: Wikidata (mostly decompression; an hour or more)"
    cat_wikidata | gz_cat | "$BIN/extract-wikidata" > wikidata.tsv 2> wikidata.log
    local status=("${PIPESTATUS[@]}")
    tail -n 1 wikidata.log
    [ "${status[1]}" = 0 ] || die "the Wikidata dump is corrupt (gzip check failed):" \
      "delete $WORK/dumps/wikidata.json.gz.* and rerun"
    [ "${status[2]}" = 0 ] || die "extract-wikidata failed"
    touch wikidata.done
  fi
  if [ ! -e wiktionary.done ]; then
    log "names: Wiktionary"
    bz_cat "$WORK/dumps/wiktionary.xml.bz2" |
      python3 -I "$SRC/source/extract-wiktionary.py" > wiktionary.tsv || die "Wiktionary extraction failed"
    touch wiktionary.done
  fi
  if [ ! -e phrases.done ]; then
    log "names: phrase index pieces"
    rm -f wd.*.index rwd.*.index wikt.*.index rwikt.*.index
    # -w 5: every name survives the final cutoff of 5.
    local pids=() p
    "$BIN/make-phrase-index" -w 5 wd < wikidata.tsv & pids+=($!)
    "$BIN/make-phrase-index" -r -w 5 rwd < wikidata.tsv & pids+=($!)
    "$BIN/make-phrase-index" -w 5 wikt < wiktionary.tsv & pids+=($!)
    "$BIN/make-phrase-index" -r -w 5 rwikt < wiktionary.tsv & pids+=($!)
    for p in "${pids[@]}"; do wait $p || die "make-phrase-index failed"; done
    touch phrases.done
  fi
  log "names: done"
}

merge_batch() {  # direction digit: the pieces whose number ends in the digit
  local d=$1 x=$2
  local out=$WORK/merged/$d/m.$x.index
  [ -e "$out.done" ] && return 0
  local inputs=("$WORK/pieces/$d/"p*$x.index)
  [ -e "${inputs[0]}" ] || return 0
  log "merge: $d batch $x (${#inputs[@]} pieces)"
  rm -f "$out"
  if [ -n "$STAGE" ]; then
    local s=$STAGE/nutrimatic-merge-$d-$x
    rm -rf "$s" && mkdir -p "$s" && cp "${inputs[@]}" "$s/" || die "can't stage in $STAGE"
    (cd "$s" && "$BIN/merge-indexes" 2 p*.index m.index) || die "merge failed"
    cp "$s/m.index" "$out" && rm -rf "$s" || die "can't copy the merged batch back"
  else
    "$BIN/merge-indexes" 2 "${inputs[@]}" "$out" || die "merge failed"
  fi
  touch "$out.done"
}

merge_final() {  # direction: its batches and the names -> the final index
  local d=$1 out=$WORK/final/wiki.index wd=wd wikt=wikt
  [ $d = rev ] && out=$WORK/final/wiki.rev.index wd=rwd wikt=rwikt
  [ -e "$out.done" ] && return 0
  log "merge: final $d index"
  rm -f "$out"
  "$BIN/merge-indexes" 5 "$WORK/merged/$d/"m.?.index \
    "$WORK/names/"$wd.*.index "$WORK/names/"$wikt.*.index "$out" || die "merge failed"
  touch "$out.done"
}
export -f merge_batch merge_final
export STAGE

step_merge() {
  ulimit -n "$(ulimit -Hn)"
  local d x
  for d in fwd rev; do
    mkdir -p "$WORK/merged/$d"
    ls "$WORK/pieces/$d/" 2>/dev/null | grep -q '\.index$' ||
      die "no index pieces in $WORK/pieces/$d (run the text step)"
  done
  # Ten batches each, by the last digit of the piece number.
  for d in fwd rev; do for x in 0 1 2 3 4 5 6 7 8 9; do echo $d $x; done; done |
    xargs -P "$MERGE_JOBS" -L 1 bash -c 'merge_batch "$@"' _ || die "merge step failed"
  [ -e "$WORK/names/phrases.done" ] || die "run the names step first"
  mkdir -p "$WORK/final"
  printf '%s\n' fwd rev |
    xargs -P "$MERGE_JOBS" -L 1 bash -c 'merge_final "$@"' _ || die "merge step failed"
  log "merge: done"
  ls -l "$WORK/final/"*.index
}

for s in $STEPS; do
  case $s in
    download|text|names|merge) "step_$s" ;;
    *) die "unknown step '$s' (steps: download text names merge)" ;;
  esac
done
