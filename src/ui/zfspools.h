#pragma once

#include "filesystem.h"

namespace ldirstat {

// Optional read-only discovery for the welcome screen. Empty when zpool or its JSON output is unavailable.
std::vector<ZfsPoolDevices> readZfsPools();

} // namespace ldirstat
