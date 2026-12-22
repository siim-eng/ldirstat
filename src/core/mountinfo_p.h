#pragma once

#include "filesystem.h"

#include <iosfwd>
#include <optional>
#include <string>
#include <sys/statvfs.h>

namespace ldirstat::mountdetail {

MountInfo findMount(std::istream &fdInfo, std::istream &mounts);
// `sysDevice` is a /sys/dev/block/<major>:<minor> directory. Partitions use their disk's queue.
std::optional<bool> readRotational(const std::string &sysDevice);
void applyCapacity(MountInfo &info, const struct statvfs &stats);

} // namespace ldirstat::mountdetail
