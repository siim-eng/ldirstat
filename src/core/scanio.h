#pragma once

#include <cstddef>
#include <cstdint>
#include <sys/stat.h>
#include <sys/types.h>

namespace ldirstat::scanio {

struct linux_dirent64 {
    uint64_t d_ino;
    int64_t d_off;
    uint16_t d_reclen;
    uint8_t d_type;
    char d_name[];
};

// Metadata the scanner needs per entry, filled by a single statx() call where available.
struct EntryStat {
    uint64_t size = 0;
    uint64_t blocks = 0;
    uint64_t ino = 0;
    dev_t dev = 0;
    mode_t mode = 0;
    nlink_t nlink = 0;
    uid_t uid = 0;
    gid_t gid = 0;
    int64_t mtimeSeconds = 0;
    int64_t btimeSeconds = 0; // 0 when the filesystem doesn't report birth time
};

// Each call performs one Linux operation. Retry, fallback and error policy live in Scanner.
int openDirectory(const char *path);
int statDirectory(int fd, struct stat &out);
long readDirectory(int fd, char *buffer, size_t size);
int statEntry(int dirFd, const char *name, EntryStat &out, bool fallback);

} // namespace ldirstat::scanio
