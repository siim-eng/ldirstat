#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "filesystem.h"
#include "mountinfo_p.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/statvfs.h>
#include <vector>

using namespace ldirstat;

namespace {

MountInfo lookup(const std::string &records, const std::string &fd = "pos:\t0\nmnt_id:\t42\nino:\t123\n") {
    std::istringstream fdInfo(fd);
    std::istringstream mounts(records);
    return mountdetail::findMount(fdInfo, mounts);
}

} // namespace

TEST_CASE("mount lookup matches descriptor ID even for stacked mounts and decodes proc fields") {
    const std::string records =
        "41 1 8:1 / /a\\040b rw - ext4 /dev/other rw\n"
        "42 41 0:27 /dir /a\\040b ro,nosuid shared:5 master:3 - btrfs /dev/a\\134b\\011c\\012d rw\n"
        "43 42 0:12 / /a\\040b rw - tmpfs tmpfs ro,size=1k\n";
    const auto mount = lookup(records);
    CHECK(mount.mountPoint == "/a b");
    CHECK(mount.device == "/dev/a\\b\tc\nd");
    CHECK(mount.fsType == "btrfs");
    CHECK(mount.kind == FileSystemType::Real);
    CHECK(mount.readOnly);
    CHECK_FALSE(mount.hasSpace());
    CHECK(lookup(records, "mnt_id: 43").readOnly);
    CHECK_FALSE(lookup(records, "mnt_id: 41").readOnly);
    CHECK_FALSE(lookup("42 1 8:1 / / rw,ro - ext4 disk root,ro").readOnly);
    CHECK(lookup("42 1 8:1 / / ro - ext4 disk rw").readOnly);

    for (const auto *fd : {"", "ino: 42", "mnt_id: ", "mnt_id: -42", "mnt_id: 42x", "mnt_id: 4"}) {
        CHECK(lookup(records, fd).mountPoint.empty());
    }
}

TEST_CASE("mount records with an empty source retain their type and options") {
    const auto proc = lookup("42 1 0:58 / /proc rw,nosuid,nodev,noexec,relatime - proc  rw");
    CHECK(proc.mountPoint == "/proc");
    CHECK(proc.device.empty());
    CHECK(proc.kind == FileSystemType::Virtual);
    CHECK_FALSE(proc.readOnly);

    const auto tmpfs = lookup("42 1 0:57 / / rw,relatime - tmpfs  ro,size=1k");
    CHECK(tmpfs.mountPoint == "/");
    CHECK(tmpfs.device.empty());
    CHECK(tmpfs.kind == FileSystemType::Temporary);
    CHECK(tmpfs.isLocal());
    CHECK(tmpfs.readOnly);
}

TEST_CASE("malformed and deleted mounts are skipped") {
    const std::string valid = "42 1 8:1 / /valid rw - xfs disk rw";
    for (const auto *invalid : {"42 1",
                                "42x 1 8:1 / /bad rw - xfs disk rw",
                                "42 1 invalid / /bad rw - xfs disk rw",
                                "42 1 8:1 /  rw - xfs disk rw",
                                "42 1 8:1 / /bad\\040(deleted) rw - xfs disk rw",
                                "42 1 8:1 / /bad rw -foo xfs disk rw",
                                "42 1 0:57 / /bad rw - tmpfs  ",
                                "42 1 8:1 / /bad rw - xfs disk"}) {
        CAPTURE(invalid);
        CHECK(lookup(std::string(invalid) + "\n" + valid).mountPoint == "/valid");
    }
}

TEST_CASE("SSHFS mount records qualify for the welcome screen network volume list") {
    const auto mount = lookup("42 1 0:27 / /remote rw - fuse.sshfs user@host:/data rw");
    CHECK(mount.kind == FileSystemType::Network);
    CHECK_FALSE(mount.isLocal());
}

TEST_CASE("only local disks and temporary mounts qualify for a capacity query") {
    for (const auto *type : {"ext4", "btrfs", "xfs", "tmpfs", "ramfs"})
        CHECK(lookup(std::string("42 1 0:1 / / rw - ") + type + " source rw").isLocal());
    for (const auto *type : {"nfs4", "cifs", "proc", "autofs", "fuse.gvfsd-fuse", "fuse.rclone", "unknown"})
        CHECK_FALSE(lookup(std::string("42 1 0:1 / / rw - ") + type + " source rw").isLocal());
}

TEST_CASE("capacity uses fragment size with block size fallback and preserves read-only flags") {
    struct statvfs stats{};
    stats.f_blocks = 10;
    stats.f_bfree = 4;
    stats.f_bavail = 3;
    stats.f_frsize = 1024;
    stats.f_bsize = 4096;
    MountInfo mount;
    mount.readOnly = true;
    mountdetail::applyCapacity(mount, stats);
    CHECK(mount.readOnly);
    CHECK(mount.totalBytes == 10240);
    CHECK(mount.freeBytes == 4096);
    CHECK(mount.availBytes == 3072);
    CHECK(mount.usedBytes() == 6144);
    CHECK(mount.reservedBytes() == 1024);

    mount = {};
    stats.f_frsize = 0;
    stats.f_bavail = 0;
    stats.f_flag = ST_RDONLY;
    mountdetail::applyCapacity(mount, stats);
    CHECK(mount.readOnly);
    CHECK(mount.hasSpace());
    CHECK(mount.totalBytes == 40960);
    CHECK(mount.availBytes == 0);
    CHECK(mount.reservedBytes() == 16384);

    mount = {};
    stats.f_blocks = 0;
    mountdetail::applyCapacity(mount, stats);
    CHECK_FALSE(mount.hasSpace());
    CHECK(mount.freeBytes == 0);
    CHECK(mount.readOnly);
    stats.f_blocks = 10;
    stats.f_bsize = 0;
    mountdetail::applyCapacity(mount, stats);
    CHECK_FALSE(mount.hasSpace());
    mount.freeBytes = 10;
    mount.availBytes = 11;
    CHECK(mount.usedBytes() == 0);
    CHECK(mount.reservedBytes() == 0);
}

TEST_CASE("inode counts are independent of byte capacity and refresh when exhausted") {
    struct statvfs stats{};
    stats.f_files = 1000;
    stats.f_ffree = 42;
    MountInfo mount;
    mountdetail::applyCapacity(mount, stats);
    CHECK_FALSE(mount.hasSpace());
    CHECK(mount.totalInodes == 1000);
    CHECK(mount.freeInodes == 42);

    stats.f_ffree = 0;
    mountdetail::applyCapacity(mount, stats);
    CHECK(mount.totalInodes == 1000);
    CHECK(mount.freeInodes == 0);
}

TEST_CASE("directory and symlink resolve to the same mount, non-directories fail") {
    const auto here = queryMountInfo(".");
    REQUIRE_FALSE(here.mountPoint.empty());
    const auto link = queryMountInfo("/proc/self/cwd");
    CHECK(link.mountPoint == here.mountPoint);
    CHECK(link.device == here.device);
    CHECK(link.fsType == here.fsType);
    CHECK(link.readOnly == here.readOnly);
    CHECK(link.totalBytes == here.totalBytes);
    if (here.isLocal()) {
        struct statvfs stats{};
        REQUIRE(statvfs(".", &stats) == 0);
        CHECK(here.totalBytes == stats.f_blocks * (stats.f_frsize ? stats.f_frsize : stats.f_bsize));
    }
    const auto proc = queryMountInfo("/proc/self");
    CHECK(proc.kind == FileSystemType::Virtual);
    CHECK_FALSE(proc.hasSpace());
    CHECK(queryMountInfo("/proc/self/mountinfo").mountPoint.empty());
    CHECK(queryMountInfo("").mountPoint.empty());
}

TEST_CASE("welcome screen limits space queries to real mounts") {
    FileSystems filesystems;
    filesystems.refresh();
    REQUIRE_FALSE(filesystems.mounts().empty());
    for (const auto &mount : filesystems.mounts()) {
        CHECK_FALSE(mount.mountPoint.empty());
        if (mount.kind != FileSystemType::Real) {
            CHECK_FALSE(mount.hasSpace());
            CHECK(mount.freeBytes == 0);
            CHECK(mount.availBytes == 0);
        }
    }
}

TEST_CASE("mounted ZFS datasets become volumes without their automounted snapshots") {
    std::vector<MountInfo> mounts;
    for (const auto *record : {"42 1 8:1 / / rw - ext4 /dev/sda1 rw",
                               "42 1 0:47 / /tank rw - zfs tank rw",
                               "42 1 0:48 / /tank/data rw - zfs tank/data rw",
                               "42 1 0:48 /sub /srv rw - zfs tank/data rw",
                               "42 1 0:50 / /tank/data/.zfs/snapshot/daily rw - zfs tank/data@daily ro",
                               "42 1 0:51 / /restore rw - zfs tank/data@weekly ro",
                               "42 1 0:5 / /proc rw - proc proc rw"})
        mounts.push_back(lookup(record));
    mounts[1].totalBytes = 1000;
    mounts[1].availBytes = 900;

    std::vector<VolumeInfo> volumes;
    const auto paths = [&] {
        std::vector<std::string> result;
        for (const auto &volume : volumes) {
            CHECK(volume.mounted);
            result.push_back(volume.mountPoint);
        }
        return result;
    };
    SUBCASE("next to lsblk volumes") {
        mountdetail::appendMountedVolumes(mounts, volumes, true);
        CHECK(paths() == std::vector<std::string>{"/tank", "/srv", "/restore"});
        CHECK(volumes[0].devicePath == "tank");
        CHECK(volumes[0].fsType == "zfs");
        CHECK(volumes[0].kind == FileSystemType::Real);
        CHECK(volumes[0].totalBytes == 1000);
        CHECK(volumes[0].availBytes == 900);
    }
    SUBCASE("without lsblk volumes") {
        mountdetail::appendMountedVolumes(mounts, volumes, false);
        CHECK(paths() == std::vector<std::string>{"/", "/tank", "/srv", "/restore"});
    }
}

TEST_CASE("rotational lookup uses the disk's queue for partitions and reports unknown devices") {
    namespace fs = std::filesystem;
    std::string templ = (fs::temp_directory_path() / "ldirstat-sysfs-XXXXXX").string();
    REQUIRE(::mkdtemp(templ.data()) != nullptr);
    const fs::path root = templ;
    const auto disk = [&](const char *name, const char *value) {
        fs::create_directories(root / name / "queue");
        fs::create_directories(root / name / "part1");
        std::ofstream(root / name / "queue/rotational") << value;
    };
    disk("hdd", "1\n");
    disk("ssd", "0\n");
    // The kernel resolves the symlink before "..", as below /sys/dev/block.
    fs::create_directory(root / "block");
    fs::create_directory_symlink(root / "hdd/part1", root / "block/8:1");
    CHECK(mountdetail::readRotational((root / "hdd").string()) == true);
    CHECK(mountdetail::readRotational((root / "ssd").string()) == false);
    CHECK(mountdetail::readRotational((root / "ssd/part1").string()) == false);
    CHECK(mountdetail::readRotational((root / "block/8:1").string()) == true);
    CHECK_FALSE(mountdetail::readRotational((root / "missing").string()).has_value());
    fs::remove_all(root);

    for (const auto *device :
         {"", "tank/data", "server:/export", "//server/share", "tmpfs", "/dev/null", "/dev/ldirstat-missing"})
        CHECK_FALSE(isRotationalDevice(device).has_value());
}
