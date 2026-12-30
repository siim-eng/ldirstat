---
title: "Saved Scans UI"
type: ui
feature: saved-scans
updated: "2026-12-30"
---

# Saved Scans UI

Users can save the results of a live scan, open a scan from another machine and explore it without acting on local files. These flows describe the Qt interface on `scan-save-load` at `63e7417` with the [updated welcome buttons](../welcome-screen/ui.md#flow-01). See [Saved Scans in App Help](../../HELP.md#saved-scans) for user instructions and the [engineering requirements](engineering.md) for file handling.

## Flows

### FLOW-01

**Save a live scan.** Choose **Actions → Save Scan…** or press **Ctrl+S**. The shortcut works even when the toolbar has too little space for the button.

1. If the scan is incomplete, a warning explains that missing entries will also be missing from the file. **Cancel** returns to the scan. **Save Anyway…** continues.
2. The chooser opens in the home directory with a name such as `ldirstat-photos-2026-12-23.json.gz`. A name ending in `.json` gains `.gz`. A name with neither suffix gains `.json.gz`.
3. If the completed name exists, **No** is the default and returns to the chooser. **Yes** confirms replacement.
4. On success the live scan stays open. **Save Failed** gives the reason. For a full disk it names the directory. Choose another destination and try again.

See [REQ-01](engineering.md#req-01), [REQ-02](engineering.md#req-02) and [progress and cancellation](#flow-03).

### FLOW-02

**Open a saved scan.** Choose **Saved Scan…** on the welcome screen or **Actions → Open Saved Scan…** in the analysis view. During a duplicate search, the disabled action explains the conflict in its tooltip. The chooser starts at home and lists `.json.gz` and `.json` files. **All files** allows other names. Cancelling leaves the current view alone.

Passing a regular file to `LDirStat` starts the same load directly. A directory starts a live scan. If the file exists but cannot be loaded at startup, dismiss **Open Failed** to return to the welcome screen.

On success the old analysis windows close and the new tree opens at its root. On failure **Open Failed** identifies the file and reason, such as an incomplete copy or an unsupported format. The existing selection and windows remain available. See [REQ-04](engineering.md#req-04).

### FLOW-03

**Follow or stop a save or load.** The operation starts immediately. The application shows a modal progress dialog after 300 ms if the job is still running.

| State | What the dialog shows |
|---|---|
| Saving | **Saving scan…** with entry count and bytes written |
| Opening | **Reading file…** with bytes read, file size and entry count |
| Rebuilding the tree | **Resolving hard links…** and **Updating totals…** when needed, then **Sorting…** with directory counts |
| Stop accepted | **Stopping…** with **Stop** disabled until the job ends. No error dialog appears. |
| Save can no longer stop | **Finishing…** with **Stop** disabled. Wait for the result. |

While **Stop** is enabled, click it or press **Esc** to request cancellation. Stopping a load keeps the old results. Stopping a save preserves the old file. See [REQ-02](engineering.md#req-02), [REQ-04](engineering.md#req-04) and [REQ-06](engineering.md#req-06).

### FLOW-04

**Explore a read-only scan.** The title names the file. The directory list and graph keep their usual positions. A wrapping text banner replaces the free-space bar below the graph.

```text
photos.json.gz (saved scan) — LDirStat
/photos              [Overview] [Actions] [Flame Graph] [?]
Directory list
Scan errors (when present)
Graph
Saved scan from 23 December 2026, 14:05 · Read-only
```

The banner uses the scan time, falls back to the export time and otherwise says **Saved scan, date unknown**. It adds **Modified after scan** when recorded. Hover for the file path, exporting program, export time when known and any warning about estimated totals.

- Browse the tree, switch graphs, inspect errors, search with **Find Files…** or view category statistics and the modified time histogram. **Copy Path** (**Ctrl+Alt+C**) copies text.
- **Save Scan…** and **Rescan** are hidden. Commands that open, copy or remove files, start a terminal, continue a mount scan or find duplicates are unavailable.
- **Find Files** marks its title with **(saved scan)**. Its visible and accessible columns omit owner and group. Permissions remain available when recorded.
- **Overview** returns to the welcome screen. **Back** restores the saved view. Starting a new live scan restores live actions once it completes. Opening a file leaves **Recents** unchanged.

See [REQ-03](engineering.md#req-03) and [REQ-05](engineering.md#req-05).

## Implementation and checks

[`MainWindowBuilder`](../../../src/ui/mainwindowbuilder.cpp) sets up the toolbar and analysis layout. [`MainWindow`](../../../src/ui/mainwindow.cpp) controls dialogs and action availability. [`JobProgressDialog`](../../../src/ui/jobprogressdialog.cpp) handles progress and cancellation. [`savedScanSummary` and `savedScanDetails`](../../../src/ui/scanfile.cpp) supply the banner and tooltip.

The [offscreen UI tests](../../../tests/savedscanui_tests.cpp) check the flows, including the accessible columns. To check the distinction between a path and a file manually, open a saved scan whose files still exist locally. Verify that **Copy Path** yields text and **Copy** stays disabled.
