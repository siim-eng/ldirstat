# File List interface sheet

This is a contract reference for independent implementations. It contains no function definitions. Use the approved stage brief for behavior and the supplied C++ callers for examples. Preserve the header names under `src/core/filelist/`. Declare standard prerequisites directly. Unless specified, names belong to `ldirstat`.

Here u8, u32 and u64 mean fixed-width unsigned C++ types. Rows means `std::vector<uint32_t>`. View means `std::string_view`. Arguments written “borrow” are const references, “out” are mutable references. Spans and pointers are passed by value. Fields are listed in aggregate order. Unless specified use zero, false, null or empty defaults. All File List enumerations below are scoped u8 starting at zero in the listed order. Member queries are const.

## Text and matching

`filequery.h` uses the project's u16 FileCategory and FileType enums.

| Type | Required surface |
|---|---|
| TypeFilter | Kind kind (None, Category, FileType), FileCategory category, FileType fileType. Static constexpr factories none(), byCategory(FileCategory), byType(FileType). constexpr bool active(). Value equality. |
| ModifiedTimeRange | u32 minMinutes, maxMinutes. Value equality. |
| QueryTerm | Kind kind (Text), owning string text, u32 begin, end. |
| QueryDiagnostic | Severity severity (Error, Warning), u32 begin, end, owning string message. |
| FileQuery | Vector of QueryTerm terms, TypeFilter typeFilter, optional ModifiedTimeRange modifiedTime. Boolean hasText(), hasEntryFilter(), empty(), needsNames(). |
| ParsedQuery | FileQuery query, vector of QueryDiagnostic diagnostics. Boolean ok(). |

**Stage 8 only.** Append a `TextScope scope` field to FileQuery. The scoped u8 values are `RelativePath` (default) and `FileName`. Scope applies only to text. The parser and function signatures stay unchanged. With FileName, classify only name bytes and leave folder hits empty. Retain the byte coordinate system of the supplied folder and name.

Expose constexpr `foldAscii(char)` returning char, size_t constant `kMaxTextTerms` of 8, and `parseFileQuery(View)` returning ParsedQuery.

`filematch.h` includes the query interface. MatchTier values are NameIs, NameContains, SomeInName, ViaFolders. Size_t `kMatchTierCount` is 4.

| Type or operation | Required surface |
|---|---|
| ByteSpan | u32 begin, end. Boolean empty(). |
| TermHit | Kind kind (None, Folder, Contains, Exact), ByteSpan name, folder. Boolean inName(). |
| NameTerm | Default and explicit View constructors. View text, u32 lastSlash defaulting to static kNoSlash (maximum u32), bool dotTerm. Boolean trailingSlash(). |
| nameHit | Borrow NameTerm, View folded path, size_t name start → TermHit. Keep available for inlining. |
| tierOf | Three u32 masks in order of in-name, exact, all → MatchTier, constexpr. |
| classifyFileRow | Borrow FileQuery, View relative folder, View file name, mutable span of TermHit → MatchTier. |

## Index and directory ordering

`fileindex.h` exposes ListMode (Files, Directories), FileIndex and store/ticket types. FileIndex has static u32 kNoDir equal to maximum u32. Only build creates the index.

| FileIndex operation or nested record | Required surface |
|---|---|
| static build | Borrow DirEntryStore, borrow NameStore, EntryRef scanRoot, u64 generation, CancelTicket default disabled → unique_ptr of FileIndex. |
| DirRow | EntryRef ref, u32 parentDir default kNoDir, then u32 fileBegin, directFileEnd, fileEnd, dirEnd. 24 bytes. |
| RowRange | u32 begin, end. u32 size() and bool empty(). |
| Scalar queries | u64 generation(), u32 fileCount(), u32 dirCount(), size_t memoryBytes(). |
| Indexed access | dir(u32) → const DirRow reference. fileRef(u32), dirRef(u32) → EntryRef. fileRefs(), dirRows() → spans of const EntryRef and const DirRow respectively. |
| Mapping | fileBeginOf(u32), dirRank(u32), dirOfFile(u32) → u32. dirIndexOf(EntryRef) → optional u32. rowsUnder(u32, ListMode) → RowRange. |

The index implementation includes `filesort.h` for `detail::sortDirsByName`. Its argument order is borrowed DirEntryStore, borrowed NameStore, span of const FileIndex::DirRow, out Rows, CancelTicket. Returns bool.

## Jobs

`filequeryrunner.h` makes the index, query, match and ticket types available. SortKey values are None, Name, Size, Modified, Links, Owner, Group, Permissions, Folder.

| Type | Fields and queries |
|---|---|
| SortSpec | SortKey key default Size, bool descending default true. |
| QueryRequest | Pointers to const FileIndex index, const DirEntryStore entries, const NameStore names. Then u32 rootDir, ListMode mode default Files, pointer to const FileQuery query, SortSpec sort, int threadCount default 1, CancelTicket cancel, bool rankMatches. |
| MatchRanking | Rows nameHits, vector of u8 nameHitTiers, array of four u32 tierCount. Boolean empty(). |
| QueryResult | Rows rows, MatchRanking ranking, u64 generation, bool cancelled, invalid. |
| SortResult | bool cancelled. |

`runFileQuery` borrows QueryRequest and returns QueryResult. `sortFileRows` accepts mutable Rows then borrowed QueryRequest and returns SortResult. The following internal headers include the runner interface.

- `filefilter.h` exposes `detail::filterRows` taking borrowed QueryRequest, bool rank, out Rows, out MatchRanking and returning bool.
- `filesort.h` exposes the directory service above and `detail::sortRows` taking borrowed QueryRequest, borrowed Rows, out Rows and returning bool.

## Worker and buffer operations

`fileparallel.h` exposes these in `ldirstat::detail` and uses `cancelticket.h`. E denotes a compile-time bool for enabled checks. Pass callbacks by const reference. Deduce their types. Preserve both task forms.

| Operation | Arguments and result |
|---|---|
| workerCount | int requested, size_t work → u32. Size_t kMinWorkPerThread is 32,768. |
| runWorkers | u32 threads, callback taking u32 worker ID → void. |
| `runTasks<E>` | u32 threads, size_t task count, CancelTicket, optional factory taking u32 worker ID, task accepting size_t task index and state reference (worker ID without factory). Task and operation return bool. |
| `forEachPolledSlice<E, slice>` | u32 begin, end, mutable `CancelPoll<E>`, body accepting two u32 bounds → bool completion. Slice is u32 default kCancelCheckInterval. |
| `appendRowRange<E>` | out Rows, u32 begin, end, mutable `CancelPoll<E>` → bool. |
| `appendRows<E, T>` | Mutable vector of T, borrowed vector of T, mutable `CancelPoll<E>` → bool. Deduce T. |
| `allocateRows<E>` | out Rows, size_t count, CancelTicket → bool. |

## Keys and strip

`filesortkeys.h` and `filestrip.h` expose the runner types. The following keys are in `ldirstat`. D denotes a compile-time bool for descending order.

| Operation | Arguments and result |
|---|---|
| `numericKey<key, D>` | SortKey template value followed by direction. Borrow DirEntry → u64. |
| `idKey<D>` | Borrow DirEntry, u32 ID → u64. |
| foldedPrefixKey, foldedPrefix4 | View name → u64 and u32 respectively. |
| `folderKey<D>` | u32 rank, View name → u64. |
| compareFoldedTail | Two Views and size_t starting offset → int with negative, zero or positive sign. Size_t constants kNameTailFrom and kFolderTailFrom are 8 and 4. |
| selectStrip | Borrow MatchRanking, borrow QueryRequest, size_t k default kStripSize (5) → Rows. |
| stripVisible | Borrow MatchRanking, span of const u32 main rows, span of const u32 strip rows → bool. |
