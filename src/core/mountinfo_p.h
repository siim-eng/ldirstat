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
// Combines the mount table with `lsblk -P` output, which can be incomplete or empty, into one volume list.
// Replaces `drives` on each refresh. Device mapper UUIDs come from `sysBlock`, normally /sys/class/block.
std::vector<VolumeInfo> mergeVolumes(const std::vector<MountInfo> &mounts,
                                     std::istream &lsblk,
                                     std::vector<DriveInfo> &drives,
                                     const std::string &sysBlock = "/sys/class/block",
                                     ZfsPoolReader readPools = nullptr);
void applyCapacity(MountInfo &info, const struct statvfs &stats);

} // namespace ldirstat::mountdetail
