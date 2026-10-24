#!/bin/sh
# Release build: the console payload and its complete source.
#
#   scripts/package-console.sh <version>      output in dist/
#
#   gt7-server-<version>.elf      game patch + the game's online API, all on the console
#   gt7-ps5-src-<version>.zip     everything it is built from
set -eu

VERSION="${1:?usage: $0 <version>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIST="$ROOT/dist"
NAME="gt7-ps5-src-$VERSION"

have=$(sed -n 's/^#define HS_VERSION "\(.*\)"/\1/p' "$ROOT/server/src/hs.h")
[ "$have" = "$VERSION" ] || { echo "HS_VERSION in server/src/hs.h is $have, not $VERSION"; exit 1; }
if grep -n "DIAG" "$ROOT/server/src/patcher.c"; then echo "patcher.c still has DIAG patches"; exit 1; fi

mkdir -p "$DIST"
make -C "$ROOT/server" -B gt7-server.elf > "$DIST/build-$VERSION.log" 2>&1 || { tail -20 "$DIST/build-$VERSION.log"; exit 1; }
cp "$ROOT/server/gt7-server.elf" "$DIST/gt7-server-$VERSION.elf"
if strings -a "$DIST/gt7-server-$VERSION.elf" | grep -E "/Users/|/home/[a-qs-z]|/home/r[a-tv-z]|$(id -un)" > /dev/null; then
  echo "the ELF contains build machine paths:"; strings -a "$DIST/gt7-server-$VERSION.elf" | grep -E "/Users/|/home/[a-qs-z]|/home/r[a-tv-z]|$(id -un)" | sort -u | head; exit 1
fi

tmp="$(mktemp -d)"
out="$tmp/$NAME"
mkdir -p "$out"
git -C "$ROOT" ls-files -z -- LICENSE README.md .gitignore scripts/package-console.sh server/Makefile server/src server/content |
  (cd "$ROOT" && xargs -0 tar cf -) | (cd "$out" && tar xf -)
find "$tmp" -name .DS_Store -delete
rm -f "$DIST/$NAME.zip"
(cd "$tmp" && zip -qr -9 "$DIST/$NAME.zip" "$NAME")
rm -rf "$tmp"
(cd "$DIST" && shasum -a 256 "gt7-server-$VERSION.elf" "$NAME.zip")
