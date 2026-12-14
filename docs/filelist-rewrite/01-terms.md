# Stage 1 · Query and match rules

## Contract for both roles

Replace `filequery.h/.cpp` and `filematch.h/.cpp`, including all inline behavior. Inputs are the declaration sheet, `filecategorizer.h`, the window, filter controls, delegate, tests and benchmark. No earlier replacement is needed. The private build recompiles the existing filter, runner, sort, strip, index and UI against these headers. Keep the callable name classifier available to the hot filter. The delegate still calls `classifyFileRow`.

- `parseFileQuery(string_view)` returns an owning `ParsedQuery`. Preserve the `FileQuery` aggregate of terms, one `TypeFilter` (none, category or file type) and optional inclusive `ModifiedTimeRange` in epoch minutes. Preserve factories, equality, defaults, `hasText`, `hasEntryFilter`, `empty` and `needsNames`. Metadata alone needs no names. The window attaches metadata after parsing.
- `foldAscii` folds A–Z only. Split on space, tab, LF, VT, FF and CR. Quotes, minus and field-like text are literal. Keep first occurrences in order with original UTF-8 byte offsets [begin,end). Compare duplicates against retained folded terms. Keep at most eight. Issue one Error spanning the first through last dropped non-retained token, with message “At most 8 search words are supported.” Only errors make `ok()` false. The window still applies retained terms.
- `NameTerm` borrows a nonempty folded term. `nameHit(term, foldedPath, nameStart)` returns None, Contains or Exact and a full-path byte span. A plain term is exact for the whole name or immediately after the sole extra leading dot. A leading-dot term without a slash is exact when a matching occurrence has only zero or more dot-plus-digits suffixes left. Prefer the first qualifying exact occurrence, else the first substring. Slash terms align their last slash with the separator immediately before the name. An occurrence reaching the end is exact. A trailing slash can hit only the folder.
- `classifyFileRow(query, relFolder, name, hits)` folds the relative path once for display. Fill at most the smallest of output capacity, term count and eight. Also record the first occurrence in the folder including its final separator, even for a name hit. A folder-only hit has kind Folder. A missing term has kind None. Keep crossing spans intact. The delegate clips them to cells and converts to UTF-16.
- `tierOf` uses name, exact and all-term masks. In order of merit, NameIs means all exact, NameContains means all reach the name with some partial, SomeInName means a nonempty proper subset reaches it, ViaFolders means none. Zero classified terms yield ViaFolders. Classification describes classified terms. The filter decides whether every term matched.

## Implementer brief

Let the parser own token boundaries, folding, deduplication and diagnostics. Keep the three name rules together with their span decisions. Share those rules between display and ranking. Keep per-candidate classification allocation-free in the filter. Do not retain borrowed views beyond their owner. Separate visible-folder span collection from the hot name decision.

Exercise `query parser*`, `filter: text*` and `ranking*` in `tests/filelist_tests.cpp`, including ProjectsTree and the brute-force check, and `tests/filelistfilters_tests.cpp` for range values. Preserve `bashrc` exact on `.bashrc`, `.so` partial on `ld.so.conf` and `docs/` folder-only. Add cases for the gaps below.

- `a b c d e f g h i A i B` retains eight with one error [16,21). `ÄPFEL` matches `Äpfel` and misses `äpfel`.
- `.so` in direct file `a.so.so.6` selects [4,7). In `Ä/core/File`, `re/fi` is Contains with span [5,10) in bytes. Test one output slot for two terms, zero slots and an untouched extra slot.

**Submit** the four files and tests, retained words and exact byte spans, a trace from input to a clipped highlight, and the gate results below.

## Reviewer brief

Use the contract above, candidate, caller sources and evidence. Trace `re/fi` through folding and the last separator in `Ä/core/File`. Check the folder and name fragments survive clipping and that UTF-8 offsets never become character indices in core. Inspect a repeated dot term for exact-hit preference and ensure the runner and delegate agree. Check the cap diagnostic against the actual window behavior.

Run **Release and analysis** with wide tidy, **Memory** with `cases='query parser*,filter: text*,ranking*'`, **Filter** and **Rank** with checks on. No ticket or worker edits. Check the parser directly since the timings exclude parsing.

**Human decision evidence** includes the trace, byte and diagnostic fixtures, brute-force tier parity, Qt range results, all command results and Filter/Rank deltas. Return any duplicated rule, extra per-file allocation or mismatched span.
