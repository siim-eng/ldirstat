---
title: "Saved Scans"
type: engineering
feature: saved-scans
updated: "2026-12-29"
---

# Saved Scans

LDirStat can save a live scan and later analyze the recorded tree on another machine. A recorded path may now point to a different file, so LDirStat treats the loaded tree as read-only.

These requirements describe the implementation and tests on `scan-save-load` at `63e7417`. See the [UI flows](ui.md) for controls, progress and recovery.

## Requirements

### REQ-01

**Save the current tree.** Export the entries reachable from the live scan root, including updates from file removal and mount continuation in LDirStat. Warn before exporting a truncated scan or one with recorded problems. Preserve the known problems and leave missing entries out.

Write gzip-compressed ncdu JSON 1.2 with `ld_version` set to 1. Preserve names, sizes, recorded file times, modes, hard links and mount boundaries. Record scan and export times separately. Omit owners and groups. [`JsonWriter`](../../../src/core/savedscan/jsonwriter.cpp) uses `ld_name_hex` for names with invalid UTF-8.

### REQ-02

**Protect the destination.** [`writeScanFile`](../../../src/ui/scanfile.cpp) verifies mode `0600` on a temporary file before writing. Publish only after writing and syncing succeed. Require confirmation to replace an existing file. If another file appears at a previously unused name during the write, fail the save and leave that file intact.

A write failure or an accepted stop preserves the old file. Once [`MainWindow::saveScanTo`](../../../src/ui/mainwindow.cpp) enters the finishing phase, a stop can no longer cancel publication.

### REQ-03

**Read compatible exports.** [`loadScan`](../../../src/core/savedscan/savedscan.cpp) reads plain or gzip-compressed JSON from LDirStat, ncdu and gdu. [`JsonReader`](../../../src/core/savedscan/jsonreader.cpp) requires major version 1 of the JSON format and interprets LDirStat extensions only for `ld_version` 1. Leave ownership unknown even when an export supplies IDs.

[`TreeBuilder`](../../../src/core/savedscan/treebuilder.cpp) divides allocated size by the recorded link count. When the count is missing, it groups identifiable links by device and inode within the export and updates totals before sorting. Flag estimated totals when link counts are missing or a foreign export lacks directory sizes.

### REQ-04

**Replace results only on success.** Load into a separate [`LoadedScan`](../../../src/core/savedscan/savedscan.h). A successful [`MainWindow::replaceScan`](../../../src/ui/mainwindow.cpp) closes menus and windows for the old tree and displays the new root. A failed or stopped load leaves the current scan, selection and analysis windows intact. Discard partial results.

### REQ-05

**Keep saved scans read-only.** Allow navigation, graphs, file search, statistics, scan errors and copying path text. Block operations on live files, duplicate searches, mount continuation, rescanning and saving the loaded tree. Enforce this in action handlers as well as menus. [`ScanInfo::readOnly`](../../../src/ui/scaninfo.h) identifies a live scan as the only writable origin.

### REQ-06

**Keep operations tied to the right scan.** Allow only one main window operation at a time. Block opening a scan while a duplicate search runs. [`MainWindow::isCurrent`](../../../src/ui/mainwindow.cpp) checks the operation and document generations before applying a worker result. Ignore file dialog choices and menu actions that belong to an earlier scan.

## Acceptance criteria

### AC-01

**Round trip.** Save and reopen a live tree with hard links, continued mounts and a name containing invalid UTF-8. Compare names, types, permissions, allocated and apparent totals, and scan time. They match the original tree. Owners and groups are absent. See [REQ-01](#req-01) and [REQ-03](#req-03).

### AC-02

**Incomplete scan.** Cancel the warning and verify that no file is written. Repeat and continue. The reopened tree contains the recorded errors and no invented entries. See [REQ-01](#req-01).

### AC-03

**Save failure and cancellation.** Save over a known file. Force a write failure or stop during sync. Check that the original bytes are intact and the temporary file is gone. Repeat with a successful save and check mode `0600`. A stop after publication starts cannot undo the replacement. See [REQ-02](#req-02).

### AC-04

**Competing writer.** Choose an unused name and create a different file there before the save finishes. LDirStat reports the conflict and preserves the other file. See [REQ-02](#req-02).

### AC-05

**Foreign totals.** Load plain and compressed copies of the gdu fixture. Each of the two links to the same 4096-byte allocation contributes 2048 bytes. Both copies give the same total and flag the estimate. See [REQ-03](#req-03).

### AC-06

**Load recovery.** With a selection and Find Files window open, try a truncated file, an unsupported version and a cancelled load. Retain the selection and window each time. Report the two errors and cancel silently. A subsequent valid load closes the old window and shows the new tree. See [REQ-04](#req-04).

### AC-07

**Existing local paths.** Open a saved tree whose paths still exist. Copy Path returns text. Invoking live actions through menus, shortcuts or handlers leaves those files untouched. A new live scan restores live actions. See [REQ-05](#req-05).

### AC-08

**Overlapping requests.** Try opening a scan during a duplicate search and starting a second operation before load progress appears. Neither starts. Deliver a stale result after the scan changes and verify that the newer tree remains. See [REQ-06](#req-06).

### AC-09

**Extension compatibility.** Load the same valid export with `ld_version` set to 1, set to 2 and omitted. Only the first load uses `ld_scan` for the scan time and restores raw names from `ld_name_hex`. The others retain the standard JSON names. See [REQ-03](#req-03).

## Verification

The [writer tests](../../../tests/savedscan_tests.cpp) and [reader tests](../../../tests/savedscanload_tests.cpp) cover the format and round trips. The [offscreen UI tests](../../../tests/savedscanui_tests.cpp) exercise file replacement, cancellation, window state and read-only actions.

Run the two suites from the repository root with an up-to-date Release test build. For C++ changes, follow the full [project verification rules](../../../AGENTS.md#verification).

```sh
ctest --test-dir build --output-on-failure --no-tests=error -R '^(savedscan_tests|savedscanui_tests)$'
```

For changes that could affect performance, see the [Saved Scans benchmark](../../../bench/baselines/README.md#saved-scans) and its [reference measurements](../../../bench/baselines/savedscanbench.tsv).
