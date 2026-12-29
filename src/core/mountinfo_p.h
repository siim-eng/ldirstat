#pragma once

#include "filesystem.h"

#include <iosfwd>
#include <optional>
#include <string>
#include <sys/statvfs.h>
#include <vector>

namespace ldirstat::mountdetail {

MountInfo findMount(std::istream &fdInfo, std::istream &mounts);
// `sysDevice` is a /sys/dev/block/<major>:<minor> directory. Partitions use their disk's queue.
std::optional<bool> readRotational(const std::string &sysDevice);
// Adds the physical drives and recognized filesystems from `lsblk -P` output. Returns false if a line is malformed.
bool appendLsblkVolumes(std::istream &output,
                        const std::vector<MountInfo> &mounts,
                        std::vector<VolumeInfo> &volumes,
                        std::vector<DriveInfo> &drives);
// Adds one volume per mounted local device or ZFS dataset. Skips automounted ZFS snapshots.
void appendMountedVolumes(const std::vector<MountInfo> &mounts, std::vector<VolumeInfo> &volumes, bool zfsOnly);
void applyCapacity(MountInfo &info, const struct statvfs &stats);

} // namespace ldirstat::mountdetail
