# File List rewrite progress

**Stage 2 is approved on `file-list-core-rewrite`.** Stage 3 is next.

The [rewrite plan](../filelist-rewrite-plan.md) and briefs were committed in `35151aa`. The original behavior and performance baseline stays pinned to `5734cfc53d46ea2cd6d91d1d85c225d439a669f9` throughout the rewrite.

| Stage | Status | Commit | Verification |
|---|---|---|---|
| Preparation and isolation | Complete | `5734cfc` (baseline) | Original captured and isolated exports checked |
| [1. Query and match rules](01-terms.md) | Approved | `c9e7550` | Passed independent review and verification |
| [2. Shared preorder index](02-index.md) | Approved | — | Passed independent review and verification |
| [3. Query and re-sort entry points](03-runner.md) | Pending | — | — |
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

## Handoff and updates

Supply the operator's [standard packet](packet.md), the approved query, match and index files and the cumulative `tests/filelist_tests.cpp` for Stage 3. Keep all unreplaced File List sources, Git history and removed-code diffs out of both role exports.

After each review, update the table and append a short stage record covering decisions, findings and fixes, [verification results](verification.md), performance changes and any approved deviations. Record human approval separately from the reviewer's recommendation. Add the commit ID once available. Keep raw logs and private builds outside Git.
