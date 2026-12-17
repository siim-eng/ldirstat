# Stage 8 · Filename-only search

## Contract for both roles

Start from the approved stage 7 tree with all 16 rewritten files, tests, UI callers, publication probe and verification evidence. No legacy component remains. Build the whole application and tests normally. This stage introduces a new search scope. Keep the existing relative-path mode as the default in every window.

**Filename only** searches all indexed non-directory entries under the chosen root, including those in nested directories. Every text term must occur in the same file name. No directory name may contribute to membership, ranking or highlighting. Search remains substring-based. A full name match keeps its existing **NameIs** priority over **NameContains** in Best name matches. The main table still follows its selected column and direction. The ranking checkbox controls collection and display independently of scope.

Extend `FileQuery` in `filequery.h` with a trailing `TextScope scope` defaulting to `TextScope::RelativePath`. The other value is `TextScope::FileName`. Keep parser syntax, term cap, folding, metadata and list mode unchanged. Scope alone is not a predicate. Reject unknown scope values in `filequeryrunner.cpp` with the normal invalid outcome. The existing query object carries scope into the worker and immutable snapshot. No parallel flag in the request or snapshot.

## Implementer brief

**Filter.** In `filefilter.cpp`, keep the empty range and metadata-only shortcuts ahead of text dispatch. Keep the approved path walk for RelativePath. For FileName with text, use the flat file interval and existing file-slice scheduling, cancellation and ordered join. Do not construct paths, walk ancestors, inspect directory names or qualify a subtree by its folder. A literal term containing `/` cannot occur in a filename. Return a successful empty match set for that case, subject to normal cancellation.

Apply active type and time predicates before reading a file name. Fold the name once into reusable worker scratch. With ranking off, stop at the first missing substring. With ranking on, reuse the existing name classifier with name start zero and reject any missing term. Preserve dotfile and numeric suffix rules. All accepted ranked text rows are name hits in preorder. Only NameIs and NameContains counts may be positive. With ranking off the same rows pass and ranking stays empty. No second filter pass or post-filtering of path results.

**Highlighting.** In `filematch.cpp` make `classifyFileRow` honor the query scope. For FileName classify only the name and leave folder spans empty. If a caller supplies a nonempty relative folder, add only its byte length plus one to nonempty name spans to preserve the existing coordinates. Never search or fold that folder. Update the public contract comment in `filematch.h` as needed.

**Smallest proposed caller changes for human approval**

| Caller under `src/ui/filelist/` | Change and reason |
|---|---|
| `filelistwindow.h` and `FileListWindow` constructor in `filelistwindow.cpp` | Add one initially unchecked `QCheckBox *filenameOnlyCheck_` labeled “Filename only” beside the search field. On toggle update the placeholder, stop the debounce timer and call `applyQuery(false)` with current text. Use the existing pending-index behavior. |
| `FileListWindow::applyQuery` and `sameQuery` in `filelistwindow.cpp` | Set `parsed.query.scope` from the checkbox beside the metadata assignments. Compare scope when terms are present so unchanged text is re-filtered on scope changes. With no terms keep the choice in the control for the next text search and avoid a redundant scan. |
| `FileListDelegate::highlights` in `filelistdelegate.cpp` | Read scope from the published query. For FileName return no Folder highlights and use an empty folder for the Name cell, skipping `folderPathUtf8` and keeping the cell offset zero. Folder display and sorting remain available. |

Leave the hub, model, snapshot, sorting and strip code unchanged. A scope switch with text starts a new filter ticket. A header click reuses the matched rows, query, byte total and ranking as before.

**Acceptance.** Add `filter: filename*`, `ranking: filename*` and `cancellation: filename*` cases in `tests/filelist_tests.cpp`. Compare both ranked and unranked results to an independent scan of just the stored file names, including nested roots and one versus multiple workers. Preserve `tests/filelistfilters_tests.cpp` minute boundaries. Neither existing suite covers the scope toggle.

| Terms | Relative path | Filename-only result |
|---|---|---|
| `build` | `build/other` | Excluded even though the directory matches |
| `build` | `build/BUILD` | NameIs, highlight only BUILD |
| `build` | `src/build.ninja` | NameContains, below BUILD in the strip even if larger |
| `src main` | `src/main.cpp` | Excluded, while `other/src-main.cpp` passes |
| `c/core/f` | `src/core/fileindex.cpp` | Excluded, still a hit in path mode |
| `bashrc` or `.so` | `home/.bashrc` or `lib/lib.so.6.1` respectively | Both keep NameIs |

Use a mixed-tier fixture with the partial hit first by Size to ensure the strip is visible. Verify ties by ascending row, no strip for one tier, no folder spans even for repeated terms, UTF-8 byte offsets, slash-only input, combined metadata and unknown times. Check stale and mid-scan cancellation including an empty result. In a disposable probe with SortKey::None count directory name reads during filtering and require zero with ranking both on and off. Check zero name reads on metadata-only input.

Extend the approved offscreen probe. Hold the completion for path text `build`, toggle scope with identical text, then release the older completion. Only the filename result may publish. Exercise pending text, switching back and a header re-sort. Check the visible highlights against the snapshot, including while a newer job is pending. Run `QT_QPA_PLATFORM=offscreen timeout 30 build/filelist_publication_probe` in the probe build.

**Submit** the scoped core and caller edits, test results, per-mode rows and tier counts, directory access counters, offscreen trace, and the measurements below.

## Reviewer brief

Trace the same `build` query from the checkbox through query comparison, flat scan, Exact versus Contains, ordered join, strip and delegate. Explain why `build/other` cannot pass, why `build/BUILD` retains top priority and why the old path snapshot cannot overwrite the new results. Confirm switching off ranking leaves membership unchanged. Verify the filename route needs no directory data beyond the root's row bounds and that re-sorting never starts a new search.

Run **Release and analysis** with `scripts/cppcheck.sh --all` and wide tidy, **Memory** with `cases='filter*,ranking*,strip*,cancellation*'`, **Threads**, **Filter**, **Meta**, **Rank** and **Latency** (polling). Replay the offscreen and access probes. Compare existing modes with the pinned original and inspect stage 7 results for attribution.

The original has no filename-only timing. In a disposable copy of `bench/filelistbench.cpp` set the scope of the parsed filter queries to FileName before timing. Use the same Filter and Rank arguments, inputs and affinity for separate new-mode measurements, with and without checks. Record the harness adjustment and raw times. Compare output to the filename reference. Different hit counts across scopes are expected, so do not feed those runs to the unchanged-behavior comparison or claim an equivalent-work speedup.

**Human decision evidence** includes the minimal caller changes, exact-versus-partial strip example, membership and highlighting checks, zero directory reads, stale-job and re-sort traces, regression comparisons and separate new-mode timings. Return any folder contribution, changed exact tier, stale publication or unapproved performance tradeoff. Stop for human approval.
