---
title: "Welcome screen hardware enumeration"
type: engineering
feature: welcome-screen
updated: "2026-12-29"
---

# Welcome screen hardware enumeration

The welcome screen should help people identify their drives and understand which filesystems use them, even if they have no prior knowledge of Linux storage. The `welcome-storage-layout` change requires discovery to work with ordinary user privileges. What users can scan and how they start scans stay the same.

## Current behavior

At `f2d34a9`, [`MainWindow::refreshWelcomeScreen`](../../../src/ui/mainwindow.cpp) refreshes the filesystem list and passes it to [`WelcomeWidget::populate`](../../../src/ui/welcomewidget.cpp). The widget presents a flat list of filesystem buttons.

[`FileSystems::refresh`](../../../src/core/filesystem.cpp) combines `/proc/self/mountinfo` and `lsblk` output. `appendLsblkVolumes` discards devices without a recognized filesystem. [`VolumeInfo`](../../../src/core/filesystem.h) carries filesystem details and some device attributes, but lacks the model, transport and relationships between devices.

If `lsblk` returns even one recognized local volume, the refresh adds only ZFS datasets from the local mount table. Other mounted filesystems missing from that partial result can disappear from the welcome screen.

The [filesystem tests](../../../tests/filesystem_tests.cpp) cover mount information, network capacity queries, ZFS datasets and rotational device detection. The [UI tests](../../../tests/savedscanui_tests.cpp) cover failed and stale mount operations. This account is based on source and test inspection. Runtime behavior was not independently verified during the interview.

## Requirements

### REQ-01

**Discover storage without elevated privileges.** Opening or refreshing the welcome screen must work under an ordinary user account. Discovery must never invoke `sudo`, request elevation or authentication, mount or unlock a device, or otherwise modify storage. If access is limited, retain what the account can discover.

### REQ-02

**Include all detected physical drives.** Show drives even when they have no recognized filesystem. A drive with no available scan target is informational only. An unknown filesystem does not establish that a drive is empty. RAID members may be represented collectively as described in [REQ-05](#req-05).

### REQ-03

**Identify physical drives.** Collect and expose each required attribute when it is reliably available without elevation. Leave unavailable attributes unknown and keep the drive visible.

| Attribute | Example | Priority |
|---|---|---|
| Manufacturer and model | Samsung SSD 980 PRO | Required |
| Capacity | 1 TB | Required |
| Transport | NVMe, SATA, USB | Required |
| Media type | SSD, HDD | Required |
| Device path | `/dev/nvme0n1` | Required |
| Removable status | Removable | Required |
| Serial number | Device-specific identifier | Optional |
| Physical form factor | M.2, 2.5-inch | Optional |

Keep transport and form factor separate. An NVMe transport value alone does not establish the physical form factor.

### REQ-04

**Connect filesystems to physical storage.** Show relationships that discovery can establish reliably, including multiple filesystems on one drive and a filesystem spanning several drives. Preserve existing filesystem information and scan targets. Leave uncertain relationships unassigned.

### REQ-05

**Summarize RAID arrays.** Present each array as logical storage with its RAID level, array capacity, member count and associated filesystems when known. Individual member drive names are optional. A tooltip is one possible way to show them.

### REQ-06

**Explain encryption and LVM.** Indicate encryption and LVM alongside the filesystems that use them when those properties are detectable. Users should be able to understand the relationship without tracing every intermediate device.

### REQ-07

**Describe storage pools and multi-device filesystems.** For Btrfs, ZFS and multi-drive LVM, show pools, backing drives and their relationships wherever they can be reliably discovered without elevation. When membership is unclear, retain the available logical storage, pool and filesystem information.

### REQ-08

**Keep filesystems available when discovery is incomplete.** Preserve every otherwise recognized mounted filesystem and all reliable hardware information, even if only some devices can be matched. If hardware discovery fails entirely, fall back to the filesystem-only presentation. Missing hardware information must never interrupt startup with an error dialog.

### REQ-09

**Preserve scan and mount behavior.** Selecting a mounted filesystem still scans its mount point. Selecting an unmounted filesystem still requests a mount and starts scanning once the mount point is resolved. Hardware entries add no scan actions. The privilege constraint in [REQ-01](#req-01) applies to discovery. User-initiated mounting through [`MainWindow::mountAndScan`](../../../src/ui/mainwindow.cpp) retains its existing authorization behavior.

Keep network shares visible without querying their capacity during discovery. Preserve mounted ZFS datasets, existing snapshot exclusions and the existing choice of a representative mount point for a local device with several mounts.

## Acceptance criteria

### AC-01

**Ordinary user account.** Start LDirStat and return to the welcome screen through **Overview** with some device metadata inaccessible. Both discovery passes complete without elevation, authentication prompts, mounting, unlocking or other storage changes. See [REQ-01](#req-01).

### AC-02

**Two filesystems on one drive.** Open the welcome screen with one NVMe drive containing two recognized filesystems. Both filesystems appear under the same drive and retain their existing information and scan targets. See [REQ-04](#req-04).

### AC-03

**Drive without a recognized filesystem.** Add a second detectable drive whose contents cannot be identified and refresh the welcome screen. The drive appears without a scan action or a claim that it is empty. See [REQ-02](#req-02).

### AC-04

**Missing drive attributes.** When only the capacity and device path are available, the welcome screen still identifies the drive by those values. It supplies no guessed attributes. See [REQ-03](#req-03).

### AC-05

**RAID mirror.** Open the welcome screen with two 1 TB drives forming a known 1 TB RAID 1 array. One array identifies the RAID level, 1 TB array capacity, two members and its filesystem. Individual member names are optional. See [REQ-05](#req-05).

### AC-06

**Encrypted logical volume.** With an accessible filesystem on encrypted LVM storage and both properties detectable, the welcome screen identifies the filesystem as encrypted and using LVM without requiring the user to navigate intermediate devices. See [REQ-06](#req-06).

### AC-07

**Known multi-drive relationships.** For a multi-device Btrfs filesystem, ZFS pool or LVM volume with known backing drives, the welcome screen shows the known relationships without attributing the storage exclusively to one drive. See [REQ-04](#req-04) and [REQ-07](#req-07).

### AC-08

**Unknown pool membership.** Repeat with physical membership unavailable. Known logical storage, pools and filesystems remain visible with no guessed drive assignments. See [REQ-07](#req-07).

### AC-09

**Partial enumeration.** With two recognized local filesystems mounted, let hardware discovery identify only one. Both remain accessible, and the identified filesystem retains its known hardware details. See [REQ-08](#req-08).

### AC-10

**Hardware discovery failure.** Start LDirStat with hardware discovery unavailable and a readable mount table. The filesystem-only presentation remains usable without an authentication prompt or startup error dialog. See [REQ-01](#req-01) and [REQ-08](#req-08).

### AC-11

**Existing scan actions.** Select a mounted filesystem and verify its mount point is scanned. Select an unmounted filesystem and verify that a successful mount and refresh start a scan at the resolved mount point. A failed mount or unresolved mount point starts no scan. Physical drive entries offer no additional scan actions. See [REQ-09](#req-09).

### AC-12

**Network shares and ZFS datasets.** Refresh with a mounted network share, a mounted ZFS dataset and an automounted snapshot under `/.zfs/snapshot/`. The share remains listed without a capacity query, the dataset remains available and the automounted snapshot stays excluded. See [REQ-09](#req-09).

### AC-13

**Multiple mount points.** With the same local device mounted at `/data` and `/srv/data`, refresh the welcome screen. The device retains the shorter representative mount point, `/data`, without a duplicate scan target. See [REQ-09](#req-09).

### AC-14

**Complete drive information.** When all six required attributes are reliably available, enumeration exposes the correct manufacturer and model, capacity, transport, media type, device path and removable status. See [REQ-03](#req-03).

## Open questions

- Which discovery sources should take precedence when they disagree?
- How should the application represent physical and logical storage relationships internally?
- How should discovery handle differences in external tool availability and versions while meeting [REQ-08](#req-08)?
- Which layout, grouping, icons and optional details best communicate these relationships?
