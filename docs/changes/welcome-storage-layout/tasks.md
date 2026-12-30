---
title: "Welcome screen storage layout"
type: tasks
feature: welcome-screen
updated: "2026-12-30"
---

# Welcome screen storage layout

These draft tasks cover the [product goals](product.md), [engineering requirements](../../features/welcome-screen/engineering.md) and [UI design](../../features/welcome-screen/ui.md). Users should be able to identify their drives, see where space is running low and scan the right filesystem without knowing Linux device names.

## Delivery order

The first five tasks can start independently. Start with [TASK-01](#task-01) to demonstrate the complete path from a real drive to a scan. The stages below are a suggested order. Each task lists its direct prerequisites.

| Stage | Tasks | Observable outcome |
|---|---|---|
| 1 | [TASK-01](#task-01), [TASK-02](#task-02), [TASK-03](#task-03), [TASK-04](#task-04), [TASK-05](#task-05) | Basic drive grouping, reliable fallback, capacity bars, compact quick actions and a Recents menu |
| 2 | [TASK-06](#task-06), [TASK-07](#task-07) | Hardware details and a responsive layout for laptops and desktops |
| 3 | [TASK-08](#task-08), [TASK-09](#task-09) | Encryption, LVM and RAID visibility |
| 4 | [TASK-10](#task-10), [TASK-11](#task-11), [TASK-12](#task-12) | Multi-device Btrfs, ZFS pools and multi-drive LVM |

## Shared constraints

- Discovery runs under an ordinary account. It must never request authentication, elevate privileges, mount, unlock or modify storage. User-initiated mounting retains its existing authorization behavior. See [REQ-01](../../features/welcome-screen/engineering.md#req-01) and [REQ-09](../../features/welcome-screen/engineering.md#req-09).
- Keep existing scan targets accessible. Show relationships only when reliable. A hardware heading never starts a scan.
- Keep Qt out of the core. Follow the [project verification rules](../../../AGENTS.md#verification) and include failure handling and accessibility checks with each affected behavior.
- The verification steps below describe proposed checks. They do not report test results.

## Tasks

### TASK-01

**Show filesystems under their physical drive.** Establish the path from ordinary disk and partition discovery through the welcome screen to an existing scan action. Leave detailed hardware inspection, encryption, RAID and pools to later tasks.

- **Dependencies.** None.
- **Acceptance criteria.** On a machine with one NVMe drive and two recognized filesystems, startup and **Overview** show both under one drive with its model and capacity when known. Selecting either filesystem scans its own mount point. Neither discovery nor the heading initiates a mount or scan.
- **Verification.** Demonstrate both selections as an ordinary user on a real single-drive system. Compare the displayed relationships and scan roots with the known layout. Cover disk and partition relationships with synthetic cases as well.

See [GOAL-01](product.md#goal-01), [GOAL-02](product.md#goal-02), [REQ-01](../../features/welcome-screen/engineering.md#req-01), [REQ-04](../../features/welcome-screen/engineering.md#req-04), [REQ-09](../../features/welcome-screen/engineering.md#req-09), [AC-01](../../features/welcome-screen/engineering.md#ac-01), [AC-02](../../features/welcome-screen/engineering.md#ac-02), [AC-11](../../features/welcome-screen/engineering.md#ac-11) and [FLOW-01](../../features/welcome-screen/ui.md#flow-01).

### TASK-02

**Preserve filesystems during incomplete discovery.** Fix the case where [`FileSystems::refresh`](../../../src/core/filesystem.cpp) omits recognized mounted filesystems when `lsblk` reports only some local volumes. This can be verified with the existing filesystem list.

- **Dependencies.** None.
- **Acceptance criteria.** With two recognized local filesystems mounted and only one reported by hardware discovery, retain both targets and all reliable details. With discovery unavailable, show the filesystem list without a startup error or authentication prompt. Preserve network shares without querying their capacity, mounted ZFS datasets, snapshot exclusions and the representative mount point for repeated local mounts.
- **Verification.** Extend [`filesystem_tests`](../../../tests/filesystem_tests.cpp) with partial, unavailable, malformed and repeated results. Verify that a device mounted at `/data` and `/srv/data` appears once at `/data`. Repeat with a network share, a ZFS dataset and an automounted snapshot.

See [REQ-01](../../features/welcome-screen/engineering.md#req-01), [REQ-08](../../features/welcome-screen/engineering.md#req-08), [REQ-09](../../features/welcome-screen/engineering.md#req-09), [AC-09](../../features/welcome-screen/engineering.md#ac-09), [AC-10](../../features/welcome-screen/engineering.md#ac-10), [AC-12](../../features/welcome-screen/engineering.md#ac-12), [AC-13](../../features/welcome-screen/engineering.md#ac-13) and [FLOW-01](../../features/welcome-screen/ui.md#flow-01).

### TASK-03

**Show filesystem capacity bars.** Make storage pressure visible in both spacious and compact filesystem entries. Use the Qt theme accent at every capacity level. Keep the existing [available-space calculation](../../../src/ui/capacityformat.h).

- **Dependencies.** None. The current volume information supplies the necessary values.
- **Acceptance criteria.** For a mounted local filesystem with meaningful measurements, fill the fraction `(total − available) / total`, including reserved space. Display the available amount, total and percentage in text. Keep the whole entry one action and one tab stop. Omit the bar for ZFS datasets, network shares, unmounted filesystems and unknown totals. Missing values must never appear as zero measurements.
- **Verification.** Compare empty, nearly full, full, reserved-space and unknown-capacity cases. With 10 GB available out of 100 GB, verify a 90% fill and a 10% available label. Check both themes and resize the entry. Confirm that ZFS shows the available amount alone and network shares show **Mounted**.

See [Capacity bars](../../features/welcome-screen/ui.md#capacity-bars), [REQ-09](../../features/welcome-screen/engineering.md#req-09), [AC-12](../../features/welcome-screen/engineering.md#ac-12) and [FLOW-01](../../features/welcome-screen/ui.md#flow-01).

### TASK-04

**Simplify the top row.** Use narrower buttons for **Root**, **Home**, **Other Directory...**, **Saved Scan…** and **Recents**, in that order. Put all recent directories in the **Recents** drop-down.

- **Dependencies.** None.
- **Acceptance criteria.** Give **Root**, **Home**, **Saved Scan…** and **Recents** the same width at every window size. Size **Other Directory...** to its contents. Keep the same five controls at every history size. Remove the separate history row, its spacing, the **More** button and all logic for fitting entries and moving focus between buttons and a menu. Disable **Recents** when empty. Otherwise list up to eight paths, newest first. Preserve scan targets, history rules, removal, clearing and the missing-directory prompt.
- **Verification.** Compare zero, one and eight entries at wide and narrow widths. History must leave the page layout unchanged. Exercise all five actions, including keyboard access, duplicate folder names, long paths and missing directories. Check that removal affects only history and that Escape keeps a missing entry. Retain [`recentdirectories_tests`](../../../tests/recentdirectories_tests.cpp) and replace row-specific tests with menu checks.

See [FLOW-01](../../features/welcome-screen/ui.md#flow-01) and [FLOW-04](../../features/welcome-screen/ui.md#flow-04).

### TASK-05

**Preserve scan and mount interactions.** Make the result of selecting each filesystem clear and restore focus after cancellation or failure. Keep the current scan targets and mounting mechanism.

- **Dependencies.** None. Existing filesystem entries already initiate both actions.
- **Acceptance criteria.** A mounted entry scans its displayed path directly. An unmounted entry shows **Not mounted**, **Mount and Scan** and any known read-only state. Announce mounting progress and disable competing actions. A successful mount and refresh start one scan at the resolved path. Failed, stale or unresolved results start no scan. After **Mount Failed**, restore focus to the refreshed entry or **Home** if it disappeared.
- **Verification.** Extend the mount simulations in [`savedscanui_tests`](../../../tests/savedscanui_tests.cpp) to cover success, failure, stale results, cancellation and disappearing devices. Check **Overview**, **Back**, quick actions and [opening saved scans](../../features/saved-scans/ui.md#flow-02). Verify that stopped and failed live scans leave history unchanged and that dismissal returns focus to the initiating entry when available.

See [REQ-01](../../features/welcome-screen/engineering.md#req-01), [REQ-09](../../features/welcome-screen/engineering.md#req-09), [AC-11](../../features/welcome-screen/engineering.md#ac-11), [FLOW-01](../../features/welcome-screen/ui.md#flow-01) and [FLOW-03](../../features/welcome-screen/ui.md#flow-03).

### TASK-06

**Identify all drives and expose hardware details.** Include additional physical drives, incomplete metadata and drives without a recognized filesystem. Serial numbers and physical form factors remain optional.

- **Dependencies.** [TASK-01](#task-01) supplies drive grouping and physical relationships.
- **Acceptance criteria.** Expose manufacturer and model, capacity, transport, media type, device path and removable status when reliably known. Distinguish identical models by device path. Let users inspect device-to-mount-point relationships without scanning. A drive with unknown contents stays visible without a scan action or a claim that it is empty. Preserve known details when attributes are missing.
- **Verification.** Exercise mixed NVMe, SATA and USB drives, identical models, a drive with only path and capacity, and a drive without a recognized filesystem. Open and dismiss details by keyboard and check focus and scroll position. Check **Other File Systems**, **Network Locations** and **No file systems found** with representative inputs.

See [GOAL-01](product.md#goal-01), [REQ-02](../../features/welcome-screen/engineering.md#req-02), [REQ-03](../../features/welcome-screen/engineering.md#req-03), [AC-03](../../features/welcome-screen/engineering.md#ac-03), [AC-04](../../features/welcome-screen/engineering.md#ac-04), [AC-14](../../features/welcome-screen/engineering.md#ac-14), [FLOW-02](../../features/welcome-screen/ui.md#flow-02) and [Storage states](../../features/welcome-screen/ui.md#storage-states).

### TASK-07

**Make the welcome screen responsive.** Use available width for storage while keeping every filesystem directly accessible. Keep the title and quick actions near the top left and remove the introductory sentence.

- **Dependencies.** [TASK-01](#task-01) supplies the groups and [TASK-04](#task-04) supplies the compact quick actions, including **Recents**, needed to verify the whole page. Layout exploration can start earlier.
- **Acceptance criteria.** Give a single drive the full row. Place groups side by side when space permits, stacking them and wrapping actions as space narrows. Keep one vertical scroll area without horizontal scrolling or expansion steps. Preserve visible focus, reading order, access to full paths and keyboard activation through reflow.
- **Verification.** Compare the [wireframes](../../features/welcome-screen/ui.md#wireframes) with one and six groups, eight recent directories, long translations and paths, and 200% text scaling. Navigate every action by keyboard. Verify readable text, accessible names and focus in light and dark themes.
- **Release integration.** Repeat with capacity bars from [TASK-03](#task-03) and hardware details from [TASK-06](#task-06). These checks do not block starting the layout work.

See [FLOW-01](../../features/welcome-screen/ui.md#flow-01), [FLOW-04](../../features/welcome-screen/ui.md#flow-04) and [Layout and accessibility](../../features/welcome-screen/ui.md#layout-and-accessibility).

### TASK-08

**Identify encryption and LVM.** Show detectable properties next to each accessible filesystem without requiring navigation through intermediate devices. Multi-drive LVM membership belongs to [TASK-12](#task-12).

- **Dependencies.** [TASK-01](#task-01) connects the filesystem to its physical storage.
- **Acceptance criteria.** Show **Encrypted**, **LVM** or both when supported by the available evidence. Leave unknown properties unspecified. Discovery never unlocks storage or requests credentials.
- **Verification.** Compare plain, encrypted, LVM and encrypted LVM examples. Repeat with incomplete relationships and verify that the accessible filesystem remains selectable without guessed properties.

See [REQ-01](../../features/welcome-screen/engineering.md#req-01), [REQ-06](../../features/welcome-screen/engineering.md#req-06), [AC-06](../../features/welcome-screen/engineering.md#ac-06) and [FLOW-01](../../features/welcome-screen/ui.md#flow-01).

### TASK-09

**Present RAID arrays as logical storage.** Keep the array summary compact. Member names in the details are optional.

- **Dependencies.** [TASK-01](#task-01) supplies storage grouping.
- **Acceptance criteria.** Show the RAID level, array capacity, member count and associated filesystems when known. Two 1 TB drives in a known 1 TB RAID 1 mirror appear as one 1 TB array with two members. Each filesystem appears once. Missing member details leave the array and its filesystems visible.
- **Verification.** Compare the mirror with another RAID level and an incomplete membership example. Check the displayed capacity against the array capacity and activate the filesystem to verify the scan target.

See [GOAL-03](product.md#goal-03), [REQ-05](../../features/welcome-screen/engineering.md#req-05), [AC-05](../../features/welcome-screen/engineering.md#ac-05) and [FLOW-02](../../features/welcome-screen/ui.md#flow-02).

### TASK-10

**Represent multi-device Btrfs filesystems.** Preserve the existing meaning of available space and the logical filesystem as the scan target.

- **Dependencies.** [TASK-01](#task-01) supplies filesystem grouping and [TASK-06](#task-06) identifies multiple backing drives.
- **Acceptance criteria.** Show one filesystem with its reliably identified drives. Incomplete membership leaves the logical filesystem available without assigning exclusive ownership to one drive.
- **Verification.** Compare single-device, multi-device and partially discoverable Btrfs examples. Check the listed drives, available space and absence of duplicate scan targets.

See [REQ-04](../../features/welcome-screen/engineering.md#req-04), [REQ-07](../../features/welcome-screen/engineering.md#req-07), [AC-07](../../features/welcome-screen/engineering.md#ac-07), [AC-08](../../features/welcome-screen/engineering.md#ac-08) and [FLOW-02](../../features/welcome-screen/ui.md#flow-02).

### TASK-11

**Represent ZFS pools and datasets.** Group known datasets by pool and show reliably discovered backing drives.

- **Dependencies.** [TASK-01](#task-01) supplies filesystem grouping and [TASK-06](#task-06) identifies multiple backing drives.
- **Acceptance criteria.** Each eligible mounted dataset remains independently actionable, including when pool membership is unknown. Keep existing snapshot exclusions and show available space as an amount alone, without a percentage or capacity bar.
- **Verification.** Exercise multiple datasets, repeated mounts, automatically mounted snapshots and unavailable pool membership. Confirm that each eligible dataset scans its representative mount point exactly once.

See [REQ-07](../../features/welcome-screen/engineering.md#req-07), [REQ-09](../../features/welcome-screen/engineering.md#req-09), [AC-07](../../features/welcome-screen/engineering.md#ac-07), [AC-08](../../features/welcome-screen/engineering.md#ac-08), [AC-12](../../features/welcome-screen/engineering.md#ac-12) and [FLOW-02](../../features/welcome-screen/ui.md#flow-02).

### TASK-12

**Represent LVM storage spanning multiple drives.** Show reliable relationships between logical storage and its backing drives while preserving the encryption and LVM indicators.

- **Dependencies.** [TASK-06](#task-06) identifies multiple drives and [TASK-08](#task-08) identifies LVM and encryption.
- **Acceptance criteria.** A logical volume spanning drives appears once with known relationships. Never attribute shared storage exclusively to one drive. Keep the logical filesystem accessible when membership is unknown.
- **Verification.** Compare single-drive and multi-drive volume groups, encrypted logical volumes and incomplete membership. Verify the indicators, backing drives and scan target in each case.

See [REQ-04](../../features/welcome-screen/engineering.md#req-04), [REQ-07](../../features/welcome-screen/engineering.md#req-07), [AC-07](../../features/welcome-screen/engineering.md#ac-07), [AC-08](../../features/welcome-screen/engineering.md#ac-08) and [FLOW-02](../../features/welcome-screen/ui.md#flow-02).

## Integration checks

Before release, combine the discovery and UI cases. Check that partial discovery retains matched hardware details and unmatched scan targets, including after a mount refresh. With six groups and eight recent directories, verify that bars, details, the **Recents** menu and scan actions remain reachable at 200% text scaling without horizontal scrolling.

For the [usability check](../../features/welcome-screen/ui.md#components-and-validation), ask someone unfamiliar with the machine to explain where their home directory is stored, identify the filesystem with the least available space and investigate what is taking up space there. Observe whether they interpret the bars correctly, identify the drive and start the intended scan without help.

## Open questions

| Affected tasks | Decision still open |
|---|---|
| [TASK-01](#task-01), [TASK-02](#task-02), [TASK-06](#task-06), [TASK-08](#task-08) through [TASK-12](#task-12) | Which unprivileged discovery sources and tool versions are available, and which evidence takes precedence when sources disagree? |
| [TASK-01](#task-01), [TASK-06](#task-06), [TASK-09](#task-09) through [TASK-12](#task-12) | How should shared physical and logical relationships be represented internally? |
| [TASK-07](#task-07) | Does the welcome screen need interactive loading feedback during discovery? The current refresh is synchronous. |
| [TASK-09](#task-09) | Should details include optional member drive names when available? |
