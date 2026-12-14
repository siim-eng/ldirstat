# Stage 4 · Parallel execution and bounded row writes

## Contract for both roles

Replace only `fileparallel.h` in core. Use the approved job, index and term types, unchanged `cancelticket.h`, tests and the declaration sheet for internal templates. The private build recompiles both awaiting consumers `filefilter.cpp` and `filesort.cpp` with this header. This isolates worker behavior from changes to either algorithm. The strip currently has its own sizing rule.

- In `ldirstat::detail`, preserve `workerCount(requested, work)`. Clamp requests to at least one and cap at one plus the number of complete 32,768-unit groups. `runWorkers` runs worker zero on the caller and joins extra workers before returning or propagating the first captured worker exception.
- `runTasks` supports a state factory and a task receiving task number and mutable worker state, plus a form that passes the worker ID as state. Limit active workers to available tasks, allow zero tasks, create reusable state on the owning thread, claim tasks dynamically and uniquely. On success every task ran once. A task returning false or an observed cancellation makes the operation fail. Do not rely on completion order or on stopping all in-flight work immediately.
- Preserve the polled half-open slice operation `forEachPolledSlice`, contiguous ID emission `appendRowRange`, vector append `appendRows` for row IDs and tier bytes, and `allocateRows` for an empty row vector. These report completion, with partial outputs private to a failed job. Preserve the enabled/disabled call forms. Ordinary entry work charges the 64-unit poll budget. Cheap sequential fill/copy can use 1,024-item slices and output initialization up to 262,144 rows per check.

## Implementer brief

Keep worker launch, exception capture and join together. Separate task claiming and failure propagation from buffer operations. Keep state worker-local and synchronization limited to shared job bookkeeping. Avoid new queues, persistent pools, thread-local caches or type-erased calls in inner loops. Reserve sufficient space before filling, charge before a bounded slice, and keep disabled polling cheap. Do not depend on periodic polls for stale tiny jobs. The runner owns their final result check.

Run `filter: multi-worker*`, `sort: multi-block*` and `cancellation*` from `tests/filelist_tests.cpp`. They exercise consumers and thread counts. Add focused `cancellation: workers*` cases for gaps in direct coverage. Include zero tasks, one worker, requests below one, the 32,767/32,768 transition, uneven workloads, local state reuse, false results, a worker exception with joined peers and a stale task ticket. Use synchronized counters without assertions inside worker threads. Check range appends at a nonzero offset, both element widths, and sizes around slice boundaries. Test both enabled and disabled paths.

**Submit** the header and tests, task coverage and join evidence, slice boundary results and the gate results below.

## Reviewer brief

Trace one worker processing two chunks while another stops. Follow task ownership, the lifetime of scratch, cancellation and join through failure return. Explain why a throwing worker cannot escape a thread entry function or leave peers using destroyed data. Confirm worker zero, no per-task thread creation, no whole-output zero fill before the first poll and no data-order assumptions.

Run **Release and analysis** with narrow tidy on `src/core/filelist/filefilter.cpp` and `src/core/filelist/filesort.cpp`, **Memory** with `cases='cancellation*,filter: multi-worker*,sort: multi-block*'`, **Threads**, **Filter**, **Sort**, **Index** and **Latency** (polling). The directory name sort uses shared sorting tasks.

**Human decision evidence** includes independent failure and exception traces, exactly-once counts on success, thread and buffer checks, static findings from both consumers and timing/latency tables. Return unexplained work after join, a race or any unbounded new bulk copy.
