# Stage 7 · Best name matches and final integration

## Contract for both roles

Replace `filestrip.h/.cpp`. Use all approved core files, the strip declaration sheet, `FileListSnapshot::pickStrip`, window, hub, model, row map, delegate and tests. Include the approved offscreen publication probe and its replay instructions in this packet. No outstanding implementation remains. Build once from the complete approved source set plus this candidate, excluding every original File List core file. The unchanged CMake targets must build without probes or adapters.

- `selectStrip(ranking, request, k)` returns at most k global rows, default five. Only the aligned preorder name hits and tier bytes are candidates. A re-sort request can have null query and ranking disabled. Use the supplied ranking, stores, index, sort, thread count and ticket. Missing index or store, zero k or no hits gives an empty strip.
- Order by better tier first, then the approved column order including folded tail and ascending row tie. ViaFolders contributes only to counts. A candidate may also occur in the main list. Never remove it from the main rows.
- `stripVisible(ranking, mainRows, strip)` requires at least two populated tiers counting ViaFolders, a nonempty strip and a strip different from the same-length main prefix. A shorter main vector cannot repeat the whole strip. Visibility stays separate from selection. The snapshot clears a hidden strip.

## Implementer brief

Let one comparison operation extend the approved sort order with tier. Divide the hits into contiguous ranges. Use the number of complete groups of 32,768 hits clamped between one and the requested worker limit (at least one). This differs from filter worker sizing. Reuse joined workers where appropriate. Maintain a bounded sorted best k per worker, with room for an insertion. Once full, reject strictly worse tiers before reading entries or names. Equal tiers still compete. For Folder use the index's parent lookup. Do not retain keys for all hits. After join reduce at most workers × k candidates to the final IDs. A globally winning hit must be among its own partition's best k.

Poll hit scanning with the supplied ticket. If any worker observes cancellation discard all partial lists. A short scan can finish before the first periodic poll. Preserve this distinction and the GUI completion guard. Do not silently introduce a stronger public stale-ticket guarantee. Always join before returning.

Use `strip*`, `ranking*`, `filter: modified time combined*` and `cancellation*` in `tests/filelist_tests.cpp`. Compare exact IDs to the reference column order followed by stable tier ordering for every key and direction, one and eight workers and k of 1, 5 and 12. On ProjectsTree, the two names exactly matching `ldirstat` outrank larger partial hits. Their relative order changes with Size direction.

Add zero k, missing stores, k larger than the hit count, query-less re-pick, equal-tier winners in different partitions and a stale large selection under a `cancellation: strip*` prefix. Characterize a one-hit stale selection separately from a worker that observes cancellation. Check two populated tiers with only one name tier. For main [7,3], hide [7,3] and show [3,7] when tiers are mixed. Hide both for one tier.

Replay the supplied publication probe against the complete build. Confirm a superseded completion cannot change the model even when selection returns rows. With a visible strip of size s check the header at 0, strip at 1 through s, main header at s+1 and main rows starting at s+2. With no strip the mapping is direct. Verify highlights still use the published query and the byte total counts main rows once.

**Submit** the final pair and tests, exact selected and visible rows, bounded-storage evidence, full publication log, a manifest covering all 16 replacement files and the gate results below.

## Reviewer brief

Trace one mixed-tier query and a subsequent Folder click from `applyQuery` through the published snapshot. Explain the origin of the ranking, why a late equal-tier hit can displace a local winner, how the shared order resolves tail and row ties, when visibility changes and why the second operation cannot refilter. Check the newest ticket and the hub close fence. Verify no remaining original body, temporary adapter or hidden build input is needed from the allowlist and clean-build record.

Run **Release and analysis** with narrow tidy on `src/core/filelist/filestrip.cpp` and `src/ui/filelist/filelistsnapshot.cpp`, **Memory** with `cases='strip*,ranking*,cancellation*'`, **Threads**, **Rank** and **Latency** (polling). Latency has no direct strip measurement. Use the targeted cancellation cases and Qt probe for that gap. For final cumulative sign-off rerun **Index**, **Filter**, **Meta**, **Sort** and **Extra keys** with checks on against the original. Include both existing test suites and the separate offscreen run.

**Human decision evidence** includes exact top-k and visibility results, the two-route trace, fresh build manifest, publication and close logs, all checks and cumulative performance tables. Return any stale snapshot, disagreement between strip and main order, retained full-hit buffer or unresolved regression. Stop for human approval of the rewrite before beginning the separate filename-only feature.
