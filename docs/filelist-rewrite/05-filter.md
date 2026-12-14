# Stage 5 · Filtering and compact ranking

## Contract for both roles

Replace `filefilter.cpp`. Use the approved term rules, index, runner and internal declarations, worker helpers, store types, `filecategorizer.h`, `cancelticket.h`, UI filter controls and tests. The approved runner calls `detail::filterRows(request, rank, rows, ranking)` after validation. The private build still supplies sorting and strip selection. First exercise the filter with SortKey::None so later work cannot mask mistakes.

The request borrows immutable data. The outputs start empty. Return true for completed matches including zero, false for observed cancellation. Emit global row IDs exactly once in ascending preorder within the selected subtree. `rank` is true only for text. It may add ranking but cannot change membership or row order. No Qt or UI date calculations.

## Implementer brief

Give the filter entry point the route decision. Prepare the type and minute predicate once. Active metadata accepts regular files only, including for Unknown. Match an exact file type or map the type through `FileCategorizer::categoryForType`. Intersect that with inclusive minute bounds. Exclude unknown minute zero. A lower bound of zero becomes one, so [0,0] is valid and empty. Without metadata include symlinks and special files. Keep these rules identical on all routes.

| Input | Work before sorting | Required shortcut |
|---|---|---|
| Null or empty query | Reserve and emit [root.fileBegin,root.fileEnd) with polled fills | Neither store is read |
| Only metadata | Split the flat file interval into contiguous slices and test entries | No path walk or name access |
| Relative-path text | Walk directory chunks and test all folded terms as an AND over the relative path | Reuse ancestor matches and test metadata before reading a candidate file name |

These are the three existing routes. Keep flat file slicing and ordered joining independent of the metadata predicate so stage 8 can reuse them. Defer the new scope and its UI to that stage.

Use one chunk for one worker and target four per worker otherwise. For text, divide the directory interval at increasing boundaries near equal cumulative counts of directories plus files. Use wide arithmetic and binary search on directory offsets and file starts. Avoid splitting a directory's direct rows or producing duplicate boundaries. For metadata, size workers by file count alone.

**One path worker owns one traversal.** Keep a reusable growable folded byte buffer and an ancestor stack. Each frame identifies a directory, its path length and the terms already satisfied there. Borrow up to eight needles. At a chunk start restore ancestors from the chosen root, whose path is empty. Exclude the root name and any leading slash. Restore the parent length and mask before a sibling. A new match must reach the append, so search absent terms in the new bytes plus at most term length minus one preceding bytes. Clamp the start to zero.

**Decide once whether an entire subtree qualifies.** When every term is satisfied in an ancestor and ranking is off, emit only the overlap of its remaining rows with this chunk. Apply active metadata even there. Skip file names. Resume at the next unprocessed directory. Otherwise scan direct files. For ranking, classify the name even if the ancestor matched everything. A name miss needs ancestor evidence or a trailing slash ending at the final separator. Fail the file if any term is absent. Use the approved name/exact masks and tier rules.

**Join in chunk order.** Write into local outputs and move completed chunks into their assigned slots. Keep only NameIs, NameContains and SomeInName rows in `nameHits`, paired one-to-one with `nameHitTiers`. Sum the counts and derive ViaFolders as total matches minus hits. No ranking means empty vectors and zero counts. Reserve once for joins, move a dense single buffer, release sparse excess and consumed chunks promptly. Poll during ancestor recovery, directory and file scans, bulk emission and joining. The runner discards failed output.

Exercise `filter*`, `ranking*`, `strip*` and `cancellation*` in `tests/filelist_tests.cpp`. Compare with independent path and tier references at one and multiple threads, including the 115,000-file chunk-order fixture. Check category counter and time histogram parity alongside the Qt preset boundaries in `tests/filelistfilters_tests.cpp`.

- `c/core/f` matches `src/core/fileindex.cpp` across two separators. `docs/res` can match wholly in ancestors. `/` excludes direct files. Under the research root neither docs nor research is inherited.
- For `build`, both `build/build.ninja` and `build/other` pass. Only the former has a name hit. For `build/` both are ViaFolders. Test a subtree spanning chunks with active metadata and a following sibling.
- Fill gaps with a path longer than 4 KiB followed by a short sibling, eight terms, and a cancelled ranked join. In a disposable instrumented build count entry and name reads **during filtering only** and inject a ticket bump at join. Show zero forbidden reads on both shortcuts and no published partial ranking. Remove instrumentation before measurements.

**Submit** the implementation and cases, route and access counts, matched rows and tier vectors for the examples, cancellation evidence and the gate results below.

## Reviewer brief

Trace the chunk beginning inside an already matched `build` ancestor with a minute bound. Follow reconstruction, clipping, a rejected file and the next sibling. Toggle ranking and identify exactly why a name must now be read, where a trailing slash is recognized and how completion order cannot affect the join. Inspect buffer growth, view lifetimes and retained capacity on sparse hits.

Run **Release and analysis** with narrow tidy on `src/core/filelist/filefilter.cpp`, **Memory** with `cases='filter*,ranking*,cancellation*'`, **Threads**, **Filter**, **Meta**, **Rank** and **Latency** (polling). Verify reader counts separately from throughput.

**Human decision evidence** includes exact serial/parallel results and ranking, the shortcut and join probes, metadata parity, all checks and timing by route. Return per-file path construction, a hidden metadata path walk, a duplicate boundary row or ranking-dependent membership.
