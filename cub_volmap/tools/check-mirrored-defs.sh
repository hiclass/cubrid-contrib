#!/bin/sh
#
# Copyright 2016 CUBRID Corporation
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.
#
# check-mirrored-defs.sh - verify that every engine definition this tool holds a copy of is in tools/mirrored-defs.txt.
#
# Usage:
#   sh tools/check-mirrored-defs.sh      # offline; run by update-headers.sh --check as well
#
# 1. every struct, union, enum, constant and scalar typedef of src/ondisk/storage_ondisk_layout.hpp is listed
# 2. every upper-case name of the vendored on-disk headers that src/ uses is listed, or belongs to a listed enum
# 3. every "[mirror: NAME]" comment in src/ is listed, and every listed copy still exists
# A copy in another source file without a "[mirror: NAME]" comment cannot be detected.
#
# Exit codes: 0 complete, 1 the list and the tree disagree
set -eu
ROOT=$(cd "$(dirname "$0")/.." && pwd)
LIST="$ROOT/tools/mirrored-defs.txt"
DEFS="$ROOT/tools/mirrored-defs.awk"
LAYOUT=src/ondisk/storage_ondisk_layout.hpp
HDR=third_party/cubrid_headers
TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-defs.XXXXXX")
trap 'rm -rf "$TMP"' EXIT
cd "$ROOT"

awk '!/^#/ && NF && $1 != "ignore" { print $1, $2, $3, $4 }' "$LIST" > "$TMP/rows"
awk '$1 == "ignore" { print $2 }' "$LIST" | sort -u > "$TMP/ignored"
awk 'NF != 4 { print "malformed line: " $0 }' "$TMP/rows" > "$TMP/err"
[ -s "$TMP/rows" ] || echo "no entry in $LIST" >> "$TMP/err"

# 1. storage_ondisk_layout.hpp
awk '/^enum +(class|struct) +[A-Za-z_0-9]+/ { n = $3; sub(/[^A-Za-z_0-9].*/, "", n); print n; next }
     /^(struct|union|enum) +[A-Za-z_0-9]+ *$/ || /^(struct|union|enum) +[A-Za-z_0-9]+ *(:.*)?[{]/ { print $2 }
     /^[}] *[A-Za-z_0-9]+ *;/ { sub(/^[}] */, ""); sub(/ *;.*/, ""); print }
     /^# *define +[A-Za-z_0-9]+[ \t(]+[^ \t]/ { n = $0; sub(/^# *define +/, "", n); sub(/[^A-Za-z_0-9].*/, "", n); print n }
     /^typedef / && !/^typedef +(struct|union|enum)/ { n = $0; sub(/ *;.*/, "", n); sub(/.*[ *]/, "", n); print n }
     /^(static +|inline +)*const(expr)? .*=/ { n = $0; sub(/ *=.*/, "", n); sub(/.*[ *]/, "", n); print n }' "$LAYOUT" \
  | sort -u > "$TMP/have"
awk -v f="$LAYOUT" '$4 == f { print $3 }' "$TMP/rows" | sort -u > "$TMP/listed"
comm -23 "$TMP/have" "$TMP/listed" | comm -23 - "$TMP/ignored" \
  | sed "s|^|not in the list: |; s|\$| ($LAYOUT)|" >> "$TMP/err"
comm -13 "$TMP/have" "$TMP/listed" | sed "s|^|listed but gone: |; s|\$| ($LAYOUT)|" >> "$TMP/err"

# 2. vendored on-disk headers: definitions first, then the names src/ uses
find src -name '*.cpp' -o -name '*.hpp' | sort > "$TMP/srcs"
# shellcheck disable=SC2046
cat $(cat "$TMP/srcs") | tr -c 'A-Za-z0-9_' '\n' | grep -E '^[A-Z][A-Z0-9_]+$' | sort -u > "$TMP/used"
awk '$4 == "vendored" { print $1, $2 }' "$TMP/rows" > "$TMP/vend"
: > "$TMP/covered"
: > "$TMP/defined"
for h in $(cd "$HDR" && find include src -name '*.h' -o -name '*.hpp' | sort); do
  names=$(awk -v h="$h" '$2 == h { printf "%s ", $1 }' "$TMP/vend")
  awk -v NAMES="$names" -f "$DEFS" "$HDR/$h" > "$TMP/d"
  awk -F '\t' -v h="$h" '$2 == "-" { print "listed but not defined: " $1 " (" h ")" }' "$TMP/d" >> "$TMP/err"
  # enumerators of a listed enum, and the upper-case typedef of a listed tag
  awk -F '\t' '{ print $1 } $2 ~ /^(enum)?[ A-Za-z_0-9]*[{][A-Z_0-9]+[=,}]/ { gsub(/=[^,}]*/, "", $2); print $2 }' "$TMP/d" \
    | tr -c 'A-Za-z0-9_' '\n' >> "$TMP/covered"
  for n in $names; do
    sed -n "s/^ *typedef  *\(struct\|union\|enum\)  *$n  *\([A-Z][A-Z0-9_]*\) *;.*/\2/p" "$HDR/$h" >> "$TMP/covered"
  done
  # every upper-case name the header defines: macros, typedefs, enumerators
  awk '/^[ \t]*#[ \t]*define[ \t]/ { n = $0; sub(/^[ \t]*#[ \t]*define[ \t]+/, "", n); sub(/[^A-Za-z_0-9].*/, "", n); print n; next }
       /^[ \t]*typedef .*;/ || /^[}] *[A-Z]/ { n = $0; sub(/ *;.*/, "", n); sub(/.*[ *}]/, "", n); print n; next }
       /^[ \t]*[A-Z][A-Z0-9_]+[ \t]*(=[^,;]*)?(,|\/\*|$)/ { n = $0; sub(/^[ \t]+/, "", n); sub(/[^A-Za-z_0-9].*/, "", n); print n }' \
    "$HDR/$h" | grep -E '^[A-Z][A-Z0-9_]+$' | sort -u | comm -12 - "$TMP/used" | sed "s|\$| $h|" >> "$TMP/defined"
done
sort -u "$TMP/covered" > "$TMP/cov"
awk '{ print $1 }' "$TMP/rows" "$TMP/ignored" | sort -u >> "$TMP/cov"
awk 'NR == FNR { ok[$1] = 1; next } !($1 in ok) { print "not in the list: " $1 " (" $2 ")" }' \
  "$TMP/cov" "$TMP/defined" >> "$TMP/err"

# 3. marked copies in the other source files
: > "$TMP/marks"
while read -r f; do
  awk -v f="$f" '{ while (match($0, /\[mirror: [A-Za-z_0-9]+\]/)) {
      print substr($0, RSTART + 9, RLENGTH - 10), f; $0 = substr($0, RSTART + RLENGTH) } }' "$f" >> "$TMP/marks"
done < "$TMP/srcs"
sort -u "$TMP/marks" > "$TMP/m"
awk -v l="$LAYOUT" '$4 != l && $4 != "vendored" { print $1, $4 }' "$TMP/rows" | sort -u > "$TMP/l"
comm -23 "$TMP/m" "$TMP/l" | sed 's|^\([^ ]*\) \(.*\)|not in the list: [mirror: \1] (\2)|' >> "$TMP/err"
comm -13 "$TMP/m" "$TMP/l" | sed 's|^\([^ ]*\) \(.*\)|listed but no [mirror: \1] comment (\2)|' >> "$TMP/err"
awk -v l="$LAYOUT" '$4 != l && $4 != "vendored"' "$TMP/rows" | while read -r _ _ t f; do
  grep -qw -- "$t" "$f" 2>/dev/null || echo "listed but gone: $t ($f)" >> "$TMP/err"
done

if [ -s "$TMP/err" ]; then
  sed 's/^/mirrored-defs: /' "$TMP/err" >&2
  exit 1
fi
echo "mirrored-defs: $(wc -l < "$TMP/rows" | tr -d ' ') definitions listed, no copy missing"
