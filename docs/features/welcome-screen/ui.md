---
title: "Welcome screen UI"
type: ui
feature: welcome-screen
updated: "2026-12-30"
---

# Welcome screen UI

Help people identify their drives, see which filesystems are running low on space and start a scan directly from the welcome screen. The `welcome-storage-layout` design preserves the [existing scan and mount actions](engineering.md#req-09).

The product owner chose compact quick actions with one **Recents** drop-down to leave more room for storage. Keep filesystem entries visible with capacity bars in both spacious and compact layouts. Use available width and allow vertical scrolling only. Design for a laptop with one drive and a few filesystems, and check the layout with six storage groups. These examples come from the product owner. No user research was reported.

## Flows

### FLOW-01

**Find storage and start a scan.** Open LDirStat or choose **Overview** from the analysis view. Under **Storage**, find the drive, array or pool and compare the available space on its filesystems. Each filesystem is one button. Selecting a mounted filesystem starts a scan at its displayed mount point. Selecting an unmounted filesystem follows [FLOW-03](#flow-03). Drive headings never start scans.

The top row starts with **Root** to scan `/` and **Home** to scan the user's home directory. **Other Directory...** opens **Select Directory**. **Saved Scan…** opens the saved scan chooser with the same availability rules as [Saved Scans/FLOW-02](../saved-scans/ui.md#flow-02). Cancelling either chooser returns focus to its button. **Recents** opens the [recent directories menu](#flow-04).

From **Overview**, **Back** returns to the current results. Starting a new live scan clears the previous results and shows scan progress. On success, the analysis view shows the new tree. **Stop** returns to the welcome screen and discards the stopped scan. If the root cannot be scanned, **Scan Failed** explains why. After dismissal, focus returns to the initiating entry if available. A stopped or failed scan leaves recent directories unchanged.

### FLOW-02

**Inspect hardware without starting a scan.** Select the information button beside a group heading. Show known hardware attributes and the mapping from device paths to mount points. If drive models are identical, include the device paths in the headings to distinguish them. Omit unknown attributes or mark them **Unknown**. Close the details with Escape or a click outside. Restore focus to the information button and keep the scroll position.

For RAID, show the level, array capacity and member count when known. Member names in the details are optional. For a storage pool, list known backing drives together and show each filesystem once. See [REQ-03](engineering.md#req-03), [REQ-04](engineering.md#req-04), [REQ-05](engineering.md#req-05) and [REQ-07](engineering.md#req-07).

### FLOW-03

**Mount and scan.** An unmounted entry shows its label or device path, filesystem type, capacity if known, **Not mounted** and the action **Mount and Scan**. Include **Read-only** when applicable. Activating the entry starts the existing mount operation. Only this user action can trigger mount authorization.

Show **Mounting /dev/sdb1...** with the actual device path and disable competing actions. Refresh the list when mounting finishes. If the mount point resolves, start scanning it. On failure or an unresolved mount point, show **Mount Failed** with the reason and start no scan. Dismissing the message returns focus to the refreshed entry, or to **Home** if it disappeared. The user can check the current mount state before acting again. See [REQ-01](engineering.md#req-01) and [REQ-09](engineering.md#req-09).

### FLOW-04

**Reopen a recent directory.** Choose **Recents** on the top row. Its menu lists up to eight directories, newest first. Show each absolute path once so folders with the same name are easy to distinguish. Selecting a path starts a scan. Keep all entries in this menu at every window width.

Only a successful full scan adds a directory or moves it to the top. Exclude the home directory and `/`. Disable **Recents** when history is empty or the screen is busy. Close the menu if the screen becomes busy.

Right-click a path or press the Menu key or Shift+F10 on the highlighted item for **Remove from Recent Directories** and **Clear Recent Directories**. Both commands change only the history. If a directory is unavailable, **Directory Not Found** offers **Keep** and **Remove from List**. Escape keeps the entry.

After a history edit or a stopped or failed scan, return focus to **Recents**. If the list is now empty, focus **Home**.

## Wireframes

These sketches show the proposed layout. Labels and capacities are examples. Each bordered filesystem entry is a single action, including its capacity bar.

### One drive

```text
Devices and Locations

[ Root ] [ Home ] [ Other Directory... ] [ Saved Scan… ] [ Recents ▾ ]

Storage

Samsung SSD 980 PRO                                      1 TB · NVMe · SSD  ⓘ
─────────────────────────────────────────────────────────────────────────────
┌───────────────────────┐ ┌───────────────────────┐ ┌───────────────────────┐
│ System                │ │ Personal              │ │ EFI                   │
│ / · ext4              │ │ /home · ext4          │ │ /boot/efi · vfat      │
│                       │ │ Encrypted · LVM       │ │                       │
│ ██████░░░░░░░░░░░░░░  │ │ ██████████████████░░  │ │ ████░░░░░░░░░░░░░░░░  │
│ 70 GB available       │ │ 80 GB available       │ │ 800 MB available      │
│ of 100 GB (70%)       │ │ of 800 GB (10%)       │ │ of 1000 MB (80%)      │
└───────────────────────┘ └───────────────────────┘ └───────────────────────┘
```

### Several drives

```text
Storage

Samsung SSD 980 PRO     1 TB · NVMe  ⓘ    Kingston A400          2 TB · SATA  ⓘ
──────────────────────────────────────    ─────────────────────────────────────
┌────────────────────────────────────┐    ┌───────────────────────────────────┐
│ /                            ext4  │    │ /data                       ext4  │
│ ███░░░░░░░           70% available │    │ ██████░░░░          40% available │
│ 70 GB available of 100 GB          │    │ 400 GB available of 1000 GB       │
├────────────────────────────────────┤    ├───────────────────────────────────┤
│ /home             ext4 · Encrypted │    │ /backup                      xfs  │
│ █████████░           10% available │    │ █████░░░░░          50% available │
│ 80 GB available of 800 GB          │    │ 400 GB available of 800 GB        │
└────────────────────────────────────┘    └───────────────────────────────────┘

RAID 1              4 TB · 2 drives  ⓘ    SanDisk Ultra           64 GB · USB ⓘ
──────────────────────────────────────    ─────────────────────────────────────
┌────────────────────────────────────┐    ┌───────────────────────────────────┐
│ /archive                      xfs  │    │ Photos              exFAT · 64 GB │
│ ███████░░░           30% available │    │ Not mounted                       │
│ 1.2 TB available of 4 TB           │    │ Mount and Scan                    │
└────────────────────────────────────┘    └───────────────────────────────────┘

WD Blue                 2 TB · SATA  ⓘ    ZFS pool · tank            2 drives ⓘ
──────────────────────────────────────    ─────────────────────────────────────
No recognized filesystem                  ┌───────────────────────────────────┐
                                          │ tank/data               /data/zfs │
                                          │ 1 TB available                    │
                                          └───────────────────────────────────┘
```

### Narrow window with Recents open

```text
Devices and Locations
[ Root ] [ Home ]
[ Other Directory... ]
[ Saved Scan… ] [ Recents ▾ ]        ┌──────────────────────────┐
                                     │ /home/lee/Projects       │
Storage                              │ /home/lee/Documents      │
                                     │ /home/lee/work/photos    │
Samsung SSD 980 PRO          ⓘ       │ /mnt/backup/photos       │
1 TB · NVMe · SSD                    └──────────────────────────┘
──────────────────────────────
┌────────────────────────────┐
│ /home · ext4               │
│ Encrypted · LVM            │
│ ██████████████████░░       │
│ 80 GB available of 800 GB  │
│ (10% available)            │
└────────────────────────────┘
```

The menu is drawn separately for clarity. It opens over the page within the available screen width. Opening it or changing the history leaves **Storage** in place.

### Drive details

```text
Samsung SSD 980 PRO
Capacity       1 TB
Transport      NVMe
Media type     SSD
Device         /dev/nvme0n1
Removable      No

Filesystems
/dev/nvme0n1p1    /boot/efi
/dev/nvme0n1p2    /
/dev/nvme0n1p3    /home
```

## Capacity bars

Show a thin, static bar on every mounted local filesystem with a meaningful total and available amount. The filled fraction is `(total − available) / total`. It includes space reserved for privileged users. The remainder is available to the ordinary user. A nearly full bar means little space is available. Keep the numerical amount, total and percentage available in text, wrapping below the bar when necessary. Use the existing [available-space calculation](../../../src/ui/capacityformat.h). The sketches abbreviate the text.

Show ZFS dataset availability as an amount alone. A changing dataset total can give a misleading percentage. For network shares, show **Mounted** without a capacity query. For unknown totals or unmounted devices, omit the bar and show the known state or capacity. Never turn missing information into a zero reading.

Use the Qt theme accent for the fill at every capacity level. Keep the track visible against the button in light and dark themes, even when the fill is empty. The fill length and available-space text convey storage pressure without warning colors or thresholds. Draw the bar 8 logical pixels high without animation.

## Storage states

| Discovery result | What the user sees and can do |
|---|---|
| Recognized filesystem | Show its actual label, mount point and type. Use the mount point or device path when no label exists. Show **Encrypted** and **LVM** only when known. |
| Drive without a recognized filesystem | Show the drive with **No recognized filesystem** and no scan action. Its contents may be unknown. |
| Partial discovery or limited permissions | Keep known hardware details. Put unmatched local filesystems under **Other File Systems** and retain their scan actions. |
| No hardware information | Show the filesystem list alone. Skip authentication prompts and startup error dialogs. |
| Network mounts | Group under **Network Locations** and show the share and mount point. |
| No available filesystems | Show **No file systems found**. Retain detected hardware, quick actions and any recent directories. |

During refresh, avoid presenting old measurements as current. If a loading state is visible, label it **Reading storage information…** and keep the quick actions accessible where the current operation permits. The current refresh is synchronous, so an interactive loading state would require additional support. See [REQ-02](engineering.md#req-02), [REQ-06](engineering.md#req-06) and [REQ-08](engineering.md#req-08).

## Layout and accessibility

- Start near the top left. Keep **Devices and Locations** and remove the introductory sentence. Use the Qt palette, themed icons and visible focus indicators in both light and dark themes. Suggested sizes are 18–20 pt for the title and 13–14 pt for section headings. Give drive models more emphasis than device properties.
- Give **Root**, **Home**, **Saved Scan…** and **Recents** the same width at every window size. Use the widest of their natural widths, including the menu arrow on **Recents**. Size **Other Directory...** to its own contents. Keep the buttons together in one row when they fit. Storage follows immediately, with no space reserved for history.
- Give a single drive the full row. Let its filesystems share that width. With several drives, use two groups across when they fit and up to three on very wide windows. Stack compact filesystem entries within each group. Never require users to expand a group.
- As space narrows, reduce the column count, wrap quick actions and stack the groups. Reflow before clipping text or creating a horizontal scrollbar. Keep one vertical scroll area for the page. Wrap headings, translations and numeric labels. Shorten long paths in the middle only if necessary. Make full paths available on keyboard focus as well as hover.
- Tab follows reading order. Enter or Space activates the focused button. Capacity bars add no tab stops. Name each information button for its group, for example **Drive information for Samsung SSD 980 PRO**. Include the target, available space when known and resulting action in each filesystem button's accessible description.
- **Recents** takes one tab stop when enabled. Use arrow keys to browse its menu, Enter to scan and Escape to return to the button. Announce loading, mounting and completion status without moving focus. Preserve focus on the same control across reflow and bring it into view.

## Components and validation

[`WelcomeWidget`](../../../src/ui/welcomewidget.cpp) supplies the quick actions and filesystem buttons. Replace its separate history row with a standard menu on **Recents**. The storage layout uses responsive groups and capacity bars. Hardware details reuse the information button pattern from [`MountSpaceBar`](../../../src/ui/mountspacebar.cpp). The grouping and details depend on the new [hardware enumeration requirements](engineering.md). [`MainWindow`](../../../src/ui/mainwindow.cpp) owns the existing scan, mount and navigation behavior.

Check the one-drive and six-group cases with long translations, eight recent directories, identical models, long paths, 200% text scaling and keyboard navigation. Verify that every action remains reachable without horizontal scrolling and that the compact view retains readable bars and values.

For a usability check, ask someone unfamiliar with the machine to explain where their home directory is stored, identify the filesystem with the least available space and investigate what is taking up space there. Observe whether they identify the correct drive and start the intended scan without help. Check whether they understand that the filled portion includes reserved space and the percentage describes the space still available.
