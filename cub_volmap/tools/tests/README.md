# tools/tests — offline regression checks

Reproducers and check scripts for the review fixes in PR #9. Run from the tool
root (`cub_volmap/`). Everything compiles against `src/` and the vendored
`third_party/cubrid_headers/`; no CUBRID installation is needed to build.

| Script | Needs | What it checks |
|---|---|---|
| `check-repros.sh` | g++, optional valgrind | Synthetic-volume reproducers under ASan+UBSan and TSan (see list below) |
| `check-sanitizers.sh [asan\|tsan\|valgrind\|msan\|all] [db]` | registered DB (`demodb` default) + `lbvdb` | Full binary runs (`--check`, `--deep`, `-m`, refresh loops) under sanitizers |
| `check-chain-break.sh <dir>` | directory holding `lbvdb` and `lbvdb_x001` | No-vinf chain walk: broken/missing/recovered volumes in `skipped_volumes`, exit codes |
| `check-tracker.sh <db_vinf>` | any offline DB | Tracker walk vs. first-page probe give the same files/sectors/findings |
| `check-options.sh [db]` | registered DB (`lbvdb` default) | Option parsing, exit codes, removed output option and its hint, `--warn-idle` |
| `check-stdout.sh <db_vinf>` | any offline DB | ANSI codes only on a terminal; none in a file, a pipe or JSON; exit 1 when a write fails |
| `check-storage-format.sh <db_vinf>` | any offline DB | Slot, LOB, OOS and bestspace decoding match values computed independently from the same DB |
| `check-vinf-relocated.sh <db-dir>` | stopped DB with a second volume | A copy, opened by `_vinf` or by volume file, never crosses to the original: volumes, log, server state, temp path; symbolic links and bind mounts are not copies |
| `check-running-note.sh <db-dir>` | stopped DB | Findings a running server can cause by timing keep exit 2 and carry a note |
| `check-refresh-fs.sh <db_vinf>` | offline DB, root (mounts a ramfs in a private namespace) | Refresh short-circuit is used only on verified local filesystems |
| `check-update-headers.sh [cubrid-clone]` | a CUBRID clone with the baseline commit for the exit-code cases; it is only read | Missing-copy guard, `update-headers.sh --check` exit codes 0/2/3/4 |
| `check-bufmap-flags.sh [db]` | registered DB (`demodb` default) | `--bufmap` snapshot bit decoding (buffered / unflushed / flushing) |

Reproducers run by `check-repros.sh` (synthetic volumes in a scratch directory under
`$TMPDIR`, default `/tmp`; `scratch_dir.hpp` removes it at exit, also after a failed check):

- `repro_item1..4.cpp` — slots-box titles, `resolveInput` matrix, skipped-volume shadow size, scan visibility / residency lock
- `repro_skipped_reuse.cpp` — VFID reuse while a volume is refresh-skipped: owner reset, recovery, shrink/bulk delete, stop flag
- `repro_short_stab.cpp` — `stab_npages` too small for `nsect_total` is rejected
- `repro_sys_lastpage.cpp` — `sys_lastpage` range check on supported versions, clamp on out-of-range versions
- `repro_rescan_recovery.cpp` — stale `skipped_` entries cleared after vinf and chain recovery
- `repro_p1_6.cpp` — missing/extended/recovered volumes invalidate `hdrLsa` and tracker caches
- `repro_p1_7.cpp` — partial chain recovery keeps `skipped_` and `chain_notes` consistent
- `repro_p1_8.cpp` — in-place VFID reuse does not inherit `tracked` from the old file
- `repro_p1_9_tsan.cpp` (TSan) — progressive `commitPending` is cancelled when the volume list changes
- `repro_p1_12.cpp` — `/proc/diskstats` failure clears `busy_` and metrics
- `repro_io_limit.cpp` — the rate used while the server is busy never exceeds `--io-limit`
- `repro_p2_4_tracker.cpp` — tracker walk rejects TDE pages, clamps `n_items` to `userSize`, honours the stop flag; a reused sector goes to the new file
- `repro_m2_unreserved.cpp` — `file_sector_not_reserved` is reported once, and never on unsupported volumes
- `repro_ni5_shortcircuit.cpp` — when an unchanged DB may skip a refresh; writes during a refresh are not lost
- `repro_damaged_states.cpp` — text of a damaged OOS slot, a process that becomes `cub_server` by `exec`, no DB-wide findings on an unknown storage format, a volume added while `-V` is given, a tracker read that fails once, the index of an overflow key file, unreserved space that shares every cell, totals without a volume whose sector table is unusable, object counts of catalog records (32 and 64 bit), a file entry reused in one refresh, mixed and negative storage formats, a looping volume chain, the sector table position and size limit, file types per storage format, a moved second volume
- `repro_late_pages.cpp` — a refresh picks up pages that reach the disk after the file header page
- `repro_prefetch_return.cpp` — the progressive scan returns every page it read ahead, also when it is stopped
- `repro_p2_3_copy_shadow.cpp` — only with `VINF=<db_vinf>`: `copyShadowToRead()` copies 0 bytes when nothing changed

Server-dependent checks (`check-refresh.sh`, `check-env.sh`, `check-procstate.sh`,
TUI/PTY drilldown checks) are kept out of the PR tree on purpose.
