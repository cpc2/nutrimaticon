#!/bin/bash
# Compares the speed of find-expr builds on a list of queries.
#
#   tools/benchmark.sh INDEX QUERIES FIND-EXPR...
#
# Runs every query (one per line in QUERIES) with each find-expr binary and
# prints its time, peak memory and number of results. Each search is cut
# off after NODES nodes (default 1000000), so builds are compared on the
# same amount of work; TIMEOUT (default 120) seconds is a hard limit.
# tools/bench-queries.txt is a mix of anagram, pattern and suffix queries.
#
# Older find-expr builds don't support NUTRIMATIC_MAX_NODES, so the node
# limit is applied by reading the "# N" progress lines find-expr prints.

if [ $# -lt 3 ]; then sed -n '2,/^$/s/^# \{0,1\}//p' "$0"; exit 1; fi
INDEX=$1 QUERIES=$2; shift 2
NODES=${NODES:-1000000}
TIMEOUT=${TIMEOUT:-120}
[ -x /usr/bin/time ] || { echo "error: needs /usr/bin/time (apt install time)" >&2; exit 1; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

cat "$INDEX" "${INDEX%.index}.rev.index" > /dev/null 2>&1  # warm the page cache
while IFS= read -r q; do
  [ -z "$q" ] && continue
  line=$(printf "%-40s" "$q")
  i=0
  for b in "$@"; do
    i=$((i + 1))
    /usr/bin/time -f "%e %M" -o "$tmp/time" timeout "$TIMEOUT" "$b" "$INDEX" "$q" 2> /dev/null |
      awk -v limit="$NODES" '/^# / { if ($2 + 0 >= limit) exit; next } { n++ } END { print n + 0 }' > "$tmp/n"
    read -r secs kb < <(tail -n 1 "$tmp/time")
    line="$line | $i: ${secs}s $((kb / 1024))MB n=$(cat "$tmp/n")"
  done
  echo "$line"
done < "$QUERIES"
