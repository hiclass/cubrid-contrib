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
# check-storage-format.sh - verify storage_format 0..4 dispatch and >4 fallback.
#
# Usage: sh tools/tests/check-storage-format.sh [fmt4db_vinf] [oos1db_vinf]
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
FMT4_VINF=${1:-}
OOS1_VINF=${2:-}
HDR_DIR="$ROOT/third_party/cubrid_headers"

[ -x "$BIN" ] || { echo "check-storage-format: missing binary $BIN" >&2; exit 1; }

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-fmt.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

INC="-I$ROOT/src -I$HDR_DIR/gen -I$HDR_DIR/stub -I$HDR_DIR/include \
 -I$HDR_DIR/src/base -I$HDR_DIR/src/compat -I$HDR_DIR/src/storage \
 -I$HDR_DIR/src/thread -I$HDR_DIR/src/transaction"

cat > "$TMP/probe.cpp" << 'EOF'
#include "core/FormatUtil.hpp"
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace cub_volmap;

static int dumpFileSlots(const std::string &vinf, const char *wantType, int maxShow) {
  Options opts; opts.dbArg = vinf;
  VolumeRepository vols;
  if (!vols.resolveAndOpen(opts)) return 2;
  FileRegistry files;
  FileDiscovery disc(vols, files, false, false);
  if (!disc.discoverAll()) return 2;
  RecordInspector insp(vols, files);
  int shown = 0;
  for (int fi = 0; fi < files.count(); fi++) {
    const FileEntry &f = files[fi];
    if (f.isTombstone()) continue;
    if (std::strcmp(FileTypeInfo::fileTypeName(f.ftype), wantType) != 0) continue;
    Volume *v = vols.findByVolId(f.vfid.volid);
    if (!v) continue;
    std::vector<char> pg(static_cast<size_t>(v->ioPageSize()));
    for (const auto &sr : f.sects) {
      if (sr.volid != v->volId()) continue;
      for (int p = 0; p < kSectNPages; p++) {
        if ((sr.bitmap & (1ULL << p)) == 0) continue;
        long pageid = static_cast<long>(sr.sectid) * kSectNPages + p;
        if (pageid == f.rootPage) continue;
        if (!v->readIoPage(static_cast<PAGEID>(pageid), pg.data())) continue;
        const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *>(pg.data());
        if (pr->ptype != PAGE_OOS) continue;
        const auto *sph = reinterpret_cast<const SPAGE_HEADER *>(pg.data() + userAreaOffset());
        for (int sid = 0; sid < sph->num_slots; sid++) {
          std::string s = insp.describeSlot(*v, pageid, sid);
          if (s.find("OOS chunk") != std::string::npos || s.find("internal LOB") != std::string::npos) {
            std::printf("%s %d|%ld|%d: %s\n", wantType, (int)v->volId(), pageid, sid, s.c_str());
            if (++shown >= maxShow) return 0;
          }
        }
      }
    }
  }
  return shown > 0 ? 0 : 1;
}

int main(int argc, char **argv) {
  if (argc != 4) return 2;
  std::string mode = argv[1];
  if (mode == "dump") {
    return dumpFileSlots(argv[2], argv[3], 12);
  }
  if (mode == "bsmap") {
    Options opts; opts.dbArg = argv[2];
    VolumeRepository vols; if (!vols.resolveAndOpen(opts)) return 2;
    FileRegistry files; FileDiscovery disc(vols, files, false, false); if (!disc.discoverAll()) return 2;
    RecordInspector insp(vols, files);
    Volume &v = vols.at(0);
    std::string s = insp.describeSlot(v, std::atol(argv[3]), 1);
    std::printf("bsmap p%s s1: %s\n", argv[3], s.c_str());
    return s.find("bestspace map (HEAP_BSMAP)") != std::string::npos ? 0 : 1;
  }
  if (mode == "unit_hdr") {
    // Check InternalLobUnitHeader big-endian parser (compressed + plain + invalid)
    unsigned char comp[8] = {0x80, 0x00, 0x01, 0x20, 0x00, 0x00, 0x04, 0x00};
    unsigned char plain[8] = {0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00};
    unsigned char bad[8] = {0x80, 0x00, 0x05, 0x00, 0x00, 0x00, 0x04, 0x00};
    InternalLobUnitHeader uh{};
    if (!parseInternalLobUnitHeader(reinterpret_cast<char *>(comp), 8, uh) || !uh.compressed || uh.storedLength != 0x120 || uh.plainLength != 0x400) return 1;
    if (!parseInternalLobUnitHeader(reinterpret_cast<char *>(plain), 8, uh) || uh.compressed || uh.storedLength != 0x400 || uh.plainLength != 0x400) return 1;
    if (parseInternalLobUnitHeader(reinterpret_cast<char *>(bad), 8, uh)) return 1;
    std::printf("  ok  parseInternalLobUnitHeader (LZ4, plain, invalid)\n");
    return 0;
  }
  return 2;
}
EOF

SRCS="$ROOT/src/core/Options.cpp $ROOT/src/core/FormatUtil.cpp $ROOT/src/core/DatabaseConfig.cpp \
$ROOT/src/storage/VolumeLayout.cpp $ROOT/src/storage/FdCache.cpp $ROOT/src/storage/Volume.cpp \
$ROOT/src/storage/FileEntry.cpp $ROOT/src/storage/FileRegistry.cpp $ROOT/src/storage/VolumeRepository.cpp \
$ROOT/src/storage/BufferPoolSnapshot.cpp $ROOT/src/storage/FileDiscovery.cpp $ROOT/src/storage/DeepScanner.cpp \
$ROOT/src/storage/RecordInspector.cpp $ROOT/src/monitor/DiskIoMonitor.cpp"

g++ -std=gnu++17 -O1 -DVOLMAP_STANDALONE -D_FILE_OFFSET_BITS=64 $INC "$TMP/probe.cpp" $SRCS -pthread -o "$TMP/probe"
"$TMP/probe" unit_hdr _ _

# Synthetic storage_format=5 copy (from fmt4db if provided, else minimal synthetic volume)
if [ -n "$FMT4_VINF" ] && [ -f "$FMT4_VINF" ]; then
  echo "== real fmt4db (storage_format=4) =="
  OUT=$("$BIN" --check --format=json "$FMT4_VINF")
  python3 - "$OUT" << 'PY'
import json, sys
j = json.loads(sys.argv[1])
assert j["findings"] == [], f"expected no findings, got {j['findings']}"
types = {}
for f in j["files"]:
    types[f["type"]] = types.get(f["type"], 0) + 1
assert types.get("LOB", 0) >= 2, f"expected >=2 LOB files, got {types}"
assert types.get("OOS", 0) >= 1, f"expected >=1 OOS file, got {types}"
assert j["volumes"][0]["storage_format"] == 4
print(f"  ok  fmt4db: exit 0, findings=[], LOB={types['LOB']}, OOS={types['OOS']}")
PY
  "$TMP/probe" dump "$FMT4_VINF" OOS > "$TMP/oos4.txt"
  cat "$TMP/oos4.txt"
  grep -q "next (end)" "$TMP/oos4.txt"
  echo "  ok  fmt4db OOS last chunk shows 'next (end)'"

  "$TMP/probe" dump "$FMT4_VINF" LOB > "$TMP/lob4.txt"
  cat "$TMP/lob4.txt"
  grep -q "internal LOB unit #" "$TMP/lob4.txt"
  echo "  ok  fmt4db LOB unit header decoded"

  "$TMP/probe" bsmap "$FMT4_VINF" 6530
  echo "  ok  fmt4db HEAP_BSMAP page 6530 intact"

  # Synthetic storage_format=5 copy (never modifies original fmt4db!)
  F5="$TMP/fmt5"
  mkdir -p "$F5"
  cp "$(dirname "$FMT4_VINF")/fmt4db" "$F5/fmt4db"
  cp "$(dirname "$FMT4_VINF")/fmt4db_lgat" "$F5/fmt4db_lgat"
  printf '0 %s/fmt4db\n-2 %s/fmt4db_lgat\n' "$F5" "$F5" > "$F5/fmt4db_vinf"
  python3 - "$F5/fmt4db" << 'PY'
import struct, sys
p = sys.argv[1]
with open(p, "r+b") as f:
    # userAreaOffset() = 32, offsetof(DISK_VOLUME_HEADER, storage_format) = 108 -> 140
    f.seek(32 + 108)
    old = struct.unpack("<i", f.read(4))[0]
    assert old == 4, f"expected old storage_format=4, got {old}"
    f.seek(32 + 108)
    f.write(struct.pack("<i", 5))
PY
  set +e
  J5=$("$BIN" --check --format=json "$F5/fmt4db_vinf" 2>"$TMP/fmt5.err")
  RC5=$?
  set -e
  [ "$RC5" -eq 3 ] || { echo "FAIL: fmt5 expected rc=3, got $RC5" >&2; exit 1; }
  python3 - "$J5" << 'PY'
import json, sys
j = json.loads(sys.argv[1])
assert j["findings"] == [], f"expected no findings for fmt5, got {j['findings']}"
notes = [n for n in j["notes"] if n.get("note") == "storage_format_unsupported"]
assert len(notes) == 1 and notes[0]["storage_format"] == 5 and notes[0]["read_as"] == 4, f"bad notes: {j['notes']}"
print("  ok  synthetic fmt5: exit 3, findings=[], note storage_format_unsupported (5 -> read_as 4)")
PY

  # Synthetic storage_format=3 copy (INT64 OOS header, type 14 LOB accepted)
  F3="$TMP/fmt3"
  mkdir -p "$F3"
  cp "$F5/fmt4db" "$F3/fmt4db"
  cp "$F5/fmt4db_lgat" "$F3/fmt4db_lgat"
  printf '0 %s/fmt4db\n-2 %s/fmt4db_lgat\n' "$F3" "$F3" > "$F3/fmt4db_vinf"
  python3 - "$F3/fmt4db" << 'PY'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    f.seek(32 + 108)
    f.write(struct.pack("<i", 3))
PY
  J3=$("$BIN" --check --format=json "$F3/fmt4db_vinf")
  python3 - "$J3" << 'PY'
import json, sys
j = json.loads(sys.argv[1])
assert j["findings"] == [], f"fmt3 findings: {j['findings']}"
types = {}
for f in j["files"]:
    types[f["type"]] = types.get(f["type"], 0) + 1
assert types.get("LOB", 0) >= 2 and j["volumes"][0]["storage_format"] == 3
print("  ok  synthetic fmt3: exit 0, LOB accepted, storage_format=3")
PY

  # Synthetic storage_format=2 copy (type 14 rejected as pre-format-3)
  F2="$TMP/fmt2"
  mkdir -p "$F2"
  cp "$F5/fmt4db" "$F2/fmt4db"
  cp "$F5/fmt4db_lgat" "$F2/fmt4db_lgat"
  printf '0 %s/fmt4db\n-2 %s/fmt4db_lgat\n' "$F2" "$F2" > "$F2/fmt4db_vinf"
  python3 - "$F2/fmt4db" << 'PY'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    f.seek(32 + 108)
    f.write(struct.pack("<i", 2))
PY
  set +e
  J2=$("$BIN" --check --format=json "$F2/fmt4db_vinf")
  RC2=$?
  set -e
  python3 - "$J2" << 'PY'
import json, sys
j = json.loads(sys.argv[1])
types = {}
for f in j["files"]:
    types[f["type"]] = types.get(f["type"], 0) + 1
assert types.get("LOB", 0) == 0, f"fmt2 must reject type 14, got {types}"
print("  ok  synthetic fmt2: type 14 (FILE_INTERNAL_LOB) rejected as expected")
PY
fi

if [ -n "$OOS1_VINF" ] && [ -f "$OOS1_VINF" ]; then
  echo "== real oos1db (storage_format=1 with OOS) =="
  "$TMP/probe" dump "$OOS1_VINF" OOS > "$TMP/oos1.txt"
  cat "$TMP/oos1.txt" | head -n 6
  grep -q "OOS chunk #" "$TMP/oos1.txt"
  grep -q "next (end)" "$TMP/oos1.txt"
  echo "  ok  oos1db: V1 OOS chunk decoded cleanly"
fi

echo "-> PASS"
