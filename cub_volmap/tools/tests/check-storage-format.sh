#!/bin/sh
# check-storage-format.sh - storage-format dispatch checks against real databases.
#
# Usage: sh tools/tests/check-storage-format.sh <vinf> [<vinf> ...]
#
# Every expectation is computed from the database itself, never hard-coded:
#   - storage_format is read raw from the volume-0 header (page offset 140) and must
#     match volumes[].storage_format in --format=json
#   - a raw page sweep (independent of the tracker / file discovery) tallies file
#     headers by FILE_TYPE, bestspace-map heap pages by HEAP_PAGE_FLAG_BESTSPACE,
#     and OOS chunk records by their raw next_chunk_oid; the tool's files[] kinds,
#     HEAP_BSMAP slot description and "next (end)" chunk labels must agree
#   - a copy stamped storage_format = VOLMAP_MAX_STORAGE_FORMAT + 1 must open with
#     note storage_format_unsupported, no findings, exit 3
#   - a copy of a format >= 3 database stamped format 2 must reject FILE_INTERNAL_LOB (14)
#   - InternalLobUnitHeader big-endian parsing (LZ4 / plain / invalid)
#
# The databases are opened read-only; synthetic copies are made in a temp dir.
set -eu

SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)
BIN=${BIN:-$ROOT/cub_volmap}
[ -x "$BIN" ] || { echo "-> FAIL (no binary: $BIN)"; exit 1; }
[ $# -ge 1 ] || { echo "usage: $0 <vinf> [<vinf> ...]" >&2; exit 2; }

MAX_FMT=$(awk '/^#define[ \t]+VOLMAP_MAX_STORAGE_FORMAT[ \t]+[0-9]+/ { print $3; exit }' "$ROOT/src/ondisk/CubridHeaders.hpp")
case "$MAX_FMT" in ''|*[!0-9]*) echo "-> FAIL (cannot parse VOLMAP_MAX_STORAGE_FORMAT)"; exit 1;; esac

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-fmt.XXXXXX")
trap 'rm -rf "$TMP"' EXIT

echo "== storage-format checks (VOLMAP_MAX_STORAGE_FORMAT=$MAX_FMT) =="

cat > "$TMP/probe.cpp" << 'EOF'
#include "core/FormatUtil.hpp"
#include "core/Options.hpp"
#include "ondisk/CubridHeaders.hpp"
#include "storage/FileDiscovery.hpp"
#include "storage/FileRegistry.hpp"
#include "storage/RecordInspector.hpp"
#include "storage/VolumeRepository.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

using namespace cub_volmap;

/* Raw sweep: every page of every permanent volume, no tracker and no file discovery.
 * Prints key=value lines the shell compares against the tool's JSON / slot text. */
static int sweep (const std::string &vinf)
{
  Options opts; opts.dbArg = vinf;
  VolumeRepository vols;
  if (!vols.resolveAndOpen (opts)) return 2;
  FileRegistry files;
  FileDiscovery disc (vols, files, false, false);
  if (!disc.discoverAll ()) return 2;      /* only so describeSlot() can name owners */
  RecordInspector insp (vols, files);

  std::map<int, long> ftabByType;
  long flaggedPages = 0, bsmapPages = 0, bsmapOk = 0, bsmapMismatch = 0;
  long oosRecs = 0, oosLastRaw = 0, oosLastTool = 0, oosMismatch = 0;
  long lobPagesV4 = 0, lobUnitsSeen = 0, lobUnitMismatch = 0;
  int fmt = -1;
  for (int vi = 0; vi < vols.count (); vi++)
    {
      Volume &v = vols.at (vi);
      if (v.isTempPurpose ()) continue;
      if (fmt < 0) fmt = v.storageFormat ();
      const int psz = v.ioPageSize ();
      std::vector<char> pg (static_cast<size_t> (psz));
      const bool v3 = hasOosV3Header (v.storageFormat ());
      const bool units = hasInternalLobUnits (v.storageFormat ());
      for (long pageid = 0; pageid < v.totalPages (); pageid++)
	{
	  if (!v.readIoPage (static_cast<PAGEID> (pageid), pg.data ())) continue;
	  const auto *pr = reinterpret_cast<const FILEIO_PAGE_RESERVED *> (pg.data ());
	  if (pr->pageid != pageid || pr->volid != v.volId ()) continue;   /* unformatted / stale */
	  const char *ua = pg.data () + userAreaOffset ();
	  const auto *sph = reinterpret_cast<const SPAGE_HEADER *> (ua);
	  const int usz = v.userSize ();
	  auto slot = [&] (int sid, const char *&rec, int &len) -> bool {
	    const int soff = usz - static_cast<int> (sizeof (SPAGE_SLOT)) * (sid + 1);
	    if (sid < 0 || sid >= sph->num_slots || soff < static_cast<int> (sizeof (SPAGE_HEADER))) return false;
	    const auto *s = reinterpret_cast<const SPAGE_SLOT *> (ua + soff);
	    if (s->record_type == 0 /* REC_UNKNOWN */ || s->offset_to_record == 0) return false;
	    if (static_cast<int> (s->offset_to_record + s->record_length) > usz) return false;
	    rec = ua + s->offset_to_record; len = s->record_length; return true;
	  };
	  const char *rec = nullptr; int len = 0;
	  if (pr->ptype == PAGE_FTAB)
	    {
	      /* the file header page is not slotted: FILE_HEADER starts the user area */
	      const auto *fh = reinterpret_cast<const FILE_HEADER *> (ua);
	      if (fh->self.volid == v.volId () && fh->self.fileid == pageid)
		ftabByType[static_cast<int> (fh->type)]++;
	    }
	  else if (pr->ptype == PAGE_HEAP)
	    {
	      /* a map page carries a plain 40-byte HEAP_CHAIN in slot 0 (the heap header page's
	       * slot 0 is HEAP_HDR_STATS, whose bytes at the flags offset mean something else) */
	      if (slot (0, rec, len) && len == static_cast<int> (sizeof (HEAP_CHAIN)))
		{
		  const auto *ch = reinterpret_cast<const HEAP_CHAIN *> (rec);
		  if ((ch->flags & HEAP_PAGE_FLAG_BESTSPACE) != 0)
		    {
		      /* the flag always marks a page dedicated to bestspace, never one with rows
		       * (heap_page_is_bestspace); from format 2 its slot 1 also starts with "BMAP" */
		      const char *r1 = nullptr; int l1 = 0;
		      const bool rawMap = slot (1, r1, l1) && l1 >= 4
					  && (v.storageFormat () < 2 || std::memcmp (r1, "BMAP", 4) == 0);
		      flaggedPages++;
		      if (rawMap) bsmapPages++;
		      const std::string s = insp.describeSlot (v, pageid, 1);
		      const bool toolMap = s.find ("bestspace map (HEAP_BSMAP)") != std::string::npos;
		      if (rawMap && toolMap) bsmapOk++;
		      if (rawMap != toolMap)
			{
			  bsmapMismatch++;
			  if (bsmapMismatch <= 3) std::printf ("bsmap_mismatch_at=%d|%ld: raw %s, tool: %s\n", (int) v.volId (), pageid, rawMap ? "map page" : "data page", s.c_str ());
			}
		    }
		}
	    }
	  else if (pr->ptype == PAGE_OOS)
	    {
	      for (int sid = 0; sid < sph->num_slots; sid++)
		{
		  if (!slot (sid, rec, len)) continue;
		  const int hdr = v3 ? static_cast<int> (sizeof (OOS_RECORD_HEADER)) : static_cast<int> (sizeof (OOS_RECORD_HEADER_V1));
		  if (len < hdr) continue;
		  const OID *next = v3 ? &reinterpret_cast<const OOS_RECORD_HEADER *> (rec)->next_chunk_oid
				       : &reinterpret_cast<const OOS_RECORD_HEADER_V1 *> (rec)->next_chunk_oid;
		  const int chunkIdx = v3 ? reinterpret_cast<const OOS_RECORD_HEADER *> (rec)->chunk_index
					  : reinterpret_cast<const OOS_RECORD_HEADER_V1 *> (rec)->chunk_index;
		  const bool rawLast = (next->pageid == NULL_PAGEID);
		  const std::string s = insp.describeSlot (v, pageid, sid);
		  const bool isChunk = s.find ("OOS chunk") != std::string::npos || s.find ("internal LOB") != std::string::npos;
		  if (!isChunk) continue;
		  oosRecs++;
		  const bool toolLast = s.find ("next (end)") != std::string::npos;
		  if (rawLast) oosLastRaw++;
		  if (toolLast) oosLastTool++;
		  if (rawLast != toolLast)
		    {
		      oosMismatch++;
		      if (oosMismatch <= 3) std::printf ("oos_mismatch_at=%d|%ld|%d: %s\n", (int) v.volId (), pageid, sid, s.c_str ());
		    }
		  if (units && s.find ("internal LOB") != std::string::npos)
		    {
		      /* every INTERNAL_LOB_UNIT_CHUNKS-th chunk opens a unit and must show its header */
		      const bool rawUnitHead = (chunkIdx % kInternalLobUnitChunks) == 0;
		      const bool toolUnit = s.find ("internal LOB unit #") != std::string::npos;
		      lobPagesV4++;
		      if (rawUnitHead) lobUnitsSeen++;
		      if (rawUnitHead != toolUnit)
			{
			  lobUnitMismatch++;
			  if (lobUnitMismatch <= 3) std::printf ("lob_unit_mismatch_at=%d|%ld|%d: %s\n", (int) v.volId (), pageid, sid, s.c_str ());
			}
		    }
		}
	    }
	}
    }
  std::printf ("fmt=%d\n", fmt);
  for (const auto &kv : ftabByType) std::printf ("ftab_type_%d=%ld\n", kv.first, kv.second);
  std::printf ("flagged_pages=%ld\nbsmap_pages=%ld\nbsmap_ok=%ld\nbsmap_mismatch=%ld\n", flaggedPages, bsmapPages, bsmapOk, bsmapMismatch);
  std::printf ("oos_records=%ld\noos_last_raw=%ld\noos_last_tool=%ld\noos_mismatch=%ld\n", oosRecs, oosLastRaw, oosLastTool, oosMismatch);
  std::printf ("lob_chunks_v4=%ld\nlob_units_v4=%ld\nlob_unit_mismatch=%ld\n", lobPagesV4, lobUnitsSeen, lobUnitMismatch);
  return 0;
}

int main (int argc, char **argv)
{
  if (argc < 2) return 2;
  const std::string mode = argv[1];
  if (mode == "sweep" && argc == 3) return sweep (argv[2]);
  if (mode == "unit_hdr")
    {
      unsigned char comp[8] = {0x80, 0x00, 0x01, 0x20, 0x00, 0x00, 0x04, 0x00};
      unsigned char plain[8] = {0x00, 0x00, 0x04, 0x00, 0x00, 0x00, 0x04, 0x00};
      unsigned char bad[8] = {0x80, 0x00, 0x05, 0x00, 0x00, 0x00, 0x04, 0x00};
      InternalLobUnitHeader uh{};
      if (!parseInternalLobUnitHeader (reinterpret_cast<char *> (comp), 8, uh) || !uh.compressed || uh.storedLength != 0x120 || uh.plainLength != 0x400) return 1;
      if (!parseInternalLobUnitHeader (reinterpret_cast<char *> (plain), 8, uh) || uh.compressed || uh.storedLength != 0x400 || uh.plainLength != 0x400) return 1;
      if (parseInternalLobUnitHeader (reinterpret_cast<char *> (bad), 8, uh)) return 1;
      std::printf ("  ok  parseInternalLobUnitHeader (LZ4, plain, invalid)\n");
      return 0;
    }
  return 2;
}
EOF

SRCS="root/src/core/Options.cpp root/src/core/FormatUtil.cpp root/src/core/DatabaseConfig.cpp \
root/src/storage/VolumeLayout.cpp root/src/storage/FdCache.cpp root/src/storage/Volume.cpp \
root/src/storage/FileEntry.cpp root/src/storage/FileRegistry.cpp root/src/storage/VolumeRepository.cpp \
root/src/storage/BufferPoolSnapshot.cpp root/src/storage/FileDiscovery.cpp root/src/storage/DeepScanner.cpp \
root/src/storage/RecordInspector.cpp root/src/monitor/DiskIoMonitor.cpp"
INC="-Iroot/src -Iroot/third_party/cubrid_headers/gen -Iroot/third_party/cubrid_headers/stub -Iroot/third_party/cubrid_headers/include \
-Iroot/third_party/cubrid_headers/src/base -Iroot/third_party/cubrid_headers/src/storage -Iroot/third_party/cubrid_headers/src/object -Iroot/third_party/cubrid_headers/src/transaction \
-Iroot/third_party/cubrid_headers/src/query -Iroot/third_party/cubrid_headers/src/compat -Iroot/third_party/cubrid_headers/src/connection -Iroot/third_party/cubrid_headers/src/thread \
-Iroot/third_party/cubrid_headers/src/executables -Iroot/third_party/cubrid_headers/src/communication -Iroot/third_party/cubrid_headers/src/xasl -Iroot/third_party/cubrid_headers/src/parser"
ln -s "$ROOT" "$TMP/root"
( cd "$TMP" && g++ -std=gnu++17 -O1 -DVOLMAP_STANDALONE -D_FILE_OFFSET_BITS=64 $INC probe.cpp $SRCS -pthread -o probe )
"$TMP/probe" unit_hdr

# raw_fmt <volume0>: storage_format stamp of the volume header (page offset 140)
raw_fmt() {
  python3 - "$1" << 'PY'
import struct, sys
with open(sys.argv[1], "rb") as f:
    f.seek(32 + 108)
    print(struct.unpack("<i", f.read(4))[0])
PY
}

# copy_db <vinf> <dest dir>: copy every vinf entry (volumes and _lgat) next to a rewritten vinf
copy_db() {
  python3 - "$1" "$2" << 'PY'
import os, shutil, sys
vinf, dest = sys.argv[1], sys.argv[2]
out = []
for line in open(vinf):
    parts = line.split()
    if len(parts) < 2: continue
    volid, path = int(parts[0]), parts[1]
    if volid >= 0 or volid == -2:
        shutil.copyfile(path, os.path.join(dest, os.path.basename(path)))
    out.append(f"{volid:>4} {os.path.join(dest, os.path.basename(path))}\n")
open(os.path.join(dest, os.path.basename(vinf)), "w").writelines(out)
print(os.path.join(dest, os.path.basename(vinf)))
PY
}

stamp_fmt() {  # stamp_fmt <volume0> <format>
  python3 - "$1" "$2" << 'PY'
import struct, sys
with open(sys.argv[1], "r+b") as f:
    f.seek(32 + 108)
    f.write(struct.pack("<i", int(sys.argv[2])))
PY
}

FIRST_LOB_VINF=""
for VINF in "$@"; do
  [ -f "$VINF" ] || { echo "-> FAIL (no such vinf: $VINF)"; exit 1; }
  VOL0=$(awk '$1 == 0 { print $2; exit }' "$VINF")
  DBNAME=$(basename "$VOL0")
  RAW=$(raw_fmt "$VOL0")
  echo "== $DBNAME (raw storage_format=$RAW) =="

  "$TMP/probe" sweep "$VINF" > "$TMP/sweep.txt"
  set +e
  "$BIN" --check --format=json "$VINF" > "$TMP/out.json" 2> "$TMP/out.err"
  RC=$?
  set -e
  python3 - "$TMP/out.json" "$TMP/sweep.txt" "$RAW" "$MAX_FMT" "$RC" "$DBNAME" << 'PY'
import json, sys
j = json.load(open(sys.argv[1]))
sw = dict(l.rstrip("\n").split("=", 1) for l in open(sys.argv[2]) if "=" in l and not l.startswith(("oos_mismatch_at", "bsmap_mismatch_at", "lob_unit_mismatch_at")))
raw, maxf, rc, db = int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5]), sys.argv[6]
fmts = {v["storage_format"] for v in j["volumes"]}
assert fmts == {raw}, f"{db}: json storage_format {fmts} != raw header {raw}"
assert int(sw["fmt"]) == raw, f"{db}: probe saw format {sw['fmt']}"
kinds = {}
for f in j["files"]:
    kinds[f["type"]] = kinds.get(f["type"], 0) + 1
n_oos = int(sw.get("ftab_type_13", 0))
n_lob = int(sw.get("ftab_type_14", 0))
if raw <= maxf:
    assert rc == 0, f"{db}: expected exit 0 on a supported, healthy DB, got {rc}; findings={j['findings']}"
    assert j["findings"] == [], f"{db}: unexpected findings {j['findings']}"
    assert kinds.get("OOS", 0) == n_oos, f"{db}: OOS files json={kinds.get('OOS',0)} raw={n_oos}"
    if raw >= 3:
        assert kinds.get("LOB", 0) == n_lob, f"{db}: LOB files json={kinds.get('LOB',0)} raw={n_lob}"
    else:
        assert n_lob == 0 and kinds.get("LOB", 0) == 0, f"{db}: format {raw} must not carry FILE_INTERNAL_LOB"
    for v in j["volumes"]:
        assert v.get("unknown_sectors", 0) == 0, f"{db}: vol {v['volid']} unknown_sectors={v.get('unknown_sectors')}"
assert int(sw["bsmap_mismatch"]) == 0, f"{db}: {sw['bsmap_mismatch']} BESTSPACE-flagged heap pages where the tool's slot-1 label disagrees with the raw page (bestspace page; from format 2 slot 1 starts with BMAP); flagged={sw['flagged_pages']} map={sw['bsmap_pages']}"
if raw >= 1:
    assert int(sw["bsmap_pages"]) >= 1, f"{db}: format {raw} DB without any bestspace page (load t_big-like table)"
assert int(sw["oos_mismatch"]) == 0, f"{db}: OOS 'next (end)' disagrees with raw next_chunk_oid on {sw['oos_mismatch']} records"
if n_oos > 0:
    assert int(sw["oos_records"]) >= 1 and int(sw["oos_last_raw"]) >= 1, f"{db}: OOS file without any chunk record"
else:
    print(f"  --  {db}: no OOS file, chunk labels not exercised")
if raw >= 4:
    assert int(sw["lob_units_v4"]) >= 1 and int(sw["lob_unit_mismatch"]) == 0, f"{db}: LOB unit heads raw={sw['lob_units_v4']} of {sw['lob_chunks_v4']} chunks, tool disagrees on {sw['lob_unit_mismatch']}"
print(f"  ok  {db}: storage_format {raw} (json == raw header), exit {rc}, findings=[], "
      f"files OOS={kinds.get('OOS',0)}/{n_oos} LOB={kinds.get('LOB',0)}/{n_lob} (json/raw ftab sweep), "
      f"BESTSPACE-flagged heap pages {sw['flagged_pages']} of which map pages {sw['bsmap_pages']} (tool agrees on all), OOS chunks {sw['oos_records']} with {sw['oos_last_raw']} last == tool 'next (end)' {sw['oos_last_tool']}"
      + (f", LOB chunks {sw['lob_chunks_v4']} with {sw['lob_units_v4']} unit headers (raw == tool)" if raw >= 4 else ""))
PY
  if [ -z "$FIRST_LOB_VINF" ] && [ "$RAW" -ge 3 ] && grep -q '"type": *"LOB"' "$TMP/out.json"; then FIRST_LOB_VINF="$VINF"; fi

  # Synthetic: same DB stamped MAX+1 -> note, exit 3, no integrity findings.
  UNK=$((MAX_FMT + 1))
  rm -rf "$TMP/unk"; mkdir -p "$TMP/unk"
  UVINF=$(copy_db "$VINF" "$TMP/unk")
  stamp_fmt "$TMP/unk/$DBNAME" "$UNK"
  set +e
  "$BIN" --check --format=json "$UVINF" > "$TMP/unk.json" 2> "$TMP/unk.err"
  RCU=$?
  set -e
  # Before 11.4 this header area is not the format stamp: the tool must ignore it.
  REL=$(python3 -c 'import json, sys; print(json.load(open(sys.argv[1]))["release"])' "$TMP/out.json")
  case "$REL" in
    10.*|11.[0-3]|11.[0-3].*)
      [ "$RCU" -eq 0 ] && ! grep -q storage_format_unsupported "$TMP/unk.json" \
	|| { echo "FAIL: $DBNAME ($REL) stamped $UNK: the reserved area must be ignored, got rc=$RCU" >&2; exit 1; }
      echo "  ok  $DBNAME ($REL): bytes at the format stamp are ignored before 11.4"
      continue ;;
  esac
  [ "$RCU" -eq 3 ] || { echo "FAIL: $DBNAME stamped $UNK: expected rc=3, got $RCU ($(cat "$TMP/unk.err"))" >&2; exit 1; }
  python3 - "$TMP/unk.json" "$UNK" "$MAX_FMT" "$DBNAME" << 'PY'
import json, sys
j = json.load(open(sys.argv[1])); unk, maxf, db = int(sys.argv[2]), int(sys.argv[3]), sys.argv[4]
assert j["findings"] == [], f"{db} stamped {unk}: integrity findings must be suppressed, got {j['findings']}"
notes = [n for n in j["notes"] if n.get("note") == "storage_format_unsupported"]
assert len(notes) == 1 and notes[0]["storage_format"] == unk and notes[0]["read_as"] == maxf, f"bad notes: {j['notes']}"
print(f"  ok  {db} stamped storage_format={unk}: exit 3, findings=[], note storage_format_unsupported (read_as {maxf})")
PY
done

# Synthetic: a format >= 3 DB stamped 2 must drop FILE_INTERNAL_LOB (14) files.
if [ -n "$FIRST_LOB_VINF" ]; then
  VOL0=$(awk '$1 == 0 { print $2; exit }' "$FIRST_LOB_VINF"); DBNAME=$(basename "$VOL0")
  rm -rf "$TMP/f2"; mkdir -p "$TMP/f2"
  V2=$(copy_db "$FIRST_LOB_VINF" "$TMP/f2")
  stamp_fmt "$TMP/f2/$DBNAME" 2
  set +e
  "$BIN" --check --format=json "$V2" > "$TMP/f2.json" 2> /dev/null
  set -e
  python3 - "$TMP/f2.json" "$DBNAME" << 'PY'
import json, sys
j = json.load(open(sys.argv[1])); db = sys.argv[2]
kinds = {}
for f in j["files"]:
    kinds[f["type"]] = kinds.get(f["type"], 0) + 1
assert j["volumes"][0]["storage_format"] == 2
assert kinds.get("LOB", 0) == 0, f"{db} stamped 2 must reject type 14, got {kinds}"
print(f"  ok  {db} stamped storage_format=2: FILE_INTERNAL_LOB (14) rejected as pre-format-3")
PY
else
  echo "  --  no format >= 3 database with LOB files given: type-14 rejection not exercised"
fi

echo "-> PASS"
