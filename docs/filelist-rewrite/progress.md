# File List rewrite progress

**Stages 1 through 3 are approved on `file-list-core-rewrite`.** Stage 4 is next.

The [rewrite plan](../filelist-rewrite-plan.md) and briefs were committed in `35151aa`. The original behavior and performance baseline stays pinned to `5734cfc53d46ea2cd6d91d1d85c225d439a669f9` throughout the rewrite.

| Stage | Status | Commit | Verification |
|---|---|---|---|
| Preparation and isolation | Complete | `5734cfc` (baseline) | Original captured and isolated exports checked |
| [1. Query and match rules](01-terms.md) | Approved | `c9e7550` | Passed independent review and verification |
| [2. Shared preorder index](02-index.md) | Approved | `ef720e7` | Passed independent review and verification |
| [3. Query and re-sort entry points](03-runner.md) | Approved | — | Passed independent review and verification |
| [4. Parallel execution](04-workers.md) | Pending | — | — |
| [5. Filtering and ranking](05-filter.md) | Pending | — | — |
| [6. Ordering](06-order.md) | Pending | — | — |
| [7. Best name matches](07-strip.md) | Pending | — | — |
| [8. Filename-only search](08-filename.md) | Pending | — | — |

## Stage 1 · Query and match rules

The maintainer approved the five reviewed files in `c9e7550`. The parser owns folded words and diagnostics. Ranked filtering and visible highlights share the same name rules. The UI and public interfaces stayed unchanged.

- **Review.** The implementer fixed repeated string growth for long tokens and removed the query header's dependency on entry stores. The independent reviewer found no outstanding issues. No performance tradeoff was requested.
- **Behavior.** Five new regression tests passed against both the original and the replacement. All 50,005 comparison cases matched byte for byte. For `re/fi` in `Ä/core/File`, the Qt delegate highlighted `re` in the folder and `Fi` in the name.
- **Verification.** Release CTest passed 12/12. Formatting passed and static analysis introduced no new findings. ASan and UBSan passed 10 supporting tests and 10 focused cases. Both runs required a rerun outside the sandbox for LeakSanitizer to inspect the processes.
- **Performance.** All 60 benchmark launches agreed on result counts and 73.7 MB of index memory. Unranked medians of at least 5 ms changed by −1.0% to +1.1%. Ranked `.iso` improved by 3.2–4.0% across both runs and thread counts. Neither comparison flagged a slowdown.

The local report and file hashes are in `build-filelist-stage1-c39c8365/report.md` and `build-filelist-stage1-c39c8365/candidate.sha256`. These artifacts are outside Git.

## Stage 2 · Shared preorder index

The index collects direct files before descending, closes subtree ranges on the way back up, builds the reference lookup and assigns folder ranks. In FolderTree, `a/b/b1` is row 8 under directory 5. The subtree `a` takes ranks 1 and 2, placing `a/b` ahead of `a-c` at rank 3. No public caller or UI changes were needed.

- **Behavior.** Both new regression cases passed against the frozen original. They cover a populated mount across store pages and the spare capacity cutoff. The full comparison matched every file reference, parent, directory record and rank across 11 million entries. Both indexes used 77,254,200 bytes.
- **Findings and fixes.** A chain of 262,145 directories with no propagated totals exposed excess file capacity. The revised index trims it in cancellable slices and matches the original at 16,777,336 bytes. The exact capacity test with polling disabled assumes the current standard library's vector growth policy. A local cppcheck suppression preserves the final atomic ticket check because cancellation can arrive during construction.
- **Verification.** Both clean builds passed Release CTest 12/12, 16 focused cases, ASan and UBSan 10/10 plus those 16 cases, and targeted TSan 2/2 plus four cancellation cases. Formatting passed. Both static checks matched the original diagnostics. The working tree also passed Release CTest 12/12.
- **Performance.** Median build time fell by 6.4% and 8.2% with polling, and by 8.6% and 11.9% without polling. Neither Folder comparison flagged a slowdown. All 54 index cancellations succeeded. The latency shifts reversed direction on repeat.
- **Review.** The independent reviewer verified both fixes and recommends accepting manifest `e0953675`. No blocking issues or proposed performance tradeoffs remain.

The local report and file hashes are in `build-filelist-stage2-e0953675/report.md` and `build-filelist-stage2-e0953675/candidate.sha256`. These artifacts are outside Git.

## Stage 3 · Query and re-sort entry points

`runFileQuery` validates before checking the ticket, requests ranking only for text, filters once and sorts only when needed. `sortFileRows` accepts an existing subset and swaps in the new order after a final ticket check. The UI, filter, sorter and strip implementations stayed unchanged.

- **Behavior.** Four new tests passed all 181 assertions against the original and the replacement. They cover missing inputs, invalid requests with stale tickets, generation retention, metadata without ranking, a reversed subset and a stale single hit. Selecting None restored rows 4,2,0 to 0,2,4 even with descending set.
- **Publication.** A completed search for `main.cpp` queued before `ldirstat` could neither publish nor clear the busy state. Two Folder clicks during filtering produced one new snapshot with seven files and 249 allocated bytes. A standalone click changed the order and strip, kept both query and ranking identities and left the filter count at three. Closing cleared the model and reopening used generation 2. A successful stale sort also failed to publish.
- **Cancellation.** The disposable probe changed the ticket immediately after a successful filter, query sort and standalone sort. Both queries discarded all output and the standalone sort preserved both input positions. The Linux probe guards the store objects during post-join dispatch on 4 KiB pages. It cannot catch reads through separately cached arena pointers.
- **Verification.** Both clean builds passed Release CTest 12/12, 29 focused cases, five Qt date cases and targeted TSan 2/2 plus five cancellation cases. The Qt event logs were identical. Formatting passed and static analysis matched the original findings. The working tree also passed Release CTest 12/12.
- **Performance.** All 94 launches agreed on counts and 73.7 MB of index memory. Follow-up comparisons put the flagged eight-thread changes at +1.7% for an empty query against Stage 2, +2.5% for ascending Size and −0.2% for ascending Modified against the original. The independent latency run recorded 107/108 cancellations on each side, including 8/9 for the single-thread five-million-hit filter.
- **Review.** The independent reviewer recommends accepting manifest `037e895d`. No blocking findings or reproducible slowdown remain. No performance tradeoff is proposed.

The local report and file hashes are in `build-filelist-stage3-037e895d/report.md` and `build-filelist-stage3-037e895d/candidate.sha256`. These artifacts are outside Git.

## Handoff and updates

Supply the operator's [standard packet](packet.md), all ten approved File List files and the cumulative `tests/filelist_tests.cpp` for Stage 4. Keep all unreplaced File List sources, Git history and removed-code diffs out of both role exports. Retain the disposable publication probe for Stages 7 and 8.

After each review, update the table and append a short stage record covering decisions, findings and fixes, [verification results](verification.md), performance changes and any approved deviations. Record human approval separately from the reviewer's recommendation. Add the commit ID once available. Keep raw logs and private builds outside Git.
