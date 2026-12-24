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
| `check-options.sh [db]` | registered DB (`lbvdb` default) | Option parsing, exit codes, `-i` conflicts, `--warn-idle` |
| `check-bufmap-flags.sh` | none | `--bufmap` snapshot bit decoding (buffered / unflushed / flushing) |

Reproducers run by `check-repros.sh` (all synthetic volumes written to a temp dir):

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
- `repro_p2_4_tracker.cpp` — tracker walk rejects TDE pages, clamps `n_items` to `userSize`, honours the stop flag
- `repro_p2_3_copy_shadow.cpp` — only with `VINF=<db_vinf>`: `copyShadowToRead()` copies 0 bytes when nothing changed

Server-dependent checks (`check-refresh.sh`, `check-env.sh`, `check-procstate.sh`,
TUI/PTY drilldown checks) are kept out of the PR tree on purpose.
