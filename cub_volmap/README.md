# cub_volmap

Read-only, zero-lock visualizer and inspector for CUBRID volume files (`10.1–11.5`; out-of-range best-effort). Reads volume pages directly via `O_RDONLY` without connecting to `cub_server`.

![batch mode](docs/cli_execution.png)
![interactive drill-down](docs/interactive_drilldown.png)

## Install

One prebuilt binary per release, from **GitHub Releases**. It is a static `clang` + LLVM runtimes (`libc++`, `libc++abi`, `libunwind`, `compiler-rt`) + `musl` build with zero GNU runtime objects: nothing to install, no glibc version to match, and no `NT_GNU_ABI_TAG` kernel-version floor (targets x86-64 Linux from older kernels such as RHEL/CentOS 6 / kernel 2.6.32; runtime on actual RHEL/CentOS 6 is **unverified**). Download it on any machine and copy it where it is needed.

```sh
# latest release: look up the newest cub_volmap-v* tag, then fetch the binary alone
TAG=$(curl -fsSL https://api.github.com/repos/CUBRID/cubrid-contrib/releases | grep -o '"tag_name": *"cub_volmap-v[^"]*"' | head -1 | cut -d'"' -f4)
curl -LO https://github.com/CUBRID/cubrid-contrib/releases/download/$TAG/cub_volmap
chmod +x cub_volmap && ./cub_volmap --version

# optional: verify the download (a .sha256 file sits next to each asset)
curl -LO https://github.com/CUBRID/cubrid-contrib/releases/download/$TAG/cub_volmap.sha256
sha256sum -c cub_volmap.sha256

# the binary with LICENSE, NOTICE and the docs
V=${TAG#cub_volmap-v}
curl -LO https://github.com/CUBRID/cubrid-contrib/releases/download/$TAG/cub_volmap-$V-linux-x86_64.tar.gz
tar xzf cub_volmap-$V-linux-x86_64.tar.gz && cub_volmap-$V/cub_volmap --version
```

For a specific version set `TAG=cub_volmap-v<X.Y>` by hand instead of the lookup. `wget` works the same way, and the files can also be taken from the [release page](https://github.com/CUBRID/cubrid-contrib/releases) in a browser. On a CentOS 6 host whose `curl` cannot reach GitHub (TLS 1.2 required), download on another machine and `scp` the single file over.

## Environment requirements

- **Platform**: Linux x86-64. Run it on the host that holds the volume files, with an account that can read them; the server state needs a readable `/proc`.
- **UTF-8 terminal**: maps are drawn with braille dots (U+2800 block), which exist only in Unicode. The terminal must use UTF-8 and a fixed-width font that has them (D2Coding, Noto Sans Mono, JetBrains Mono, ...). On a legacy charset (EUC-KR, CP949, Latin-1) the map is unreadable, and there is no ASCII map; the figures around it stay readable, and `--format=json` does not depend on the terminal.
- **Colour**: used only when stdout is a terminal (256 colours). In a pipe or a file the same dots are written without colour or control codes. Data and OOS/OVF, which share the line `data` and are told apart by colour on a terminal, are then drawn on two lines; `--simple` adds a line of kind letters below each map row instead.
- **Viewing a saved map**: `cat` passes it through. `less` and `vim` follow the locale, not the terminal, so under `LANG=C` or an unset locale they show `<E2><A0><A4>` or garbage even without colour. Use a UTF-8 locale (`LC_ALL=en_US.UTF-8`, or `C.UTF-8` where it exists), or `LESSCHARSET=utf-8 less map.txt` and `vim --cmd 'set encoding=utf-8' map.txt`.
- **Time**: the time in the title is local time with its UTC offset, e.g. `2026-12-28 18:38:28 +0900`; set `TZ` to change it.

## Build from source

To build from source instead:

```sh
# Default offline build (uses vendored headers in third_party/cubrid_headers/, no CUBRID checkout or network needed)
sh tools/build_standalone.sh

# Optional: build against a local CUBRID 11.5 (develop) checkout; older checkouts (<= 11.4) are not supported with SRC=
SRC=/path/to/cubrid-src sh tools/build_standalone.sh

./cub_volmap --version
# cub_volmap 0.7 (headers: <commit-sha>, CUBRID 11.5.0, vendored; supported volumes: 10.1-11.5)

# Optional smoke test (pass a volume file, *_vinf, or database name to run the batch map and JSON checks;
# without an argument, build + CLI basics run and volume analysis is skipped)
sh tools/smoke-test.sh /path/to/<db>/<db>
```

Additional regression check scripts in `tools/`:
- `tools/check-readonly.sh [db_vinf]` — no write-capable call in `src/`, and (with a database and `strace`) no file opened for writing in batch or interactive runs
- `tools/check-heap-slots.sh` — verifies `PAGE_HEAP` slot 0 / bestspace map dead stats, slot labels, and `[OOS]` gating
- `tools/check-mirrored-defs.sh` — every copied engine definition, and every name `src/` uses from the 16 vendored headers, is in `tools/mirrored-defs.txt`
- `tools/check-version-detect.sh` — verifies `_lgat` release validation, fallback guards, and v10.0 `BelowMin` handling
- `tools/check-proc-monitor.sh [db-dir]` — verifies per-utility value-option parsing, attribution of a server by the files it holds (lock, inode), a real `file_lock=no` server (with `CUBRID` set), and a server in another PID/network namespace
- `tools/check-diskio.sh` — verifies `/proc/diskstats` error clearing, transient recovery, PID-change reset, and overlayfs `/proc/<pid>/io` sampling
- `tools/check-build-warnings.sh` — verifies both dev (`g++`) and release (`clang++`) builds emit 0 warnings
- `tools/tests/` — synthetic-volume reproducers for the review fixes (`check-repros.sh`, ASan/UBSan/TSan), sanitizer runs of the binary, chain-break / tracker / option / bufmap checks; see `tools/tests/README.md`

Vendored headers in `third_party/cubrid_headers/` comprise 16 unmodified CUBRID `develop` headers (pinned commit in `HEADER_SOURCE.txt`, not a release tag), 2 generated headers (`gen/`), and 2 minimal stubs (`stub/`).

## Usage & Options

Accepts a database name, `*_vinf` path, or volume file path directly (without `vinf` or CUBRID env vars, permanent volumes follow the volume header chain).

```sh
cub_volmap --check <db>                      # batch map + structural findings (exit 2 if any)
cub_volmap <db> > map.txt                    # save the output: same dots, no colour
cub_volmap --simple <db>                     # one map per volume instead of separate lines per kind
cub_volmap -i <db>                           # interactive TUI browser
cub_volmap -i -m -B bcb.dump <db>           # OS page cache (-m) + buffer pool (-B) overlay
cub_volmap --format=json <db> > out.json     # schema v1 JSON output
cub_volmap /path/to/<db>/<db>                # open directly from a volume file
```

| Option | Summary |
|---|---|
| `-i, --interactive` | Full-screen browser (`space`/`enter` drill-down, `f` files, `!` diagnostics, `p` chain, `m` residency, `b` bufmap, `a` auto-refresh, `r` refresh, `l` KO/EN, `h` help, `q` or Ctrl-D twice quit) |
| `-w, -r, --wide, -f` | Grid columns (`max 240`, `-w` overrides `--wide`), rows (`1..64`), `136` cols, full 1-page-per-cell dump |
| `--simple` | The batch map draws each kind on its own lines (`meta`, `cat/sys`, `data`, `oos/ovf`, `index`, ..., `unresv`) by default, with the allocated and reserved MB of the volume at the right; `--simple` draws all kinds in one map per volume instead. The table below the map (reserved / allocated MB by volume and kind, file size) is the same in both layouts. Overflow and OOS files of a system table (such as `_db_histogram`) count as `cat/sys`, drawn on that line in the OOS/OVF colour |
| `-V, --volume=N[,N...]` | Restrict view, findings, `--warn-idle`, and unsupported version / storage format warnings and exit 3 to selected volume IDs |
| `-m, -B FILE, --deep, --io-limit=N` | OS `mincore` residency, optional buffer-pool overlay (`cub_top --bcb-dump`, pending in PR #7; standalone without `cub_top`), full-space density/forwarding scan, self read-rate cap in MB/s (default `0` = unlimited) |
| `--check, --warn-idle=PCT` | Integrity findings report (`exit 2`), permanent-volume idle threshold alert |
| `--format=json` | JSON v1 output. There is no output-file option: redirect stdout to save (`> FILE`) |
| `--version, -h, --help` | Print version/header origin or CLI usage |

**Diagnostics are experimental.** The `!` screen and `--check` share the same rules, and both can be wrong: they may report a healthy database, or miss real damage. While a server is running, the sector table and file pages reach disk at different times, so findings can appear that are not damage. "none found" only means these rules found nothing in the volumes that could be read; page contents are examined only by `--check --deep`. Treat findings (and exit code `2`) as places to look at, not as a verdict, and confirm with `cubrid checkdb` before acting on them.

Exit codes: `0` clean, `1` usage/open error (including ambiguous DB name), `2` findings present, `3` incomplete or best-effort view (a volume was skipped or not found, or its version or storage format is newer or older than supported), `130`/`143` batch `--deep` interrupted by `SIGINT`/`SIGTERM`. Full reference (Korean): [docs/usage.md](docs/usage.md).

## Supported CUBRID Versions

| Version | Status | Notes |
|---|---|---|
| `10.1 ~ 11.5 (develop)` | **Supported** | `10.1` uses pre-watermark layout; `10.2–11.3` adjust `-8B` before `vol_creation`; `11.4` and `11.5 (develop)` add `vol_creation` / `FILE_OOS` + `PAGE_OOS`. Within 11.5 the volume header's `storage_format` (0–4) selects the on-disk variant: 2 adds bestspace-map pages, 3 adds `FILE_INTERNAL_LOB` and the 64-bit OOS header, 4 adds LZ4 internal-LOB units; a newer stamp is read as 4 with a note and `exit 3` (see `docs/usage.md`) |
| **Out of range** (`<= 10.0`, `> 11.5`, or unlisted intermediate) | **Best-effort view (`exit 3`)** | Not blocked: selects the closest registered spec (`< min` → lowest spec, `> max` → highest spec, between → highest spec `<=` detected), displays `unsupported volume version <ver> - shown using <spec> layout, values may be wrong` (distinct from `CORRUPT`, sticky in `-i` top bar & drilldown, JSON `notes[]` only, no integrity `findings[]`), and guards bounds against file size (`?` on cells/preview, `unknown` reservation/idle metrics in batch/TUI, `"stab_trusted": false` + `null` in JSON when `stab` is untrusted; `<= 10.0` headers always treat `purpose` and `stab` as untrusted / `unknown`). Truly unknown versions (no version & unparseable magic) remain `unknown`. |

## Updating Engine Headers & Struct Copies

```sh
sh tools/update-headers.sh --check           # compare on-disk definitions with develop (no writes)
                                             #   exit 0 = match, 2 = definition or storage format differs, 3 = could not compare, 4 = other changes (warning)
sh tools/update-headers.sh --update --build  # update headers + HEADER_SOURCE.txt and verify build
sh tools/smoke-test.sh [db-or-volume-file]   # offline build + CLI smoke check
git add third_party/cubrid_headers && git commit
```

Supports `REF=<tag|sha>` and `SRC=/path/to/cubrid` (refuses `--update` if target headers in `SRC` have uncommitted edits). `--check` compares every structure, enum and constant listed in `tools/mirrored-defs.txt` between the baseline commit and upstream; `tools/check-mirrored-defs.sh` fails when a copy in `src/` is missing from that list. When a new CUBRID version is released:
1. Run `sh tools/update-headers.sh --check` (or `SRC=/path/to/cubrid sh tools/update-headers.sh --check`) and read the `DEFINITION CHANGED` entries.
2. Update headers with `sh tools/update-headers.sh --update --build`, then apply those changes to `src/ondisk/storage_ondisk_layout.hpp` (plus `src/ondisk/*`, `src/storage/*`, `src/core/FormatUtil.cpp`).
3. Add the version entry to `kSupportedVersions[]` in `src/storage/VolumeLayout.cpp` (spec selection, banners, and `--version` range update automatically from that single list).
4. Update the supported version range in `README.md` and `docs/usage.md`, then run `tools/smoke-test.sh` and commit.

## Releases

Each release ships one Linux x86-64 binary compiled with `clang++` and linked statically against LLVM runtimes (`libc++`, `libc++abi`, `libunwind`, `compiler-rt`) and `musl` built from pinned official sources by `tools/build_release.sh`: zero GNU runtime objects (`libstdc++`, `libgcc`, `libgcc_eh`, GCC `crtbegin`/`crtend`), no glibc requirement, and no kernel-version floor (no `NT_GNU_ABI_TAG`; actual RHEL/CentOS 6 / kernel 2.6.32 execution is **unverified**). See [Install](#install) for downloading it.

| Item | Convention |
|---|---|
| Git tag | `cub_volmap-v<X.Y[.Z]>` (e.g. `cub_volmap-v0.7`); the version string is passed to the build as `VOLMAP_VERSION` and shown by `--version` |
| Assets | `cub_volmap` (the binary alone) and `cub_volmap-<X.Y>-linux-x86_64.tar.gz` (binary, LICENSE, NOTICE, `LICENSES/musl-COPYRIGHT`, `LICENSES/llvm-LICENSE.TXT`, README.md, docs/usage.md, HEADER_SOURCE.txt), each with a `.sha256` |
| Release notes | Generated `RELEASE_NOTES-<X.Y>.md`: install lines, header provenance, supported range, checksums; the **Changes** section is written by hand before publishing |

```sh
# cut a release (maintainers)
sh tools/release.sh 0.7            # clang+LLVM+musl static build + checks + dist/: binary, tarball, .sha256, notes
git tag -a cub_volmap-v0.7 -m "cub_volmap 0.7" && git push origin cub_volmap-v0.7
sh tools/release.sh 0.7 --publish  # or let the workflow below create the draft release
```

`tools/build_release.sh` downloads `musl 1.2.6` and `LLVM 22.1.8` official source tarballs into `${XDG_CACHE_HOME:-$HOME/.cache}/cub_volmap-toolchain`, verifies their pinned SHA-256 checksums, builds them with `clang`/`clang++` against kernel UAPI headers only (never host `/usr/local/musl` or glibc), caches the built toolchain, and checks the linker map and `.comment` section for zero GNU/GCC traces. `sh tools/release.sh 0.7 --glibc` builds with the host `g++` instead (static glibc, kernel >= 3.2; not for releases).

`tools/ci/cub_volmap-release.yml` is a GitHub Actions workflow for the monorepo root (`.github/workflows/`): pull requests touching the tool run `tools/update-headers.sh --check` (stops on exit 2 or 3), the pinned `clang-22` static release build, `tools/check-build-warnings.sh`, a run of the binary inside a `centos:6` container, a CLI smoke check, and the checks that need no database (`tools/tests/check-repros.sh` on synthetic volumes and seven more); a pushed `cub_volmap-v*` tag does the same and opens a **draft** release with the assets; `workflow_dispatch` packages a given version without releasing.

## Limitations

- Read-only findings are advisory. While a server is writing, the sector table and file pages reach disk at different times, so `--check` can report findings (exit 2) on a healthy database: 119 of 129 runs under heavy table create/drop load, none of 15 under light load or after the server stopped. A note says so when it applies; stop the server and check again, and run `cubrid checkdb` for authoritative corruption checks.
- TDE-encrypted pages are detected (`E`) but never decrypted without keys.
- In non-root restricted `/proc` (`hidepid=1`/`2` or `EACCES`), unobservable server processes are reported as `unknown` without pausing scans or refreshes.

## License

Apache License 2.0 ([LICENSE](LICENSE), [NOTICE](NOTICE)) — aligned with CUBRID.
