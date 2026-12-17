# Stage 3 · Query and re-sort entry points

## Contract for both roles

Replace `filequeryrunner.h/.cpp` and the internal declaration headers `filefilter.h` and `filesort.h`. Inputs are the approved query, match and index files, `filecategorizer.h`, stores and ticket, the signature sheet, UI window/hub/snapshot and existing tests. The private build keeps the filter, sorter and strip implementations. Compile them against the new headers, including the directory sort called by the approved index.

- Preserve `SortKey` (None, Name, Size, Modified, Links, Owner, Group, Permissions, Folder) and `SortSpec` defaulting to Size descending. `QueryRequest` borrows index, entries, names, optional query and cancellation counter. Defaults include root 0, Files, one thread, no ranking. `QueryResult` owns rows, ranking, generation and invalid/cancelled flags. `MatchRanking` pairs preorder row IDs with tier bytes, plus four counts. Its emptiness reflects name hits even when the folder-only count is positive. `SortResult` reports cancellation.
- `detail::filterRows(request, rank, rows, ranking)` takes a validated request and empty outputs. Success yields preorder rows. `detail::sortRows(request, rows, sorted)` borrows input and writes a separate empty vector. `detail::sortDirsByName(entries, names, dirs, sorted, cancel)` orders non-root indices from a const span by folded name then index. All return bool, with false indicating cancellation and unusable scratch.
- `runFileQuery` validates before cancellation. Require all three pointers even for empty input, an in-range root, Files mode and either null query or at most eight nonempty Text terms, valid active filter kind and category/type index, and ordered time bounds. Invalid returns only invalid and generation (zero absent an index). A valid cancelled job retains generation and returns no rows, hits or counts. Zero matches is success.

## Implementer brief

Make the two public routes short enough to follow directly. For a valid query check the ticket on entry, enable ranking only for requested text, filter once, sort only if more than one row and key is not None, and check again before returning owned results. Keep ranking independent of sort. Discard all partial work on cancellation.

For `sortFileRows(rows, request)` check stale first, including zero and one row. A live tiny job or missing index/store is a successful no-op. Otherwise use only stores, index, sort, thread count and ticket. Ignore root, mode, query and ranking. Even None must restore ascending preorder from permuted input. Commit by swap after successful sort and a final ticket check. Cancellation preserves every input row in its original position.

Use `filter: invalid*`, metadata validation, `sort*`, `ranking*` and `cancellation*` in `tests/filelist_tests.cpp`. Add missing-pointer and invalid-plus-stale cases with generation, invalid term kind/empty text, live missing-store re-sort, and a query with rank requested but only metadata. Re-sort a reversed subset with deliberately irrelevant root/mode and no query. Confirm the subset survives. Prove a tiny cancelled job cannot publish.

### Publication probe for this stage and final integration

`tests/filelistfilters_tests.cpp` tests dates only. Supply a disposable Qt Widgets executable linked to `ldirstat_ui` in the operator's separate test copy. Add a test-only target `filelist_publication_probe` there and run `QT_QPA_PLATFORM=offscreen timeout 30 build/filelist_publication_probe`. Configure that copy with `scripts/build.sh` after adding the target. Retain its source, build instructions and trace for independent replay. Keep it out of the production tree and benchmark builds.

1. Open a hub window on an immutable fixture with distinct A and B results and several mixed-tier B hits. For example, use the ProjectsTree data with A = `main.cpp` and B = `ldirstat`. Wait for the initial snapshot and drain pending events. Record model resets and snapshots through the table model. Use a single window and one outstanding job. Submit A using the line edit and Return.
2. With a one-shot event filter on the hub, intercept the queued completion (MetaCall) after A has finished work and before dispatch. Disarm it and synchronously submit B, then signal two Folder header clicks before B can publish. Release A's completion. No sleeps. Bound the event loop and fail if the expected sequence was never observed.
3. A cannot reset B's busy state or publish. The previous snapshot and indicator remain until B's pending result is re-sorted to Folder descending. Assert a single new publication, correct rows, ranking, strip, query, allocated bytes, counts and indicator after dispatch. Follow with a standalone header click. Check identity of query and nonempty ranking, unchanged bytes, new row order and recomputed strip. Count filter and sort calls with a disposable trace on the new runner to exclude refiltering.
4. Repeat with `closeAll()` before dispatch. Distinguish the model clear from publication. No late result or store read after the join. Reopen on a fresh generation. Include a stale sort completion superseded by a new query. Check the guard even if the core finished successfully.

**Submit** the four files and tests, an outcome matrix including generation and input preservation, the replayable probe and event log, and gate results.

## Reviewer brief

Trace the B job above from `applyQuery` through validation, the filter result, pending snapshot, re-sort of a copy and final publish. Identify which decision belongs to the runner, window and hub. Check why a final core poll cannot protect a delayed GUI callback. Look for an unnecessary copy of rows or ranking and confirm invalid precedence and no-op semantics.

Run **Release and analysis** with wide tidy, **Threads**, **Filter**, **Sort** and **Latency** (polling). Run the publication probe separately. This boundary only moves or swaps owned vectors. If buffer/index logic enters the change, add **Memory** with `cases='filter*,ranking*,sort*,cancellation*'`.

**Human decision evidence** includes reproduced invalid and cancellation outcomes, identity and call counts for re-sort, GUI reset sequence including close, command results, before/after timing and the reviewer trace. Return any stale publish, changed input on cancellation or second filtering pass.
