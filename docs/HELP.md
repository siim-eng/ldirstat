# LDirStat Help

LDirStat analyzes disk usage so you can see what is taking up space on your drives.

## Welcome Screen

Choose a starting point at the top of the welcome screen.

- **Root** scans the main filesystem starting at `/`
- **Home** scans your home folder
- **Other Directory...** lets you choose any folder
- **Saved Scan…** opens a scan from a file
- **Recents** lists up to eight recently scanned directories, newest first. It is disabled when the list is empty.

Choose a path in **Recents** to scan it again. A successful scan moves the directory to the top of the list. Stopped or failed scans and saved scans leave the list unchanged. Your home folder and `/` have their own buttons and never appear in the list.

Right-click a path or highlight it and press **Shift+F10** to remove it or clear the list. This leaves your files untouched. If LDirStat cannot find a directory, choose **Keep** or press **Esc** to leave it in the list, or choose **Remove from List**.

The list is saved in `~/.config/LDirStat/LDirStat.conf`.

Below the quick actions, filesystems appear under their drive when LDirStat can identify the connection. If two drives have the same model, their headings include device paths such as `/dev/sda` and `/dev/sdb` to tell them apart.

**Encrypted** means LDirStat detected encryption on the storage backing a filesystem. **LVM** means the filesystem uses a logical volume. Both labels can appear together. A missing label means LDirStat could not confirm that property. LDirStat never unlocks storage during discovery.

Select the information button beside a drive to see its hardware details and where each filesystem is mounted. You can also use **Tab** to focus the button and **Enter** or **Space** to open it. Press **Esc** or click outside to close the details. Inspecting a drive never starts a scan or mounts a filesystem.

**No recognized filesystem** means LDirStat could not identify a filesystem to scan on that drive. The drive may still contain data.

Mounted **ZFS** datasets appear under their pool name. Select a dataset to scan its displayed mount point. Each dataset shows the amount of space available without a percentage or bar because its reported total can change as other datasets use the pool.

Select the information button beside a pool to see the known backing drives and dataset mount points. LDirStat shows a drive count only when it can identify all the backing drives. If drive information is unavailable, you can still scan each mounted dataset under its pool name.

Look under **Other File Systems** for remaining local filesystems that LDirStat could not match to a single drive, including Btrfs filesystems that may span several drives. Network shares appear under **Network Locations**. If no drives can be identified, filesystems outside known ZFS pools appear in a single list.

- Click a mounted filesystem to scan it
- Click an unmounted device, marked **Mount and Scan**, to mount it and then start scanning
- Mounted entries show the device or dataset, mount point and available space when known. Network shares show **Mounted** so a stalled share cannot block startup.

![Welcome screen](images/welcome.png)

## Starting from the Command Line

```
LDirStat [OPTION]... [path]
```

- `LDirStat ~/Downloads` opens the window and starts scanning that directory right away
- `LDirStat scan.json.gz` opens a [saved scan](#saved-scans)
- Relative paths and symlinks are resolved to the real absolute path before scanning
- If the path does not exist, or is neither a directory nor a regular file, LDirStat prints an error and exits without opening a window
- `--help` shows usage and `--version` shows the version

File managers can also offer **Open With LDirStat** for folders, which starts a scan of the chosen folder.

## Scanning

After you choose a location, LDirStat switches to a scan progress view.

- The progress bar shows that a scan is in progress 
- Progressbar depends on file system support for file counts without scanning. For example for EXT4 it shows actual prograss, btrfs shows infinite progressbar

The same progress view is also used when you continue scanning into a mount point later.

If you stop a mount-point continuation, that mount point stays unscanned.

![Progress screen](images/progress.png)

## Main Analysis View

When a scan finishes, the window shows two stacked areas:

- **Directory list** at the top
- **Graph view** at the bottom

The directory list and graph stay in sync, so selecting an item in one updates the other.

![Main screen](images/main2.png)

### Available space

The mount bar shows how much space the filesystem reports as available at the scanned location. Click the info button at the right end of the bar for details. **Free** includes space that ordinary users may be unable to use. For example, ext4 can reserve space for privileged users. The percentage uses **Available** divided by **Total**.

On ext4, the **Inodes** row shows how many inodes are used and how many are free. Each new file or folder needs an inode. The bar shows **Low inodes** when fewer than 5% are free. If they run out, you cannot create new files even when disk space is available.

On Btrfs, the difference between **Free** and **Available** can reflect how the filesystem allocates space for data and metadata. On ZFS, the reported total changes with the dataset's referenced and available space. LDirStat shows the available amount alone because a percentage would give a misleading picture of how full the pool is.

## Top Bar and Breadcrumb

The top bar helps you move around the scan without starting over.

- The breadcrumb path shows the directory you are currently looking at
- Click any breadcrumb part to jump back to that folder
- The copy button copies the current directory path
- The clear button jumps back to the scan root
- **Overview** returns to the welcome screen
- **Back** returns from the welcome screen to your current results
- **Actions > Rescan** starts the same scan again from the original starting location
- **Actions > Save Scan…** saves the current results to a file. See [Saved Scans](#saved-scans).
- **Actions > Open Saved Scan…** shows a saved scan instead of the current results
- **Graph Type** switches between the available graph views
- The help button opens Help, Report an Issue, and About

![Top bar](images/top-bar.png)

## Directory List

The directory list is a column browser. Each column shows the contents of one folder, sorted by size.

- Click a directory to open its contents in a new column
- Use left, right, up and down arrow keys for fast navigation between directories
- The footer shows totals for the visible items in that column
- Use the **Filter** box at the top of a column to narrow the list
- The **Directory Actions** menu next to the filter lets you **Select All**, **Invert Selection**, or **Clear Filter**
- The same menu lets you search and analyze the directory shown in that column

Mount points that were skipped during the original scan are marked with **`mnt`** instead of a size.

- Right-click a mount point and choose **Continue Scanning at Mount Point** to scan inside it

![Directory column](images/column1.png)
![Directory column](images/column2.png)
![Directory column](images/column3.png)

### Incomplete scans

If LDirStat cannot read a directory or fetch an entry's metadata, it keeps the results it could measure. A warning below the directory list summarizes the problems. It also reports directories that were partly scanned or skipped when the scan reached its entry limit.

- A lock marks a permission error. A warning icon marks other scan problems. Hover over the row for the reason.
- `?` means the size or count is unknown. A known empty file still shows `0 B`.
- `≥` means the total includes at least the amount shown. Percentages and graphs use measured bytes.
- Find Files, File Category Statistics and the Modified Time Histogram show a warning when the selected directory has incomplete results.

Choose **Details…** to see each affected path, the operation and the reason. Click a row or press Enter to locate the entry in the main window. The list stays open so you can inspect other entries. If you dismiss the warning, reopen the list from **Help → Scan Errors…**.

## Directory Analysis

Open **Directory Actions** next to a column's filter to analyze that column's directory. You can also right-click a directory in the list or graph to analyze it directly. All four tools include subdirectories, even when a column filter hides some entries.

### Find Files

**Find Files…** lists the files under the chosen directory. The window title shows the full directory path.

- Type in the search field to match paths, or select **Filename only** to search just file names. Upper and lower case are treated the same only for the letters A–Z, so `äpfel` does not find `Äpfel`.
- A search uses at most 8 words. With more, a message appears and you cannot remove files until you shorten the search.
- Use **Type** and **Modified** to narrow the results
- Ctrl+click to toggle a file, or Shift+click or Shift+arrow to extend the selection. **Actions** lets you select all matches, invert the selection, or clear it.
- The footer shows the selected count and size on disk. A **≥** means some sizes are unknown. Selecting a file in **Best matches** also selects its copy in the full list. It counts once.
- Sorting or toggling **Best matches** keeps the selection. Changing the search terms, **Filename only**, **Type**, or **Modified** clears it.
- Use **Actions** or right-click a selected file to **Copy** the files or **Copy Paths** in result order. Right-clicking an unselected file selects only that file.
- **Show in Main Window** reveals the current file. **Show in File Manager** requests all selected files. If the desktop cannot reveal them, the first file's folder opens.
- If a selected path cannot be represented exactly, Find Files warns you and cancels the entire copy or file manager request.
- Press **Ctrl+F** in the main window to search the entire scan

#### Removing search results

Choose **Move to Trash…** or **Delete Permanently…** from **Actions** or the right-click menu. Only selected results are included. Wait for a pending search or sort to finish first.

- Review the count, size on disk and path preview. Find Files skips special files, entries with unreadable metadata and paths it cannot represent exactly. Removing a symbolic link leaves its target intact.
- **Move to Trash** defaults to **Cancel**. If Trash is unavailable, the file stays in place. Permanent deletion requires typing `yes` and cannot be undone.
- For longer operations, **Stop** finishes the current item and leaves the rest untouched. The dialog shows **Stopping…** until that item finishes. The result shows any failures, skipped items and unprocessed items.
- After any success, the same search refreshes with an empty selection. Other scan-related windows close. If no files were removed, the selection stays in place.

### Find Duplicate Files

**Find Duplicate Files…** looks for files with the same content under the chosen directory, whatever their names are. Nothing is read until you press **Start**.

- **Minimum size** skips smaller files. Move the slider, or type an exact size such as `1.5 MB`. A number without a unit means MB.
- The search looks up files of equal size, compares samples from them, and then reads the remaining files completely. Press **Stop** to end early. Only groups that were checked completely are listed.
- **Compare byte by byte before reporting** reads matching files again and compares every byte. This takes longer. Without it, a file that was deliberately crafted to match another could be reported as a duplicate.
- Files in Trash folders are left out, so a trashed file never counts as the copy that stays. To search them, open **Find Duplicate Files…** on the Trash folder itself.
- Files that are unreadable, or that change during the search, are skipped and counted below the list.

Each row is a group of identical files. Expand it to see the files. Click **Name**, **Size**, **Copies** or **Frees up to** to sort the groups, and click again to reverse the order. **Name** is the name of the first file in the group.

- Files with the same copy number and the label **hard link** are names for one copy. Its space is freed only when all of them are removed.
- **linked elsewhere** means the copy has another hard link outside the results. Removing it here frees no space, so it is not counted.
- **Frees up to** is an upper limit. On Btrfs and XFS, copies can already share blocks.
- Double-click a file to show it in the main window. Right-click it to show it in the file manager or copy its path.

Tick the files to remove. **Select** can tick everything except the newest file, the oldest file or the shortest path in each group, or tick all files in one folder. At least one file in each group always stays unticked.

**Move to Trash…** and **Delete Permanently…** act on the ticked files and ask for confirmation. Just before removing a file, LDirStat checks that it has not changed since the search and that an unticked file in its group is still in place and unchanged. Otherwise the file stays. The window stays open with the remaining groups. Other scan-related windows close.

### File Category Statistics

**File Category Statistics…** shows a category breakdown for the current subtree.

- Categories are grouped by file type, such as archives, documents, images, source files, and videos
- Each top-level row shows the file count and total size for that category
- Expand a category to see the individual file types that contribute to it
- Select a category or file type and choose **Find Files** to list those files
- The color swatch matches the colors used elsewhere in the app for file categories

### Modified Time Histogram

**Modified Time Histogram…** shows when files in the current subtree were last changed.

- The histogram is split into 24 time bins across the selected date range, showing each bin's duration in the top summary
- Use the range slider to narrow the period you want to inspect
- Use the **Metric** selector to switch between **File Count** and **Total File Size**
- Each bar is split into file-category blocks, with larger category contributions shown first
- Hover a bar to see the exact time range and a category breakdown for that bin
- Click the search button at the end of a populated row to open **Find Files** filtered to that bin's exact time range
- Modified time is used by default, but if a file's creation time is newer than its modified time, the creation time is used instead

![Stats](images/stats.png)

## Graph Views

LDirStat has three graph modes. Use the **Graph Type** button to switch between them.

- **Flame Graph** shows the hierarchy as stacked bars, where wider bars use more space
- **Tree Map - Directory Headers** shows nested rectangles with labeled directory sections
- **Tree Map no headers** shows a denser rectangle view with more detail and fewer labels

You can click items in the graph to select them. Right-clicking a visible graph item opens the same item menu used elsewhere in the app.

![Flame graph](images/flame.png)
![Tree Map graph](images/treemap.png)
![Tree Map with Directory Headers graph](images/treemap-headers.png)

## Right-Click Menu

Right-click an item in the directory list or graph to open the item menu.

Common actions include:

- **Open**
- **Show in File Manager**
- **Open Terminal**
- **Copy**
- **Copy Path**
- **Move to Trash**
- **Delete Permanently**

For scanned directories, the menu also includes **Find Files…**, **Find Duplicate Files…**, **File Category Statistics…**, and **Modified Time Histogram…**. For skipped mount points, choose **Continue Scanning at Mount Point**.

**Move to Trash** and **Delete Permanently** skip mount points and folders containing them, even after you continue a scan. To remove files on a mounted drive, select the files inside it. Permanent folder deletion stops if it encounters a new mount point. Files already removed before that error cannot be recovered by LDirStat.

Notes:

- **Show in File Manager** selects the items in their containing folder without launching them. If your file manager doesn't support selection, LDirStat opens the folder instead
- **Copy** copies the selected item(s) to the clipboard so you can paste them into a file manager
- **Copy Path** copies the selected item path(s) to the clipboard as text
- The breadcrumb copy button copies the current directory path instead
- **Open Terminal** opens a terminal in the selected directory, or in the parent folder if you selected a file
- **Open Terminal** uses `$TERMINAL` if set, then `xdg-terminal-exec`, then the first of `konsole`,
  `gnome-terminal`, `xfce4-terminal` or `xterm` that is installed. If none can be started, a warning is shown

### How much space will deletion free?

The **eligible** size in the confirmation dialog adds up the allocated sizes recorded during the scan for entries that can be removed. The size column and graphs use the same measure. LDirStat divides a file's allocation among its hard links.

Moving items to Trash on the same filesystem frees no space. Even after you empty Trash or delete permanently, other hard links and open files can keep blocks in use. On thin-provisioned LVM volumes or virtual machine disk images, the underlying storage may need a discard operation such as `fstrim` to reclaim unused blocks.

- **Btrfs** snapshots and reflink copies can keep shared blocks in use. Transparent compression can reduce the space recovered, and background cleanup can delay it.
- **XFS** counts shared blocks in each reflink copy. Deleting one copy can free less than its size suggests, and available space may take a moment to update. Allocation can include pending writes, preallocated space and temporary blocks for copy-on-write operations. Small folders stored inline in the inode can show 0 B.
- **ZFS** measures allocation after compression, counts extra copies set by `copies` and uses an approximate adjustment for RAIDZ parity. Pending writes and deletions can take a few seconds to appear while ZFS commits changes. Snapshots, clones, deduplication and pool checkpoints can keep blocks in use.

## Saved Scans

You can save a scan to a file and open it later, also on another computer. A saved scan shows the files as they were at the time of the scan.

### Save a scan

Choose **Actions > Save Scan…** or press Ctrl+S.

- The file name ends with `.json.gz`. LDirStat adds the ending if you leave it out.
- The file contains the names, sizes, dates and permissions of all scanned files, but not their owners and groups. Only you can read the file, until you change its permissions or share it.
- If the scan is incomplete, the same entries are missing from the saved file. LDirStat warns you before it saves.
- If you press **Stop** or the save fails, an existing file with the same name stays as it was.

### Open a saved scan

Choose **Saved Scan…** on the welcome screen or **Actions > Open Saved Scan…** in the analysis view. You can also pass the file on the [command line](#starting-from-the-command-line).

- LDirStat opens its own files and JSON exports of `ncdu` and `gdu`, with or without gzip compression
- The saved scan replaces the current results and closes their other windows. If the file cannot be opened, the current results stay.

A line above the results shows the date of the scan. Hover over it to see the file and the program that saved it.

A saved scan is read-only, because the files on your disk can be different now or belong to another computer.

- You can browse it, use the graphs, search with **Find Files…**, see the statistics and the scan errors, and copy paths as text
- You cannot open, copy or remove files, search for duplicates, rescan, or save the scan again
- Owners, groups and free space are not shown

### Use the file in ncdu or gdu

`ncdu` and `gdu` can read the file, but only after it is decompressed. If you open the `.json.gz` file directly, they report an error. Use a pipe instead:

```
zcat scan.json.gz | ncdu -f-
zcat scan.json.gz | gdu -f-
```

`gzip -dc` does the same as `zcat`. To keep a decompressed copy, run `gzip -dk scan.json.gz`.

### Why totals differ between programs

The programs count some items differently, so small differences are normal.

- **Hard links**: LDirStat divides the size of a file among all its links, also those outside the scanned directory. `ncdu` and `gdu` count the file once in full. They show more if some of its links are outside.
- **Directories**: `gdu` ignores the directory sizes in the file and counts 4 KiB for each directory. Its exports contain no directory sizes, so LDirStat shows a smaller total for them.
- **Files from several filesystems**: `gdu` can mistake two different hard-linked files for one, if the scan continued at a mount point
- **Dates**: LDirStat saves the creation time of a file if it is later than the modification time. Other programs show it as the modification time.

Exports of other programs can also lack dates, permissions or the reasons for scan errors. LDirStat then shows them as unknown. For `ncdu`, add `-e` to the export command to include dates and permissions.

## Keyboard Shortcuts

| Shortcut | Action |
|---|---|
| Up / Down | Move between items in the current column |
| Page Up / Page Down | Move by one page of visible rows in the current column |
| Home / End | Move to the first or last item that matches the column filter |
| Shift + Up, Down, Page Up, Page Down, Home or End | Extend the selection to the focused row |
| Ctrl + Up, Down, Page Up, Page Down, Home or End | Move focus without changing the selection |
| Left / Backspace | Move to the parent column |
| Right / Enter | Enter the focused directory. Files stay closed |
| Space / Shift+F10 | Open the focused item's menu in the directory list |
| Space in Find Duplicate Files | Tick or untick the current file |
| F5 | Rescan from the original starting directory |
| Ctrl+S | Save the current scan to a file |
| Ctrl+O | Open the selected file or directory |
| Ctrl+Shift+O | Show the selection in your file manager from the main window or Find Files |
| Ctrl+T | Open a terminal at the selected location |
| Ctrl+C | Copy the selected item(s) in the main window or Find Files |
| Ctrl+Alt+C | Copy the selected item path(s) in the main window or Find Files |
| Delete | Move selected items to Trash in the main window or Find Files results, or the ticked files in Find Duplicate Files |
| Ctrl+Delete | Permanently delete selected items in the main window or Find Files results, or the ticked files in Find Duplicate Files |
| Ctrl+F | Search the whole scan from the main window, or focus the search field in Find Files |
| Ctrl+A in Find Files results | Select all filtered matches, including files off screen |
| Enter / double-click in Find Files | Show the file in the main window and keep Find Files open |
| Delete on the Type or Modified button in Find Files | Clear that filter |
| Escape or Ctrl+Q in the main window | Quit without confirmation and stop any scan in progress |
| Escape in Find Files, Find Duplicate Files or a dialog | Close only that window |

## Tips

- By default, LDirStat scans only the current filesystem. Other mounted filesystems appear as mount points until you continue scanning into them.
- If a mount point moves after being scanned, LDirStat will select that scanned directory for you automatically.
- Rescan always goes back to the original starting location for that result, not to the last folder you clicked.
- You can return to the welcome screen at any time with **Overview** without losing your current scan.
