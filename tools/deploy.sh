#!/bin/bash
# Puts the last commit on the machine that serves Nutrimaxxer (see
# web/systemd): find-expr, web/ and web_static/.
#
#   tools/deploy.sh HOST
#
# What goes out is exactly HEAD: a clean export of it is built and tested in
# a scratch directory, so uncommitted changes and old build trees can't reach
# the site. On HOST it becomes DEST/releases/DATE-COMMIT, DEST/current is
# pointed at it, and the server is stopped (the socket unit starts the new
# one on the next request). The indexes, word lists, logs and secrets in
# DEST are left alone. To go back, point "current" at an older release:
#
#   cd DEST && ln -sfn releases/NAME current.new && mv -T current.new current
#   systemctl --user stop nutrimaxxer.service
#
# Needs meson and the build dependencies here (see README.md), and ssh
# access to HOST.
#
# Settings (environment variables):
#   DEST=services/nutrimaxxer   where it's installed on HOST (from its home)
#   SSH=ssh                     the ssh command (ssh.exe in WSL, to use
#                               Windows' keys)
#   KEEP=5                      releases kept on HOST; older ones are deleted

set -eu
if [ $# -ne 1 ] || [[ "$1" == -* ]]; then
  sed -n '2,/^$/s/^# \{0,1\}//p' "$0"; exit 1
fi
HOST=$1
DEST=${DEST:-services/nutrimaxxer}
SSH=${SSH:-ssh}
KEEP=${KEEP:-5}
SRC=$(cd "$(dirname "$0")/.." && pwd)

die() { echo "error: $*" >&2; exit 1; }

commit=$(git -C "$SRC" rev-parse --short HEAD)
name=$(date +%Y%m%d-%H%M%S)-$commit
[ -n "$(git -C "$SRC" branch -r --contains HEAD)" ] ||
  echo "warning: $commit isn't on a remote yet (git push)" >&2

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
git -C "$SRC" archive HEAD source web web_static | tar -x -C "$tmp"
echo "building $commit"
meson setup "$tmp/build" "$tmp/source" --buildtype=release > "$tmp/setup.log" ||
  { cat "$tmp/setup.log"; die "meson setup failed"; }
meson compile -C "$tmp/build" find-expr test-expr > "$tmp/compile.log" ||
  { cat "$tmp/compile.log"; die "the build failed"; }
meson test -C "$tmp/build" --no-rebuild --print-errorlogs test-expr > "$tmp/test.log" ||
  { cat "$tmp/test.log"; die "test-expr failed"; }
mkdir "$tmp/bin"
cp "$tmp/build/find-expr" "$tmp/bin/"

echo "installing releases/$name on $HOST"
tar -C "$tmp" -c bin web web_static |
  $SSH "$HOST" "mkdir -p '$DEST/releases/$name.tmp' && tar -x -C '$DEST/releases/$name.tmp'" ||
  die "couldn't copy the release to $HOST"
$SSH "$HOST" bash -s -- "$DEST" "$name" "$KEEP" <<'REMOTE' || die "couldn't switch to the release"
set -eu
cd "$1"
before=$(readlink current 2> /dev/null || echo nothing)
mv "releases/$2.tmp" "releases/$2"
ln -sfn "releases/$2" current.new && mv -T current.new current
systemctl --user --quiet stop nutrimaxxer.service ||
  echo "note: couldn't stop nutrimaxxer.service; restart the server by hand"
ls -d releases/*/ | head -n -"$3" | xargs -r rm -rf
for unit in current/web/systemd/*.service current/web/systemd/*.socket; do
  installed=~/.config/systemd/user/${unit##*/}
  [ ! -e "$installed" ] || cmp -s "$unit" "$installed" ||
    echo "note: $installed differs from this release's; to update it:" \
         "cp $PWD/$unit $installed && systemctl --user daemon-reload"
done
echo "now serving releases/$2 (before: $before)"
REMOTE
