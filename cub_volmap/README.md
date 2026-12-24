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

## Build from source

To build from source instead:

```sh
# Default offline build (uses vendored headers in third_party/cubrid_headers/, no CUBRID checkout or network needed)
sh tools/build_standalone.sh

# Optional: build against a local CUBRID 11.5 (develop) checkout; older checkouts (<= 11.4) are not supported with SRC=
SRC=/path/to/cubrid-src sh tools/build_standalone.sh

./cub_volmap --version
# cub_volmap 0.7 (headers: <commit-sha>, CUBRID 11.5.0, vendored; supported volumes: 10.1-11.5)

# Optional smoke test (pass a volume file, *_vinf, or database name to run --plain and JSON checks;
# without an argument, build + CLI basics run and volume analysis is skipped)
sh tools/smoke-test.sh /path/to/<db>/<db>
```

Additional regression check scripts in `tools/`:
- `tools/check-output-guard.sh` — verifies `-o` refuses overwriting DB files, symlinks/hardlinks, and block devices
- `tools/check-heap-slots.sh` — verifies `PAGE_HEAP` slot 0 / bestspace map dead stats, slot labels, and `[OOS]` gating
- `tools/check-version-detect.sh` — verifies `_lgat` release validation, fallback guards, and v10.0 `BelowMin` handling
- `tools/check-proc-monitor.sh` — verifies per-utility value-option parsing and `_lgat` `F_GETLK` server PID matching
- `tools/check-diskio.sh` — verifies `/proc/diskstats` error clearing, transient recovery, PID-change reset, and overlayfs `/proc/<pid>/io` sampling
- `tools/check-build-warnings.sh` — verifies both dev (`g++`) and release (`clang++`) builds emit 0 warnings
- `tools/tests/` — synthetic-volume reproducers for the review fixes (`check-repros.sh`, ASan/UBSan/TSan), sanitizer runs of the binary, chain-break / tracker / option / bufmap checks; see `tools/tests/README.md`

Vendored headers in `third_party/cubrid_headers/` comprise 16 unmodified CUBRID `develop` headers (pinned commit in `HEADER_SOURCE.txt`, not a release tag), 2 generated headers (`gen/`), and 2 minimal stubs (`stub/`).

## Usage & Options

Accepts a database name, `*_vinf` path, or volume file path directly (without `vinf` or CUBRID env vars, permanent volumes follow the volume header chain).

```sh
cub_volmap --check --plain <db>              # batch map + structural findings (exit 2 if any)
cub_volmap -i <db>                           # interactive TUI browser
cub_volmap -i -m -B bcb.dump <db>           # OS page cache (-m) + buffer pool (-B) overlay
cub_volmap --format=json <db> -o out.json    # schema v1 JSON output
cub_volmap --plain /path/to/<db>/<db>        # open directly from a volume file
```

| Option | Summary |
|---|---|
| `-i, --interactive` | Full-screen browser (`space`/`enter` drill-down, `f` files, `!` diagnostics, `p` chain, `m` residency, `b` bufmap, `a` auto-refresh, `r` refresh, `l` KO/EN, `h` help, `q` quit) |
| `-w, -r, --wide, -f` | Grid columns (`max 240`, `-w` overrides `--wide`), rows (`1..64`), `136` cols, full 1-page-per-cell dump |
| `-V, --volume=N[,N...]` | Restrict view, findings, `--warn-idle`, and unsupported-version warnings/exit 3 to selected volume IDs |
| `-m, -B FILE, --deep, --io-limit=N` | OS `mincore` residency, optional buffer-pool overlay (`cub_top --bcb-dump`, pending in PR #7; standalone without `cub_top`), full-space density/forwarding scan, self read-rate cap in MB/s (default `0` = unlimited) |
| `--check, --warn-idle=PCT` | Integrity findings report (`exit 2`), permanent-volume idle threshold alert |
| `--format=json, --plain, -o` | JSON v1 output, ASCII no-ANSI output, write output to file |
| `--version, -h, --help` | Print version/header origin or CLI usage |

Exit codes: `0` clean, `1` usage/open error (including ambiguous DB name), `2` findings present, `3` incomplete/unsupported-version view (out-of-range version opened best-effort, or volume skipped), `130`/`143` batch `--deep` interrupted by `SIGINT`/`SIGTERM`. Full reference (Korean): [docs/usage.md](docs/usage.md).

## Supported CUBRID Versions

| Version | Status | Notes |
|---|---|---|
| `10.1 ~ 11.5 (develop)` | **Supported** | `10.1` uses pre-watermark layout; `10.2–11.3` adjust `-8B` before `vol_creation`; `11.4` and `11.5 (develop)` add `vol_creation` / `FILE_OOS` + `PAGE_OOS` |
| **Out of range** (`<= 10.0`, `> 11.5`, or unlisted intermediate) | **Best-effort view (`exit 3`)** | Not blocked: selects the closest registered spec (`< min` → lowest spec, `> max` → highest spec, between → highest spec `<=` detected), displays `unsupported volume version <ver> - shown using <spec> layout, values may be wrong` (distinct from `CORRUPT`, sticky in `-i` top bar & drilldown, JSON `notes[]` only, no integrity `findings[]`), and guards bounds against file size (`?` on cells/preview, `unknown` reservation/idle metrics in batch/TUI, `"stab_trusted": false` + `null` in JSON when `stab` is untrusted; `<= 10.0` headers always treat `purpose` and `stab` as untrusted / `unknown`). Truly unknown versions (no version & unparseable magic) remain `unknown`. |

## Updating Engine Headers & Struct Copies

```sh
sh tools/update-headers.sh --check           # compare vendored headers + mirrored struct sources vs develop (no writes)
sh tools/update-headers.sh --update --build  # update headers + HEADER_SOURCE.txt and verify build
sh tools/smoke-test.sh [db-or-volume-file]   # offline build + CLI smoke check
git add third_party/cubrid_headers && git commit
```

Supports `REF=<tag|sha>` and `SRC=/path/to/cubrid` (refuses `--update` if target headers in `SRC` have uncommitted edits). `--check` also diffs the 5 upstream source files mirrored in `src/ondisk/storage_ondisk_layout.hpp` against the baseline commit so layout drift is flagged without automatic edits. When a new CUBRID version is released:
1. Run `sh tools/update-headers.sh --check` (or `SRC=/path/to/cubrid sh tools/update-headers.sh --check`) to inspect both header diffs and `STRUCT SOURCE CHANGED` diffs for `disk_manager.c`, `file_manager.h`, `file_manager.c`, `slotted_page.h`, and `oos_file.hpp`.
2. Update headers with `sh tools/update-headers.sh --update --build`, then apply any struct layout changes to `src/ondisk/storage_ondisk_layout.hpp` (plus `src/ondisk/*`, `src/storage/*`, `src/core/FormatUtil.cpp`).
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

`tools/ci/cub_volmap-release.yml` is a GitHub Actions workflow for the monorepo root (`.github/workflows/`): pull requests touching the tool run the pinned `clang-22` static release build, `tools/check-build-warnings.sh`, a run of the binary inside a `centos:6` container, and a CLI smoke check; a pushed `cub_volmap-v*` tag does the same and opens a **draft** release with the assets; `workflow_dispatch` packages a given version without releasing.

## Limitations

- Read-only findings are advisory and affected by live-server snapshot skew; run `cubrid checkdb` for authoritative corruption checks.
- TDE-encrypted pages are detected (`E`) but never decrypted without keys.
- In non-root restricted `/proc` (`hidepid=1`/`2` or `EACCES`), unobservable server processes are reported as `unknown` without pausing scans or refreshes.

## License

Apache License 2.0 ([LICENSE](LICENSE), [NOTICE](NOTICE)) — aligned with CUBRID.
