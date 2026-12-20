#pragma once

#include "filesystem.h"

#include <iosfwd>
#include <sys/statvfs.h>

namespace ldirstat::mountdetail {

MountInfo findMount(std::istream &fdInfo, std::istream &mounts);
void applyCapacity(MountInfo &info, const struct statvfs &stats);

} // namespace ldirstat::mountdetail
