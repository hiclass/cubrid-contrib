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
# check-repros.sh - build & run regression reproducers tools/tests/repro_item1..4.cpp,
#                   repro_p1_6/7/8 + repro_p2_4_tracker (ASan), repro_p1_9_tsan (TSan),
#                   repro_skipped_reuse.cpp, repro_short_stab.cpp, repro_sys_lastpage.cpp,
#                   repro_rescan_recovery.cpp, repro_ni5_shortcircuit.cpp, repro_late_pages.cpp,
#                   repro_damaged_states.cpp, repro_prefetch_return.cpp and
#                   repro_m2_unreserved.cpp under ASan+UBSan, Valgrind (item 1), and TSan
#                   (items 3-4 and the later repros).
set -e

CXX=${CXX:-g++}
SELF=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$SELF/../.." && pwd)

if [ -n "${SRC:-}" ]; then
  BUILD=${BUILD:-$SRC/build_release}
  if [ ! -d "$SRC/src/storage" ] || [ ! -d "$BUILD" ]; then
    echo "SKIP/FAIL: set SRC=/path/to/cubrid-src (with built $BUILD)" >&2
    exit 1
  fi
  INC="-Iroot/src -Iengine/src/executables -Iengine/src/storage -Iengine/src/base -Iengine/src/compat \
 -Iengine/src/transaction -Iengine/src/object -Iengine/src/parser -Iengine/src/query \
 -Iengine/src/connection -Iengine/src/communication -Iengine/src/thread -Iengine/src/monitor \
 -Iengine/src/session -Iengine/src/xasl -Iengine/src/api -Iengine/src/sp -Iengine/src/method \
 -Ibuild -Iengine/include -Iengine/3rdparty/rapidjson/include"
else
  INC="-Iroot/src -Iroot/third_party/cubrid_headers/gen -Iroot/third_party/cubrid_headers/stub -Iroot/third_party/cubrid_headers/include \
 -Iroot/third_party/cubrid_headers/src/base -Iroot/third_party/cubrid_headers/src/compat -Iroot/third_party/cubrid_headers/src/storage \
 -Iroot/third_party/cubrid_headers/src/thread -Iroot/third_party/cubrid_headers/src/transaction"
fi

LIB_SRCS="
root/src/core/Options.cpp
root/src/core/FormatUtil.cpp
root/src/core/DatabaseConfig.cpp
root/src/storage/VolumeLayout.cpp
root/src/storage/FdCache.cpp
root/src/storage/Volume.cpp
root/src/storage/FileEntry.cpp
root/src/storage/FileRegistry.cpp
root/src/storage/VolumeRepository.cpp
root/src/storage/BufferPoolSnapshot.cpp
root/src/storage/FileDiscovery.cpp
root/src/storage/DeepScanner.cpp
root/src/storage/RecordInspector.cpp
root/src/monitor/ProcessMonitor.cpp
root/src/monitor/DiskIoMonitor.cpp
root/src/analysis/FragmentationAnalyzer.cpp
root/src/analysis/DiagnosticsEngine.cpp
root/src/render/CellModel.cpp
root/src/render/BatchReporter.cpp
root/src/render/JsonReporter.cpp
root/src/tui/TerminalGuard.cpp
root/src/tui/GridWindow.cpp
root/src/tui/PreviewPanel.cpp
root/src/tui/DrilldownOverlay.cpp
root/src/tui/FileListOverlay.cpp
root/src/tui/HelpPager.cpp
root/src/tui/WorkerPool.cpp
root/src/tui/InteractiveViewer.cpp
root/src/app/VolmapApp.cpp
"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/volmap-repros.XXXXXX")
TMP=$(cd "$TMP" && pwd)
trap 'rm -rf "$TMP" ${WORK:+"$WORK"}' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
# databases.txt and _vinf separate fields by blanks: test databases need a path without them
case "$TMP" in
  *[[:space:]]*) WORK=$(mktemp -d /tmp/volmap-work.XXXXXX) ;;
  *) WORK="$TMP/work"; mkdir "$WORK" ;;
esac
ln -s "$ROOT" "$TMP/root"
if [ -n "${SRC:-}" ]; then
  ln -s "$(cd "$SRC" && pwd)" "$TMP/engine"
  ln -s "$(cd "$BUILD" && pwd)" "$TMP/build"
fi
[ -z "${VINF:-}" ] || VINF=$(cd "$(dirname "$VINF")" && pwd)/$(basename "$VINF")
# Paths are relative to the scratch directory, so blanks in ROOT, SRC or TMPDIR split nothing.
cd "$TMP"
export TMPDIR="$WORK"    # scratch directories of the reproducers, removed even after a crash

BASE_FLAGS="-std=gnu++17 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -DVOLMAP_STANDALONE -pthread"

# compile_objs <tag> <flags>: the sources into <tag>/obj/
compile_objs() {
  tag=$1
  flags=$2
  mkdir -p "$tag/obj"
  pids=""
  fail=0
  jobs=${JOBS:-$(nproc 2>/dev/null || echo 4)}
  n=0
  for f in $LIB_SRCS; do
    obj="$tag/obj/$(basename "$f" .cpp).o"
    "$CXX" $flags $INC -c "$f" -o "$obj" >"$obj.log" 2>&1 &
    pids="$pids $!"
    n=$((n + 1))
    if [ "$n" -ge "$jobs" ]; then
      for p in $pids; do wait "$p" || fail=1; done
      pids=""; n=0
    fi
  done
  for p in $pids; do wait "$p" || fail=1; done
  cat "$tag"/obj/*.log
  [ "$fail" -eq 0 ] || { echo "[$tag] compile failed" >&2; exit 1; }
}

FLAGS_asan="$BASE_FLAGS -fsanitize=address,undefined -fno-sanitize-recover=all"
compile_objs asan "$FLAGS_asan"
export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:strict_string_checks=1"
export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"
echo "== Repro 1..4 + skipped_reuse + short_stab + sys_lastpage + rescan_recovery (ASan + UBSan) =="
for n in 1 2 3 4; do
  "$CXX" $FLAGS_asan $INC "root/tools/tests/repro_item$n.cpp" asan/obj/*.o -o "./asan/repro$n"
  "./asan/repro$n"
done
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_skipped_reuse.cpp" asan/obj/*.o -o "./asan/repro_skipped_reuse"
"./asan/repro_skipped_reuse"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_short_stab.cpp" asan/obj/*.o -o "./asan/repro_short_stab"
"./asan/repro_short_stab"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_sys_lastpage.cpp" asan/obj/*.o -o "./asan/repro_sys_lastpage"
"./asan/repro_sys_lastpage"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_rescan_recovery.cpp" asan/obj/*.o -o "./asan/repro_rescan_recovery"
"./asan/repro_rescan_recovery"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_p1_6.cpp" asan/obj/*.o -o "./asan/repro_p1_6"
"./asan/repro_p1_6"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_p1_7.cpp" asan/obj/*.o -o "./asan/repro_p1_7"
"./asan/repro_p1_7"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_p1_8.cpp" asan/obj/*.o -o "./asan/repro_p1_8"
"./asan/repro_p1_8"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_io_limit.cpp" asan/obj/*.o -o "./asan/repro_io_limit"
"./asan/repro_io_limit"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_p2_4_tracker.cpp" asan/obj/*.o -o "./asan/repro_p2_4_tracker"
"./asan/repro_p2_4_tracker"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_ni5_shortcircuit.cpp" asan/obj/*.o -o "./asan/repro_ni5_shortcircuit"
"./asan/repro_ni5_shortcircuit"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_damaged_states.cpp" asan/obj/*.o -o "./asan/repro_damaged_states"
"./asan/repro_damaged_states"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_late_pages.cpp" asan/obj/*.o -o "./asan/repro_late_pages"
"./asan/repro_late_pages"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_prefetch_return.cpp" asan/obj/*.o -o "./asan/repro_prefetch_return"
"./asan/repro_prefetch_return"
"$CXX" $FLAGS_asan $INC "root/tools/tests/repro_m2_unreserved.cpp" asan/obj/*.o -o "./asan/repro_m2_unreserved"
"./asan/repro_m2_unreserved"
if [ -n "${VINF:-}" ]; then
  "$CXX" $FLAGS_asan -DCHECK_DIRTY_COPY $INC "root/tools/tests/repro_p2_3_copy_shadow.cpp" asan/obj/*.o -o "./asan/repro_p2_3_copy_shadow"
  "./asan/repro_p2_3_copy_shadow" "$VINF"
else
  echo "  skip repro_p2_3_copy_shadow (set VINF=<db_vinf> to run)"
fi

if command -v valgrind >/dev/null 2>&1; then
  compile_objs vg "$BASE_FLAGS"
  echo "== Repro 1 (Valgrind --track-origins=yes) =="
  "$CXX" $BASE_FLAGS $INC "root/tools/tests/repro_item1.cpp" vg/obj/*.o -o "./vg/repro1"
  valgrind --tool=memcheck --track-origins=yes --error-exitcode=99 "./vg/repro1"
fi

mkdir -p tsan
cat > "./tsan/tsan_cond_fix.hpp" << 'EOF'
#include <bits/c++config.h>
#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT
EOF
FLAGS_tsan="$BASE_FLAGS -fsanitize=thread -include tsan/tsan_cond_fix.hpp"
compile_objs tsan "$FLAGS_tsan"
# GCC's TSan stops with "unexpected memory mapping" under high vm.mmap_rnd_bits (Ubuntu 24.04: 32)
NO_ASLR=""
if setarch "$(uname -m)" -R true 2>/dev/null; then NO_ASLR="setarch $(uname -m) -R"; fi
export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1"
echo "== Repro 3..4 + skipped_reuse + short_stab + sys_lastpage + rescan_recovery (TSan) =="
for n in 3 4; do
  "$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_item$n.cpp" tsan/obj/*.o -o "./tsan/repro$n"
  $NO_ASLR "./tsan/repro$n"
done
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_skipped_reuse.cpp" tsan/obj/*.o -o "./tsan/repro_skipped_reuse"
$NO_ASLR "./tsan/repro_skipped_reuse"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_short_stab.cpp" tsan/obj/*.o -o "./tsan/repro_short_stab"
$NO_ASLR "./tsan/repro_short_stab"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_sys_lastpage.cpp" tsan/obj/*.o -o "./tsan/repro_sys_lastpage"
$NO_ASLR "./tsan/repro_sys_lastpage"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_rescan_recovery.cpp" tsan/obj/*.o -o "./tsan/repro_rescan_recovery"
$NO_ASLR "./tsan/repro_rescan_recovery"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_p1_9_tsan.cpp" tsan/obj/*.o -o "./tsan/repro_p1_9_tsan"
$NO_ASLR "./tsan/repro_p1_9_tsan"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_ni5_shortcircuit.cpp" tsan/obj/*.o -o "./tsan/repro_ni5_shortcircuit"
$NO_ASLR "./tsan/repro_ni5_shortcircuit"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_late_pages.cpp" tsan/obj/*.o -o "./tsan/repro_late_pages"
$NO_ASLR "./tsan/repro_late_pages"
"$CXX" $FLAGS_tsan $INC "root/tools/tests/repro_m2_unreserved.cpp" tsan/obj/*.o -o "./tsan/repro_m2_unreserved"
$NO_ASLR "./tsan/repro_m2_unreserved"

echo "→ REPROS PASS"
