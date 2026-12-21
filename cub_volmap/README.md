# cub_volmap

Read-only, zero-lock visualizer and inspector for CUBRID volume files (`10.1–11.5`; out-of-range best-effort). Reads volume pages directly via `O_RDONLY` without connecting to `cub_server`.

![batch mode](docs/cli_execution.png)
![interactive drill-down](docs/interactive_drilldown.png)

## Install & Build

Prebuilt static binaries are distributed via **GitHub Releases** (see [Releases](#releases) below). To build from source:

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
| `-m, -B FILE, --deep` | OS `mincore` residency, optional buffer-pool overlay (`cub_top --bcb-dump`, standalone without `cub_top`), full-space density/forwarding scan |
| `--check, --warn-idle=PCT` | Integrity findings report (`exit 2`), permanent-volume idle threshold alert |
| `--format=json, --plain, -o` | JSON v1 output, ASCII no-ANSI output, write output to file |
| `--version, -h, --help` | Print version/header origin or CLI usage |

Exit codes: `0` clean, `1` usage/open error (including ambiguous DB name), `2` findings present, `3` incomplete/unsupported-version view (out-of-range version opened best-effort, or volume skipped). Full reference (Korean): [docs/usage.md](docs/usage.md).

## Supported CUBRID Versions

| Version | Status | Notes |
|---|---|---|
| `10.1 ~ 11.5 (develop)` | **Supported** | `10.1` uses pre-watermark layout; `10.2–11.3` adjust `-8B` before `vol_creation`; `11.4` and `11.5 (develop)` add `vol_creation` / `FILE_OOS` + `PAGE_OOS` |
| **Out of range** (`<= 10.0`, `> 11.5`, or unlisted intermediate) | **Best-effort view (`exit 3`)** | Not blocked: selects the closest registered spec (`< min` → lowest spec, `> max` → highest spec, between → highest spec `<=` detected), displays `unsupported volume version <ver> - shown using <spec> layout, values may be wrong` (distinct from `CORRUPT`, sticky in `-i` top bar & drilldown, JSON `notes[]` only, no integrity `findings[]`), and guards bounds against file size (`?` on cells/preview, `unknown` reservation/idle metrics in batch/TUI, `"stab_trusted": false` + `null` in JSON when `stab` is untrusted). Truly unknown versions (no version & unparseable magic) remain `unknown`. |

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

Each release ships one fully static Linux x86-64 binary (no glibc/libstdc++ requirement, kernel >= 3.2).

| Item | Convention |
|---|---|
| Git tag | `cub_volmap-v<X.Y[.Z]>` (e.g. `cub_volmap-v0.7`); the version string is passed to the build as `VOLMAP_VERSION` and shown by `--version` |
| Assets | `cub_volmap-<X.Y>-linux-x86_64.tar.gz` (binary, LICENSE, NOTICE, README.md, docs/usage.md, HEADER_SOURCE.txt) and `.sha256` |
| Release notes | Generated `RELEASE_NOTES-<X.Y>.md`: header provenance, supported range, checksum; the **Changes** section is written by hand before publishing |

```sh
# install from a release
sha256sum -c cub_volmap-0.7-linux-x86_64.tar.gz.sha256
tar xzf cub_volmap-0.7-linux-x86_64.tar.gz
cub_volmap-0.7/cub_volmap --version

# cut a release (maintainers)
sh tools/release.sh 0.7            # static build + checks + dist/ tarball, .sha256, notes
git tag -a cub_volmap-v0.7 -m "cub_volmap 0.7" && git push origin cub_volmap-v0.7
sh tools/release.sh 0.7 --publish  # or let the workflow below create the draft release
```

`tools/ci/cub_volmap-release.yml` is a GitHub Actions workflow for the monorepo root (`.github/workflows/`): pull requests touching the tool get a build + CLI smoke check, a pushed `cub_volmap-v*` tag builds in a Rocky Linux 8 container and opens a **draft** release with the assets, and `workflow_dispatch` packages a given version without releasing.

## Limitations

- Read-only findings are advisory and affected by live-server snapshot skew; run `cubrid checkdb` for authoritative corruption checks.
- TDE-encrypted pages are detected (`E`) but never decrypted without keys.
- In non-root restricted `/proc` (`hidepid=1`/`2` or `EACCES`), unobservable server processes are reported as `unknown` without pausing scans or refreshes.

## License

Apache License 2.0 ([LICENSE](LICENSE), [NOTICE](NOTICE)) — aligned with CUBRID.
