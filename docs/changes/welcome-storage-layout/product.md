---
title: "Understanding storage on the welcome screen"
type: product
feature: welcome-screen
updated: "2026-12-29"
---

# Understanding storage on the welcome screen

Someone unfamiliar with Linux storage may see `ext4` and `/dev/nvme0n1p2` on the welcome screen and still have no idea which drive holds their files. The product owner wants people to discover how their storage is organized before starting a scan.

## Current experience and evidence

The [welcome screen code](../../../src/ui/welcomewidget.cpp) and [App Help](../../HELP.md#welcome-screen) show how **Open a File System** works. Mounted entries show the filesystem type, label when present, device or dataset, mount point and available space when known. The list does not show how filesystems relate to physical drives.

The product owner identified this opportunity before release and believes clearer storage information could distinguish LDirStat from competing applications. The concern comes from their own experience. No user feedback or comparative research was reported.

## Goals

### GOAL-01

**Recognize the hardware.** Users can identify the physical drives in their computer.

### GOAL-02

**Connect filesystems to drives.** Users can explain which filesystems use each drive.

### GOAL-03

**Understand RAID storage.** Users can tell which filesystems belong to a RAID array without having to trace every member disk.

## Success

Someone who starts with no knowledge of the computer's storage can use the welcome screen alone to describe the layout in their own words. The product owner can compare that description with the computer's actual configuration.

## Scope and decisions

The product owner limited this change to understanding storage on the welcome screen. What users can scan and how they start a scan stay the same.

For RAID, the product owner prioritizes clarity over completeness. Showing the RAID level and its filesystems may be enough if listing every member disk would make the layout difficult to follow.

## Proposed direction

The product owner suggested using the information shown by `lsblk` as a reference. This example illustrates the relationships. The grouping, presentation and level of detail remain open.

```text
NVMe
└── Samsung SSD 980 PRO 1 TB
    ├── Filesystem
    └── Filesystem

SATA
└── Kingston SSD
    └── Filesystem

RAID 1
└── Filesystem
```

## Open questions

- Which hardware details help people unfamiliar with Linux explain their storage layout?
- How much detail about individual drives is useful in complex RAID configurations?
- How should the welcome screen explain storage arrangements beyond individual drives and RAID?
