#!/bin/sh
# Release build, from a clean, committed tree. Output in dist/.
#
#   scripts/package-console.sh <version>          the payload, gt7-server-<version>.elf
#   scripts/package-console.sh <version> source   gt7-ps5-src-<version>.zip and SHA256SUMS: after the console app is
#                                                 built and committed, because it knows the payload's checksum (sums.js)
set -eu

VERSION="${1:?usage: $0 <version>}"
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
DIST="$ROOT/dist"
NAME="gt7-ps5-src-$VERSION"
ELF="$DIST/gt7-server-$VERSION.elf"

[ -z "$(git -C "$ROOT" status --porcelain --untracked-files=no)" ] || { echo "uncommitted changes: commit them first"; exit 1; }
have=$(sed -n 's/^#define HS_VERSION "\(.*\)"/\1/p' "$ROOT/server/src/hs.h")
[ "$have" = "$VERSION" ] || { echo "HS_VERSION in server/src/hs.h is $have, not $VERSION"; exit 1; }
if grep -n "DIAG:" "$ROOT/server/src/patcher.c"; then echo "patcher.c still has DIAG patches"; exit 1; fi

if [ "${2:-}" = source ]; then
  grep -q "$(shasum -a 256 "$ELF" | cut -c1-64)" "$ROOT/app/gt7-server/sums.js" || { echo "the app doesn't know gt7-server-$VERSION.elf: build the app again"; exit 1; }
  git -C "$ROOT" archive --format=zip -9 --prefix="$NAME/" -o "$DIST/$NAME.zip" HEAD
  (cd "$DIST" && shasum -a 256 *-PPSA*.zip "gt7-server-$VERSION.elf" "$NAME.zip" | tee "SHA256SUMS-$VERSION")
  exit 0
fi

mkdir -p "$DIST"
make -C "$ROOT/server" -B gt7-server.elf > "$DIST/build-$VERSION.log" 2>&1 || { tail -20 "$DIST/build-$VERSION.log"; exit 1; }
cp "$ROOT/server/gt7-server.elf" "$ELF"
python3 -I "$ROOT/scripts/check-firmware.py" "$ELF"
# Nothing from the build machine may end up in a release (/home/runner is the SDK libraries' CI).
if strings -a "$ELF" | grep -E "/Users/|/home/[a-qs-z]|/home/r[a-tv-z]|$(id -un)" > /dev/null; then
  echo "the ELF contains build machine paths:"; strings -a "$ELF" | grep -E "/Users/|/home/[a-qs-z]|/home/r[a-tv-z]|$(id -un)" | sort -u | head; exit 1
fi
(cd "$DIST" && shasum -a 256 "gt7-server-$VERSION.elf")
