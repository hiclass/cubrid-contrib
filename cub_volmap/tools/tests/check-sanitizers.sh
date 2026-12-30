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
# check-sanitizers.sh - build & run cub_volmap under ASan+UBSan+LSan, TSan,
#                       Valgrind (--track-origins=yes), and optional MSan.
#
# Usage:
#   sh tools/tests/check-sanitizers.sh [all|asan|tsan|valgrind|msan] [db]
set -e

MODE=${1:-all}
DB=${2:-demodb}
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

TMPDIR_SAN=$(mktemp -d "${TMPDIR:-/tmp}/volmap-san.XXXXXX")
TMPDIR_SAN=$(cd "$TMPDIR_SAN" && pwd)
trap 'rm -rf "$TMPDIR_SAN" ${WORK:+"$WORK"}' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
ln -s "$ROOT" "$TMPDIR_SAN/root"
if [ -n "${SRC:-}" ]; then
  ln -s "$(cd "$SRC" && pwd)" "$TMPDIR_SAN/engine"
  ln -s "$(cd "$BUILD" && pwd)" "$TMPDIR_SAN/build"
fi
# databases.txt and _vinf separate fields by blanks: test databases need a path without them
case "$TMPDIR_SAN" in
  *[[:space:]]*) WORK=$(mktemp -d /tmp/volmap-work.XXXXXX) ;;
  *) WORK="$TMPDIR_SAN/work"; mkdir "$WORK" ;;
esac
export TMPDIR="$WORK"    # the harness leaves its directories behind when a check aborts

# Paths are relative to the scratch directory, so blanks in ROOT, SRC or TMPDIR split nothing.
compile_pair() (
  cd "$TMPDIR_SAN"
  tag=$1
  san_flags=$2
  out_dir=$tag
  mkdir -p "$out_dir/obj"
  objs=""
  pids=""
  fail=0
  jobs=${JOBS:-$(nproc 2>/dev/null || echo 4)}
  running=0
  cxx_flags="-std=gnu++17 -O1 -g -fno-omit-frame-pointer -Wall -Wextra -DVOLMAP_STANDALONE -pthread $san_flags"

  for f in $LIB_SRCS root/src/app/main.cpp root/tools/tests/sanitizer_harness.cpp; do
    b=$(basename "$f" .cpp)
    obj="$out_dir/obj/$b.o"
    if [ "$b" != "main" ] && [ "$b" != "sanitizer_harness" ]; then
      objs="$objs $obj"
    fi
    "$CXX" $cxx_flags $INC -c "$f" -o "$obj" >"$obj.log" 2>&1 &
    pids="$pids $!"
    running=$((running + 1))
    if [ "$running" -ge "$jobs" ]; then
      for p in $pids; do wait "$p" || fail=1; done
      pids=""
      running=0
    fi
  done
  for p in $pids; do wait "$p" || fail=1; done

  for f in $LIB_SRCS root/src/app/main.cpp root/tools/tests/sanitizer_harness.cpp; do
    b=$(basename "$f" .cpp)
    [ -s "$out_dir/obj/$b.o.log" ] && cat "$out_dir/obj/$b.o.log"
  done
  [ "$fail" -eq 0 ] || { echo "[$tag] compile failed" >&2; exit 1; }

  "$CXX" $cxx_flags $objs "$out_dir/obj/main.o" -o "$out_dir/cub_volmap"
  "$CXX" $cxx_flags $objs "$out_dir/obj/sanitizer_harness.o" -o "$out_dir/harness"
)

run_asan() {
  echo "== [1] ASan + UBSan + LSan =="
  compile_pair asan "-fsanitize=address,undefined -fno-sanitize-recover=all"
  BIN="$TMPDIR_SAN/asan/cub_volmap"
  HARNESS="$TMPDIR_SAN/asan/harness"

  export ASAN_OPTIONS="detect_leaks=1:halt_on_error=1:abort_on_error=0:strict_string_checks=1"
  export UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1"

  VOLMAP="$BIN" sh "$SELF/check-options.sh" lbvdb
  VOLMAP="$BIN" sh "$SELF/check-tracker.sh" "$DB"
  VOLMAP="$BIN" sh "$SELF/check-bufmap-flags.sh"
  "$BIN" --check --format=json -m "$DB" >/dev/null || [ "$?" = 2 ]
  "$BIN" --no-tracker --full-sweep "$DB" >/dev/null
  "$BIN" --deep -V 0 "$DB" >/dev/null
  VOLMAP_REFRESH_LOOPS=2 "$BIN" "$DB" >/dev/null
  "$HARNESS" --mode=memory "$DB"
  echo "→ ASan + UBSan + LSan PASS"
}

run_tsan() {
  echo "== [2] TSan (ThreadSanitizer) =="
  mkdir -p "$TMPDIR_SAN/tsan"
  # glibc 2.34's pthread_cond_clockwait is not intercepted by GCC 11 libtsan;
  # route std::condition_variable waits via pthread_cond_timedwait during TSan builds.
  cat > "$TMPDIR_SAN/tsan/tsan_cond_fix.hpp" << 'EOF'
#include <bits/c++config.h>
#undef _GLIBCXX_USE_PTHREAD_COND_CLOCKWAIT
EOF
  compile_pair tsan "-fsanitize=thread -include tsan/tsan_cond_fix.hpp"
  BIN="$TMPDIR_SAN/tsan/cub_volmap"
  HARNESS="$TMPDIR_SAN/tsan/harness"

  # GCC's TSan stops with "unexpected memory mapping" under high vm.mmap_rnd_bits (Ubuntu 24.04: 32)
  NO_ASLR=""
  if setarch "$(uname -m)" -R true 2>/dev/null; then NO_ASLR="setarch $(uname -m) -R"; fi
  export TSAN_OPTIONS="halt_on_error=1:second_deadlock_stack=1"
  VOLMAP_REFRESH_LOOPS=2 $NO_ASLR "$BIN" --check --format=json "$DB" >/dev/null || [ "$?" = 2 ]
  $NO_ASLR "$HARNESS" --mode=tsan "$DB"
  echo "→ TSan PASS"
}

run_valgrind() {
  echo "== [3] Valgrind Memcheck (--track-origins=yes, MSan substitute on GCC) =="
  if ! command -v valgrind >/dev/null 2>&1; then
    echo "→ SKIP (valgrind not installed)"
    return 0
  fi
  compile_pair valgrind ""
  BIN="$TMPDIR_SAN/valgrind/cub_volmap"
  HARNESS="$TMPDIR_SAN/valgrind/harness"
  VG="valgrind --tool=memcheck --track-origins=yes --leak-check=full --show-leak-kinds=definite,possible --errors-for-leak-kinds=definite --error-exitcode=99"

  $VG "$BIN" --check --format=json -m "$DB" >/dev/null 2>"$TMPDIR_SAN/vg1.log" || {
    rc=$?
    [ "$rc" = 2 ] || { cat "$TMPDIR_SAN/vg1.log" >&2; exit 1; }
  }
  $VG "$BIN" --no-tracker --deep -V 0 "$DB" >/dev/null
  $VG "$HARNESS" --mode=memory "$DB"
  echo "→ Valgrind Memcheck (--track-origins=yes) PASS"
}

run_msan() {
  echo "== [4] MSan (MemorySanitizer) =="
  if command -v clang++ >/dev/null 2>&1; then
    echo "  found $(command -v clang++), testing MSan link..."
    if echo 'int main(){return 0;}' | clang++ -x c++ - -fsanitize=memory -fsanitize-memory-track-origins -o "$TMPDIR_SAN/msan_probe" 2>/dev/null; then
      CXX=clang++ compile_pair msan "-fsanitize=memory -fsanitize-memory-track-origins -fno-sanitize-recover=all"
      "$TMPDIR_SAN/msan/harness" --mode=memory "$DB"
      echo "→ MSan PASS"
      return 0
    fi
  fi
  echo "→ SKIP (clang++ MSan runtime not installed; covered by Valgrind --track-origins=yes)"
}

case "$MODE" in
  asan)     run_asan ;;
  tsan)     run_tsan ;;
  valgrind) run_valgrind ;;
  msan)     run_msan ;;
  all)
    run_asan
    run_tsan
    run_valgrind
    run_msan
    ;;
  *)
    echo "usage: $0 [all|asan|tsan|valgrind|msan] [db]" >&2
    exit 1
    ;;
esac
