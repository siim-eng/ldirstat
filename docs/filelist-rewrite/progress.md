# File List rewrite progress

**Stages 1 through 6 are approved** on `file-list-core-rewrite`.

The [rewrite plan](../filelist-rewrite-plan.md) and briefs were committed in `35151aa`. The original behavior and performance baseline stays pinned to `5734cfc53d46ea2cd6d91d1d85c225d439a669f9` throughout the rewrite.

| Stage | Status | Commit | Verification |
|---|---|---|---|
| Preparation and isolation | Complete | `5734cfc` (baseline) | Original captured and isolated exports checked |
| [1. Query and match rules](01-terms.md) | Approved | `c9e7550` | Passed independent review and verification |
| [2. Shared preorder index](02-index.md) | Approved | `ef720e7` | Passed independent review and verification |
| [3. Query and re-sort entry points](03-runner.md) | Approved | `4f495e4` | Passed independent review and verification |
| [4. Parallel execution](04-workers.md) | Approved | `d0cf3a0` | Maintainer accepted the unchecked Name sort slowdown |
| [5. Filtering and ranking](05-filter.md) | Approved | `0f682ab` | Maintainer accepted the measured filter and ranking slowdowns |
| [6. Ordering](06-order.md) | Approved | `338637b` | Maintainer accepted the single-thread sort slowdowns |
| [7. Best name matches](07-strip.md) | Awaiting human decision | — | Review complete. Size strip selection for `a` took 2.1 ms longer with polling |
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

## Stage 4 · Parallel execution

`runWorkers` keeps worker zero on the caller and joins peers before rethrowing. `runTasks` creates state on its owning thread, claims tasks once and checks cancellation before dispatch. Row and tier writes use bounded slices when polling is enabled. Both existing consumers compile against the replacement header. The UI is unchanged.

- **Behavior.** Seven new tests passed 299 assertions on the original and the replacement. The original creates one caller state for zero tasks, even with a stale ticket. No task runs in that case. The reviewer forced overlapping work for 100 false returns, 100 cancellations and 100 exceptions. Both states were destroyed before return or rethrow. A separate eight-worker run completed all 32,769 tasks exactly once.
- **Verification.** Both clean builds and the working tree passed Release CTest 12/12. Each clean build passed ASan and UBSan 10/10 plus 14 focused cases, targeted TSan 2/2 plus 12 cancellation cases, and 100 repetitions of the worker tests. Formatting passed. Both static checks matched the original findings. An earlier build saw a transient extra thread in `/proc` after a join. An isolated reproducer observed this twice in 10,000 joins with every exit future ready.
- **Performance.** All 132 comparison launches agreed on counts and 73.7 MB of index memory. Both primary latency comparisons recorded 107/108 cancellations per side. The longer empty and dense filter comparison against Stage 3 ranged from −2.2% to +0.8%. Checked sort slowdowns did not reproduce. The UI uses a live ticket.
- **Accepted tradeoff.** With cancellation checks disabled, ascending Name on one thread over ten million rows was slower in all ten pairs against the original. Median increases were 3.0%, 4.2% and 5.3%. The direct Stage 3 comparison rose from 913.4 to 933.2 ms (+2.2%). A separate caller-only loop did not establish a fix against the original and was excluded.
- **Review.** The independent reviewer found no outstanding correctness, synchronization, scope or readability issue. The maintainer approved manifest `a6fc5cec` with the measured cumulative slowdown. Recheck this case during Stage 6 ordering work.

The local report and file hashes are in `build-filelist-stage4-a6fc5cec/report.md` and `build-filelist-stage4-a6fc5cec/candidate.sha256`. These artifacts are outside Git.

## Stage 5 · Filtering and compact ranking

An empty query emits a contiguous range. Metadata alone uses a flat scan. Text starts a relative-path walk. A non-root directory contributes its trailing slash to the folded prefix. Workers recover ancestor matches at chunk starts. Unranked searches can skip a matching subtree's file names, while ranking classifies each eligible name. The join consumes numbered chunks in preorder. No UI, interface, sorter or strip changes were needed.

- **Behavior.** Both added tests passed 40,348 assertions against the original. They cover eight terms over a path longer than 4 KiB and a minute-filtered subtree spanning chunks. The latter returned 20,003 rows for `build`, with 42 name hits. For `build/` it returned 20,002 rows, all via folders. All 600 requests on a second tree with 35,000 empty children and a directory with 99,999 files agreed with the original.
- **Shortcuts and cancellation.** In both instrumented builds an empty query read neither store. Minutes alone read 131,072 entries and no names. After an ancestor matched, enabling ranking raised file name reads from zero to 65,536, exactly the minute-eligible count. Changing the ticket after 16,384 rows and 8,192 paired hits and tiers returned cancellation with generation 202 and no partial results. A separate dense result retained only 64 hit and tier slots for 64 name hits.
- **Verification.** Both clean builds and the working tree passed Release CTest 12/12. Each clean build passed 33 focused cases, five Qt date cases, ASan and UBSan 10/10 plus 30 focused cases, and targeted TSan 2/2 plus 12 cancellation cases. Formatting passed, narrow clang-tidy was clean and cppcheck matched the 22 original findings.
- **Performance.** All 120 primary launches agreed on counts and 73.7 MB of index memory. Both candidate runs cancelled 108/108 timed jobs. With polling, single-thread `node_modules` improved by 10.9% and 9.4% and minutes-only by 7.1% and 8.9%. Unranked `.iso` slowed by 4.0% and 3.5%. Across the paired runs, unranked `a` rose from 11.9 to 12.6 ms on one thread. With polling off, ranked `a` slowed by 5.2% and 5.0% on one thread. Ranked `qx` slowed by 4.9% and 3.0% on one thread and 6.6% and 8.1% on eight. Eight-thread ranked `a` also rose 4.1% across both unchecked runs.
- **Stage 4 comparison.** Checked ranked `.iso` on eight threads was slower in 11 of 13 pairs (+10.3% then +4.0%). Checked ranked `a` on one thread rose 2.4% then 3.2%. The eight-thread `a` shift did not repeat (+11.0% then +0.5%).
- **Review.** Separating classification from hit recording reduced the initial ranking slowdown. A further experiment with contiguous stacks and custom growth improved some cases while introducing a new slowdown. It was excluded. The independent reviewer found no outstanding correctness, memory, interface or readability concerns. The maintainer approved manifest `b53affa0` with the measured performance changes.

The local report and file hashes are in `build-filelist-stage5-b53affa0/report.md` and `build-filelist-stage5-b53affa0/candidate.sha256`. These artifacts are outside Git.

## Stage 6 · Ordering rows and directory names

The sorter gathers keys, packs numeric keys when their varying span fits beside the global row, orders blocks and merges them into a separate row vector. Folder ordering uses directory ranks and folded names. Directory sorting needs only the stores and directory records, so it can run before ranks exist. The runner still owns the final ticket check and swap. No public API or UI changed.

- **Behavior.** Three new cases passed 262,284 assertions against the original. They cover reversed equal keys, high IDs, known zero permissions, unknown metadata and the 64-to-65-bit packing boundary. The Size-to-Folder trace put row 6 ahead of row 7 across the 16,384-row merge boundary despite equal folded names and reversed input. Both builds matched the original ranks, row vectors, tiers and strips in a separate probe with 72 re-sorts. The reviewer independently checked 212,992 prefix splits.
- **Memory and cancellation.** Single-thread large allocations for 131,073 rows peaked at 2,097,168 bytes for packed keys and 4,194,336 for records, matching the original. The probe excludes input and smaller allocations such as each radix worker's 512 KiB scratch. Cancelling during output allocation preserved the caller's permutation. Both builds cancelled all 108 timed jobs.
- **Verification.** Both clean builds and the working tree passed Release CTest 12/12. Each clean build passed 34 focused tests and five Qt date cases, ASan and UBSan 10/10 plus 34 focused, and targeted TSan 2/2 plus 12 cancellation cases. Formatting passed. Clang-tidy was clean. Numeric keys now reject unsupported instantiations at compile time. Two local cppcheck suppressions document template calls the analyzer missed. The remaining 22 findings match the baseline.
- **Performance.** All 324 primary benchmark launches agreed on counts and 73.7 MB of index memory. With polling, index construction improved 14.0–14.1%, shuffled Name at eight threads improved 15.5–16.5% and Folder after Size improved 5.2–8.2% across thread counts. Sparse Folder showed no credible slowdown. The unchecked single-thread Name ascending case flagged in Stage 4 now improved 7.1–8.7%.
- **Tradeoff.** With polling on, single-thread ascending Name slowed 4.4–5.7%, Size 4.0–5.7%, Links 3.9–7.7%, Owner 4.0–6.9% and descending Permissions 4.1–4.3%. Size and Links also slowed without polling. Against Stage 5, checked single-thread Size rose 3.5–4.2% and Links 4.9–6.9%. Across 96 direct launches no ranked filter slowdown was significant against Stage 5 with polling on or off. Name strip selection improved 14.7% for a and 28% for .iso in that comparison.
- **Review.** The independent reviewer found no outstanding correctness or memory issue. A separate bounded merge loop retained the Size and Links slowdowns and was excluded. The maintainer approved manifest `1e7ccbb1` with the measured single-thread tradeoff.

The local report and file hashes are in `build-filelist-stage6-1e7ccbb1/report.md` and `build-filelist-stage6-1e7ccbb1/candidate.sha256`. These artifacts are outside Git.

## Stage 7 · Best name matches and final integration

The strip takes the best five name hits from the saved ranking. Each worker keeps a sorted list of at most five winners and one insertion slot. Once full, it skips strictly worse tiers before reading entries or names. Equal tiers compete using the main column order, including folded tails and ascending row ties. After all workers join, the first list becomes the merge destination. Visibility remains a separate decision. No UI, public interface, build or benchmark changes were needed.

- **Behavior.** The five added cases passed 131,151 assertions against the original. Re-picking with no query changed the ProjectsTree strip from [8,2,9,0] by descending Size to [2,8,0,9] by ascending Folder. Three equal-tier winners across two partitions came out [65535,32767,65534]. A stale one-hit selection can return [9] before polling. A large selection that observes cancellation discards all winners.
- **Publication.** An offscreen Folder click changed [5,3,6,4,2] to [3,5,2,4,6] while keeping the same query, ranking and 249 bytes. The filter count stayed at three. A successful nonempty strip superseded before delivery could change neither the view nor the highlights. Both builds rejected late publications after close and reopened on a fresh generation.
- **Storage.** In an eight-worker fixture with five exact hits first in each partition, 262,144 hits needed 40 entry and 40 name reads. Total requested C++ allocation during selection fell from 3,164 to 1,540 bytes and stayed there at 1,048,576 hits. Cancellation at entry read 128 returned no partial winners.
- **Verification.** Both clean builds began with an empty File List directory and used only the 16 replacement files. Both and the working tree passed Release CTest 12/12 and formatting. Each clean build passed 28 focused tests, five Qt date cases, ASan and UBSan 10/10 plus 27 focused, and targeted TSan 2/2 plus 14 cancellation cases. Narrow clang-tidy was clean and cppcheck matched the 22 original findings.
- **Cumulative performance.** All 196 primary launches matched counts and 73.7 MB of index memory. Both builds cancelled all 108 timed jobs. With polling, index construction improved 12.7–13.7% and Name strip selection improved 16.1–17.4% for `a` and 26.1–26.2% for `.iso` against the original. Ranked filtering for `a` on one thread rose 2.9–3.3% and descending Owner on one thread rose 4.1–5.1%. Those timers exercise previously approved code.
- **Stage 6 comparison.** With 4,341,815 name hits for `a` and polling enabled, eight-worker Size strip selection rose from 16.4 to 17.8 ms in five pairs and from 15.6 to 17.7 ms in twelve more (+13.5%, z +2.54). The latter was slower in ten pairs. Direct Name results were inconclusive. A disposable experiment separating rejection from sorted insertion retained a 10.1% Size slowdown with polling and was excluded.
- **Review.** The implementer initialized the strip limit to clear a new cppcheck diagnostic. The reviewer spotted a portability issue with taking the address of a standard library member. The implementer replaced it with a direct call inside a predicate and the reviewer confirmed the fix. At the UI limit of five, one insertion shifts at most 80 bytes on this build. A caller requesting an unusually large strip can incur a longer shift between cancellation checks.

The independent reviewer found no remaining correctness or cancellation blocker. Manifest `393f9513` awaits explicit human acceptance of the Size cost or a request for revision. The local report, full timing tables and hashes are in `build-filelist-stage7-393f9513/report.md`, `build-filelist-stage7-393f9513/timings.md` and `build-filelist-stage7-393f9513/filelist.sha256`. These artifacts are outside Git.

## Handoff and updates

Wait for explicit approval of Stage 7 before starting [filename-only search](08-filename.md). Then supply the [standard packet](packet.md), all sixteen approved File List files, cumulative tests, UI callers, publication probe and verification evidence. Keep Git history and removed-code diffs out of both role exports.

After each review, update the table and append a short stage record covering decisions, findings and fixes, [verification results](verification.md), performance changes and any approved deviations. Record human approval separately from the reviewer's recommendation. Add the commit ID once available. Keep raw logs and private builds outside Git.
