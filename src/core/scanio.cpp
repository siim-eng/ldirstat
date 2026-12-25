#include "scanio.h"

#include <fcntl.h>
#include <linux/stat.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace ldirstat::scanio {

int openDirectory(const char *path) {
    return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
}

int statDirectory(int fd, struct stat &out) {
    return fstat(fd, &out);
}

long readDirectory(int fd, char *buffer, size_t size) {
    return syscall(SYS_getdents64, fd, buffer, size);
}

namespace {
int statEntryFallback(int dirFd, const char *name, EntryStat &out) {
    struct stat st{};
    if (fstatat(dirFd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) return -1;
    out.size = static_cast<uint64_t>(st.st_size);
    out.blocks = static_cast<uint64_t>(st.st_blocks);
    out.ino = static_cast<uint64_t>(st.st_ino);
    out.dev = st.st_dev;
    out.mode = st.st_mode;
    out.nlink = st.st_nlink;
    out.uid = st.st_uid;
    out.gid = st.st_gid;
    out.mtimeSeconds = static_cast<int64_t>(st.st_mtim.tv_sec);
    out.btimeSeconds = 0;
    return 0;
}

} // namespace

int statEntry(int dirFd, const char *name, EntryStat &out, bool fallback) {
    if (fallback) return statEntryFallback(dirFd, name, out);
#ifdef SYS_statx
    // AT_NO_AUTOMOUNT matches fstatat(), which the kernel always runs without triggering automounts.
    struct statx stx{};
    if (syscall(SYS_statx, dirFd, name, AT_SYMLINK_NOFOLLOW | AT_NO_AUTOMOUNT, STATX_BASIC_STATS | STATX_BTIME, &stx) == 0) {
        out.size = stx.stx_size;
        out.blocks = stx.stx_blocks;
        out.ino = stx.stx_ino;
        out.dev = makedev(stx.stx_dev_major, stx.stx_dev_minor);
        out.mode = stx.stx_mode;
        out.nlink = stx.stx_nlink;
        out.uid = stx.stx_uid;
        out.gid = stx.stx_gid;
        out.mtimeSeconds = stx.stx_mtime.tv_sec;
        out.btimeSeconds = (stx.stx_mask & STATX_BTIME) != 0 ? stx.stx_btime.tv_sec : 0;
        return 0;
    }
    return -1;
#else
    return statEntryFallback(dirFd, name, out);
#endif
}

} // namespace ldirstat::scanio
