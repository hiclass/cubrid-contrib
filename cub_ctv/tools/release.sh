#!/bin/sh
# release.sh - build and package a cub_ctv release for GitHub Releases.
#
# usage: sh tools/release.sh <version>      e.g. 0.1, 0.1.1, 0.2.0-rc1 (no leading "v")
#
#   1. builds musl from its pinned official source (SHA-256 checked, cached)
#   2. builds cub_ctv with build.sh against it, --version = <version>
#   3. checks the binary: version, fully static, no glibc kernel floor
#   4. writes dist/: cub_ctv, cub_ctv-<version>-linux-x86_64.tar.gz, a .sha256
#      of each, and RELEASE_NOTES-<version>.md ("Changes" is filled in by hand)
#
# Nothing is published.  A pushed tag cub_ctv-v<version> makes
# .github/workflows/cub_ctv-release.yml run this script and open a draft release.
# Environment: CTV_CACHE_DIR (default ~/.cache/cub_ctv-toolchain).
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
die() { echo "release: $*" >&2; exit 1; }

case "${1:-}" in
  -h|--help) sed -n '2,/^set -eu/{/^#/p;}' "$0"; exit 0 ;;
esac
[ $# -eq 1 ] || die "one argument: the version, e.g. sh tools/release.sh 0.1"
VERSION=$1
[ "$(printf '%s\n' "$VERSION" | wc -l)" -eq 1 ] || die "bad version"
printf '%s\n' "$VERSION" | grep -Eq '^[0-9]+\.[0-9]+(\.[0-9]+)?(-[0-9A-Za-z.]+)?$' \
  || die "version must look like 0.1, 0.1.1 or 0.2.0-rc1 (got '$VERSION')"
for c in gcc make curl tar gzip sha256sum readelf strip; do
  command -v $c >/dev/null 2>&1 || die "$c not found"
done

MUSL=1.2.6
MUSL_SHA256=d585fd3b613c66151fc3249e8ed44f77020cb5e6c1e635a616d3f9f82460512a
CACHE=${CTV_CACHE_DIR:-${XDG_CACHE_HOME:-$HOME/.cache}/cub_ctv-toolchain}
TC=$CACHE/musl-$MUSL
TAG=cub_ctv-v$VERSION
NAME=cub_ctv-$VERSION
TARBALL=$NAME-linux-x86_64.tar.gz
DIST=$ROOT/dist
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "== 1. musl $MUSL"
if [ ! -x "$TC/bin/musl-gcc" ]; then
  mkdir -p "$CACHE"
  for u in https://musl.libc.org/releases https://sources.buildroot.net/musl; do
    curl -fsSL --connect-timeout 20 --max-time 300 -o "$WORK/musl.tar.gz" "$u/musl-$MUSL.tar.gz" && break
    echo "  cannot download from $u" >&2
  done
  echo "$MUSL_SHA256  $WORK/musl.tar.gz" | sha256sum -c - >/dev/null || die "musl source: missing or wrong SHA-256"
  tar -xzf "$WORK/musl.tar.gz" -C "$WORK"
  (cd "$WORK/musl-$MUSL" && ./configure --prefix="$TC" --disable-shared && make -j"$(nproc)" && make install) \
    > "$WORK/musl.log" 2>&1 || { tail -30 "$WORK/musl.log" >&2; die "musl build failed"; }
  cmp -s "$WORK/musl-$MUSL/COPYRIGHT" "$ROOT/LICENSES/musl-COPYRIGHT" || die "LICENSES/musl-COPYRIGHT differs from musl $MUSL"
fi
echo "  ok  $TC"

echo "== 2. build"
mkdir -p "$DIST" "$WORK/$NAME/docs" "$WORK/$NAME/LICENSES"
MUSL_GCC="$TC/bin/musl-gcc" CTV_VERSION="$VERSION" sh "$ROOT/build.sh"
BIN=$WORK/$NAME/cub_ctv
cp "$ROOT/cub_ctv" "$BIN"
strip "$BIN"

echo "== 3. check"
[ "$("$BIN" --version)" = "cub_ctv $VERSION" ] || die "--version is not $VERSION"
"$BIN" --help >/dev/null || die "--help failed"
readelf -lW "$BIN" > "$WORK/seg"
readelf -nW "$BIN" > "$WORK/note"
grep -q ' LOAD ' "$WORK/seg" || die "readelf shows no segments"
! grep -q INTERP "$WORK/seg" || die "the binary is not static"
! grep -q NT_GNU_ABI_TAG "$WORK/note" || die "the binary has a glibc kernel floor (not a musl build)"
echo "  ok  $("$BIN" --version), static, no kernel floor, $(wc -c < "$BIN") bytes"

echo "== 4. package"
cp "$ROOT/LICENSE" "$ROOT/NOTICE" "$ROOT/README.md" "$ROOT/t9-replay.gif" "$WORK/$NAME/"
cp "$ROOT/LICENSES/musl-COPYRIGHT" "$WORK/$NAME/LICENSES/"
cp "$ROOT"/docs/*.md "$WORK/$NAME/docs/"
chmod 755 "$BIN"
# the same input gives the same archive: fixed names, owners and times
MTIME=${SOURCE_DATE_EPOCH:-$(git -C "$ROOT" log -1 --format=%ct 2>/dev/null || date +%s)}
rm -f "$DIST/cub_ctv" "$DIST"/cub_ctv-*.tar.gz "$DIST"/*.sha256 "$DIST"/RELEASE_NOTES-*.md
tar -C "$WORK" --sort=name --owner=0 --group=0 --numeric-owner --mode=u+w,go-w --mtime="@$MTIME" \
  -cf - "$NAME" | gzip -9n > "$DIST/$TARBALL"
cp "$BIN" "$DIST/cub_ctv"
cd "$DIST"
sha256sum cub_ctv > cub_ctv.sha256
sha256sum "$TARBALL" > "$TARBALL.sha256"
URL=https://github.com/${GITHUB_REPOSITORY:-CUBRID/cubrid-contrib}/releases/download/$TAG
cat > "RELEASE_NOTES-$VERSION.md" <<NOTES
# cub_ctv $VERSION

CUBRID critical section viewer: shows who holds and who waits for the server's critical sections, without connecting to the server.

## Changes

<!-- fill in before publishing -->
-

## Install

One static Linux x86-64 binary (musl $MUSL); nothing else to install.

\`\`\`sh
curl -LO $URL/cub_ctv
curl -LO $URL/cub_ctv.sha256
sha256sum -c cub_ctv.sha256 && chmod +x cub_ctv && ./cub_ctv --version
\`\`\`

| File | Contents |
|---|---|
| \`cub_ctv\` | the binary alone |
| \`$TARBALL\` | the binary with LICENSE, NOTICE, LICENSES/musl-COPYRIGHT, README.md and docs/ |

\`\`\`
$(cat cub_ctv.sha256 "$TARBALL.sha256")
\`\`\`
NOTES
ls -l "$DIST"
