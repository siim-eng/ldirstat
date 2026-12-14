# Stage 6 · Ordering rows and directory names

## Contract for both roles

Replace `filesort.cpp` and `filesortkeys.h`. Use the approved index, query, runner, worker and filter code, `filesort.h`, stores, ticket and the sheet for shared key functions. The private build recompiles the outstanding strip against this header. Preserve its numeric key, folded prefix, folder key and folded tail operations, including direction parameters and tail offsets. Keep one definition of ordering policy.

`detail::sortRows` takes the request and a const vector of valid distinct global rows in any order. Fill a separate empty vector. `detail::sortDirsByName` takes the stores, directory span and ticket and writes non-root directory indices by ascending folded name then index, using one thread and no completed index. Both return false on observed cancellation. Only the approved runner can commit sorted rows. No filtering, ranking mutation or UI changes.

| Sort key | Ordering contract |
|---|---|
| None | Ascending preorder even on a descending re-sort |
| Size, Links | Full unsigned allocated size, hard link count respectively |
| Modified | Epoch minutes, zero last in either direction |
| Owner, Group | Numeric uid or gid, mode zero last in either direction |
| Permissions | Low 07777 bits, mode zero last even when known permission bits are zero |
| Name | Unsigned ASCII-folded name bytes, shorter equal prefix first ascending |
| Folder | Directory tree rank then folded file name, both reversed for descending |

**Ascending global row breaks every tie in either direction**, including unknowns. Stable sorting of arbitrary input does not establish this. Keep unknown sentinels outside valid mapped values, including max known minutes and legal high IDs.

## Implementer brief

Organize around a row sorter with a visible choice of numeric, name or folder preparation and a shared block ordering and merge phase. Keep comparison and key decisions adjacent. Use small records, explicit buffer ownership and named phases. Avoid a framework of policy types or a stack of nested callbacks.

1. Gather mapped keys in disjoint 16,384-row tasks with polled slices. Map direction once per key and leave the row tie untouched. For numeric keys find the span from lowest to highest differing bit against a common reference across **all** tasks. Handle identical keys and full-width sizes without invalid shifts.
2. When that span plus the bit width of the **index file count** fits in 64 bits, pack the varying span above the original row in place. Preserve gaps inside the span. Use stable least-significant-byte radix passes on 65,536-item blocks, skipping constant bytes per block with reusable worker scratch. Otherwise use 16-byte full-key/row/ref records and comparison sort in 16,384-item blocks. Release numeric scratch after conversion.
3. For names gather a zero-padded big-endian prefix of eight folded bytes. For folders combine rank with four folded bytes. Compare the remaining bytes from offset eight or four only on a key tie, respecting direction and length. Use the same name order for directory records. A task-local folder cursor reuses a direct interval, probes forward exponentially then binary searches gaps, and uses `dirOfFile` for the first or backward lookup. Empty directories may share a boundary.
4. Sort a single block directly. For many blocks, merge pairs of increasing run width. Each 16,384-item output task lies in one run pair. At each end binary search how many items from each run form that merged prefix (co-ranking). Their counts sum to the output offset in the pair. Neither selected prefix may end after the other run's next item. Handle an empty right run and a partial tail. Adjacent tasks read contiguous partitions and write disjoint output. Keep integer merging branch-efficient and avoid unnecessary tail reads for names.
5. Keep cancellation bounded at gather, task, allocation and merge boundaries. Avoid whole-array initialization ahead of polling. Alternate scratch buffers and free the spare before projecting the last merge directly to row IDs. Do not retain both full item buffers alongside another full sorted item copy.

Use `sort*`, `index*`, `strip*` and `cancellation*` in `tests/filelist_tests.cpp`. Compare exact vectors to the reference for every key and direction via query and re-sort, one and eight workers. Include the existing wide-size fallback, equal names, tail ties, sparse and Size-to-Folder cases. Rerun index rank and wide-build cancellation cases because the directory service changed.

Add focused boundary cases absent from random coverage. Start with equal-key rows [9,4,2] and expect [2,4,9] in either direction. Use sparse high row IDs with few hits, identical keys, varying spans exactly at and just beyond the packing limit, and tied groups spanning 16,384 and 65,536 boundaries with a one-row final run. Include a known mode with zero permission bits, unknowns, and full-width sizes. Verify cancellation leaves the caller's permutation intact.

**Submit** the pair and tests, exact order comparisons, a packing and merge boundary example, scratch peak accounting and the gate results below.

## Reviewer brief

Trace a Size-ordered subset through a descending Folder click, including a backward row jump and `dup` versus `DUP` in one folder. Follow rank, prefix, tail, ascending tie, merge partition and final swap. Check a sparse numeric case for lost high row bits. Verify the shared directory sorter never consults a rank under construction. Locate one owner of each key rule and justify any specialization.

Run **Release and analysis** with narrow tidy on `src/core/filelist/filesort.cpp` and `src/core/filelist/filestrip.cpp`, **Memory** with `cases='sort*,index*,strip*,cancellation*'`, **Threads**, **Sort**, **Extra keys**, **Index**, **Rank** and **Latency** (polling). Inspect Folder sparse and Size-ordered inputs separately.

**Human decision evidence** includes the trace, exact vectors and rank parity, packing limits, split and scratch evidence, cancellation preservation, all checks and timings. Return a reversed tie, unknown-first descending order, dropped tail run, unbounded extra copy or changed strip comparator.
