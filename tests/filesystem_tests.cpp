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

// A mounted filesystem with a measured capacity of 1000 bytes, 400 of them available.
MountInfo mounted(const std::string &device, const std::string &mountPoint, const std::string &fsType = "ext4") {
    auto mount = lookup("42 1 8:1 / " + mountPoint + " rw - " + fsType + ' ' + device + " rw");
    if (mount.kind == FileSystemType::Real) {
        mount.totalBytes = 1000;
        mount.availBytes = 400;
    }
    return mount;
}

struct SysBlock {
    std::string root = (std::filesystem::temp_directory_path() / "ldirstat-sysfs-XXXXXX").string();

    SysBlock() { REQUIRE(::mkdtemp(root.data()) != nullptr); }
    ~SysBlock() {
        std::error_code ignored;
        std::filesystem::remove_all(root, ignored);
    }
    SysBlock(const SysBlock &) = delete;
    SysBlock &operator=(const SysBlock &) = delete;

    void setUuid(const std::string &name, const std::string &uuid) const {
        const auto dir = std::filesystem::path(root) / name / "dm";
        std::filesystem::create_directories(dir);
        std::ofstream(dir / "uuid") << uuid << '\n';
    }
};

struct Lsblk {
    std::vector<DriveInfo> drives;
    std::vector<VolumeInfo> volumes;

    explicit Lsblk(const std::string &rows, const std::vector<MountInfo> &mounts = {}, const std::string &sysBlock = {}) {
        std::istringstream output(rows);
        volumes = mountdetail::mergeVolumes(mounts, output, drives, sysBlock);
    }

    std::vector<std::string> mountPoints() const {
        std::vector<std::string> result;
        for (const auto &volume : volumes)
            result.push_back(volume.mountPoint);
        return result;
    }

    const VolumeInfo &volume(const std::string &path) const {
        for (const auto &volume : volumes)
            if (volume.devicePath == path) return volume;
        FAIL("Missing volume " << path);
        return volumes.front();
    }
};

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
    mounts[2].totalBytes = 1000;
    mounts[2].availBytes = 300;
    mounts[3].totalBytes = 800;
    mounts[3].availBytes = 100;

    std::string rows;
    SUBCASE("next to lsblk volumes") {
        rows =
            "PATH=\"/dev/sda1\" TYPE=\"part\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/\"\n"
            "PATH=\"/dev/sdb1\" TYPE=\"part\" FSTYPE=\"zfs_member\" LABEL=\"tank\"\n";
    }
    SUBCASE("without lsblk volumes") {}
    SUBCASE("a block device also lists the dataset mount point") {
        rows = "PATH=\"/dev/sdc1\" TYPE=\"part\" FSTYPE=\"\" MOUNTPOINTS=\"/tank/data\"\n";
    }

    const Lsblk result(rows, mounts);
    CHECK(result.mountPoints() == std::vector<std::string>{"/", "/tank", "/srv", "/restore"});
    for (const auto &volume : result.volumes)
        CHECK(volume.mounted);
    const auto &tank = result.volume("tank");
    CHECK(tank.fsType == "zfs");
    CHECK(tank.kind == FileSystemType::Real);
    CHECK(tank.totalBytes == 1000);
    CHECK(tank.availBytes == 900);
    const auto &data = result.volume("tank/data");
    CHECK(data.mountPoint == "/srv");
    CHECK(data.totalBytes == 800);
    CHECK(data.availBytes == 100);
    CHECK(data.drivePath.empty());
}

TEST_CASE("ZFS pool membership resolves distinct drives without changing the dataset targets") {
    const std::string devices =
        "PATH=\"/dev/a1\" TYPE=\"part\" PKNAME=\"a\" FSTYPE=\"zfs_member\" LABEL=\"tank\"\n"
        "PATH=\"/dev/a2\" TYPE=\"part\" PKNAME=\"a\" FSTYPE=\"zfs_member\"\n"
        "PATH=\"/dev/a3\" TYPE=\"part\" PKNAME=\"a\" KNAME=\"a3\"\n"
        "PATH=\"/dev/a4\" TYPE=\"part\" PKNAME=\"a\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/local\"\n"
        "PATH=\"/dev/mapper/storage\" KNAME=\"dm-1\" TYPE=\"crypt\" PKNAME=\"a3\" FSTYPE=\"zfs_member\"\n"
        "PATH=\"/dev/a\" TYPE=\"disk\" KNAME=\"a\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/b\" TYPE=\"disk\" KNAME=\"b\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"zfs_member\"\n"
        "PATH=\"/dev/c\" TYPE=\"disk\" KNAME=\"c\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"zfs_member\" LABEL=\"tank\"\n"
        "PATH=\"/dev/missing1\" TYPE=\"part\" PKNAME=\"missing\" FSTYPE=\"zfs_member\"\n";
    const auto pools = [] {
        return std::vector<ZfsPoolDevices>{
            {"tank", {"/dev/a1", "/dev/a1", "/dev/a2", "/dev/b"}},
            {"other", {"/dev/dm-1", "/dev/missing1"}},
            {"unmounted", {"/dev/c"}},
        };
    };
    const std::vector<MountInfo> mounts = {mounted("tank", "/tank", "zfs"),
                                           mounted("tank/home", "/home", "zfs"),
                                           mounted("other@weekly", "/restore", "zfs")};
    std::vector<DriveInfo> drives;
    std::istringstream rows(devices);
    auto volumes = mountdetail::mergeVolumes(mounts, rows, drives, {}, pools);
    REQUIRE(volumes.size() == 4);
    CHECK(volumes[0].drivePath == "/dev/a");
    CHECK(volumes[0].zfsPoolName().empty());
    CHECK(volumes[1].zfsPoolName() == "tank");
    CHECK(volumes[2].zfsPoolName() == "tank");
    CHECK(volumes[3].zfsPoolName() == "other");
    for (const auto &volume : volumes)
        if (volume.fsType == "zfs") CHECK(volume.drivePath.empty());
    REQUIRE(drives.size() == 3);
    REQUIRE(drives[0].zfsPools.size() == 2);
    CHECK(drives[0].zfsPools[0].name == "tank");
    CHECK(drives[0].zfsPools[0].complete);
    CHECK(drives[0].zfsPools[1].name == "other");
    CHECK_FALSE(drives[0].zfsPools[1].complete);
    REQUIRE(drives[1].zfsPools.size() == 1);
    CHECK(drives[1].zfsPools[0].name == "tank");
    CHECK(drives[1].zfsPools[0].complete);
    CHECK(drives[2].zfsPools.empty());

    std::istringstream conflicting(devices);
    volumes = mountdetail::mergeVolumes(mounts, conflicting, drives, {}, [] {
        return std::vector<ZfsPoolDevices>{{"tank", {"/dev/a1", "/dev/b"}}, {"other", {"/dev/b", "/dev/a4"}}};
    });
    REQUIRE(drives.size() == 3);
    REQUIRE(drives[0].zfsPools.size() == 1);
    CHECK_FALSE(drives[0].zfsPools[0].complete);
    CHECK(drives[1].zfsPools.empty());
    CHECK(volumes.size() == 4);

    std::istringstream unavailable(devices);
    volumes = mountdetail::mergeVolumes(mounts, unavailable, drives, {});
    REQUIRE(volumes.size() == 4);
    CHECK(volumes[2].mountPoint == "/home");
    for (const auto &drive : drives)
        CHECK(drive.zfsPools.empty());
}

TEST_CASE("filesystems on a disk and its partitions are linked to that drive") {
    const std::string disk =
        "PATH=\"/dev/nvme0n1\" KNAME=\"nvme0n1\" PKNAME=\"\" TYPE=\"disk\" SUBSYSTEMS=\"block:nvme:pci\" FSTYPE=\"\" LABEL=\"\" "
        "UUID=\"\" MOUNTPOINTS=\"\" "
        "SIZE=\"1000204886016\" RM=\"0\" HOTPLUG=\"0\" RO=\"0\" MODEL=\"Samsung\\x20SSD 980 PRO   \"\n"; // lsblk pads a name from sysfs
    const std::string partitions =
        "PATH=\"/dev/nvme0n1p1\" KNAME=\"nvme0n1p1\" PKNAME=\"nvme0n1\" TYPE=\"part\" FSTYPE=\"ext4\" LABEL=\"System\" "
        "UUID=\"a\" MOUNTPOINTS=\"/\" SIZE=\"1000\" RM=\"0\" HOTPLUG=\"0\" RO=\"0\" MODEL=\"\"\n"
        "PATH=\"/dev/nvme0n1p2\" KNAME=\"nvme0n1p2\" PKNAME=\"nvme0n1\" TYPE=\"part\" FSTYPE=\"xfs\" LABEL=\"\" "
        "UUID=\"b\" MOUNTPOINTS=\"/srv/home\\x0a/home\" SIZE=\"2000\" RM=\"0\" HOTPLUG=\"0\" RO=\"0\" MODEL=\"\"\n"
        "PATH=\"/dev/nvme0n1p3\" KNAME=\"nvme0n1p3\" PKNAME=\"nvme0n1\" TYPE=\"part\" FSTYPE=\"swap\" "
        "MOUNTPOINTS=\"[SWAP]\" SIZE=\"3000\"\n";
    std::string rows;
    SUBCASE("the disk comes first") {
        rows = disk + partitions;
    }
    SUBCASE("the disk comes last") {
        rows = partitions + disk;
    }
    auto root = lookup("42 1 259:1 / / rw - ext4 /dev/nvme0n1p1 rw");
    root.totalBytes = 900;
    root.availBytes = 300;

    const Lsblk result(rows, {root});
    REQUIRE(result.drives.size() == 1);
    CHECK(result.drives[0].devicePath == "/dev/nvme0n1");
    CHECK(result.drives[0].model == "Samsung SSD 980 PRO");
    CHECK(result.drives[0].sizeBytes == 1000204886016);

    REQUIRE(result.volumes.size() == 2);
    const auto &system = result.volume("/dev/nvme0n1p1");
    CHECK(system.drivePath == "/dev/nvme0n1");
    CHECK(system.mounted);
    CHECK(system.mountPoint == "/");
    CHECK(system.fsType == "ext4");
    CHECK(system.label == "System");
    CHECK(system.sizeBytes == 1000);
    CHECK(system.totalBytes == 900);
    CHECK(system.availBytes == 300);
    const auto &home = result.volume("/dev/nvme0n1p2");
    CHECK(home.drivePath == "/dev/nvme0n1");
    CHECK(home.mountPoint == "/home");
    CHECK(home.sizeBytes == 2000);
}

TEST_CASE("drive attributes come from the physical disk even when no filesystem is recognized") {
    const Lsblk result(
        "PATH=\"/dev/nvme0n1\" KNAME=\"nvme0n1\" TYPE=\"disk\" SUBSYSTEMS=\"block:nvme:pci\" "
        "VENDOR=\"  Example   \" MODEL=\"Fast\\x20Drive   \" SIZE=\"1000204886016\" TRAN=\"nvme\" ROTA=\"0\" RM=\"0\"\n"
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" "
        "VENDOR=\"Example\" MODEL=\"Backup\" SIZE=\"2048\" TRAN=\"sata\" ROTA=\"1\" RM=\"0\"\n"
        "PATH=\"/dev/sdb\" KNAME=\"sdb\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:usb:pci\" "
        "VENDOR=\"Other\" MODEL=\"Backup\" SIZE=\"1024\" TRAN=\" usb \" ROTA=\"0\" RM=\"1\"\n"
        "PATH=\"/dev/sdb1\" PKNAME=\"sdb\" TYPE=\"part\" FSTYPE=\"ext4\" RM=\"0\" ROTA=\"1\"\n");
    REQUIRE(result.drives.size() == 3);
    const auto &nvme = result.drives[0];
    CHECK(nvme.devicePath == "/dev/nvme0n1");
    CHECK(nvme.vendor == "Example");
    CHECK(nvme.model == "Fast Drive");
    CHECK(nvme.sizeBytes == 1000204886016);
    CHECK(nvme.transport == "nvme");
    CHECK(nvme.rotational == false);
    CHECK(nvme.removable == false);
    const auto &sata = result.drives[1];
    CHECK(sata.transport == "sata");
    CHECK(sata.rotational == true);
    CHECK(sata.removable == false);
    const auto &usb = result.drives[2];
    CHECK(usb.devicePath == "/dev/sdb");
    CHECK(usb.model == sata.model);
    CHECK(usb.transport == "usb");
    CHECK(usb.rotational == false);
    CHECK(usb.removable == true);
    REQUIRE(result.volumes.size() == 1);
    CHECK(result.volumes.front().drivePath == "/dev/sdb");
    CHECK_FALSE(result.volumes.front().removable);
}

TEST_CASE("sparse and repeated drive rows keep known attributes and leave missing flags unknown") {
    const Lsblk result(
        "PATH=\"/dev/sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" SIZE=\"1024\" FSTYPE=\"ext4\" "
        "VENDOR=\"  \" RM=\"yes\" ROTA=\"2\" HOTPLUG=\"1\"\n"
        "PATH=\"/dev/sda1\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"xfs\"\n"
        "PATH=\"/dev/sdb\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" MODEL=\"B\" RM=\"0\" ROTA=\"\"\n"
        "PATH=\"/dev/sdb\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" KNAME=\"sdb\" TRAN=\"sata\" SIZE=\"2048\"\n");
    REQUIRE(result.drives.size() == 2);
    const auto &sparse = result.drives.front();
    CHECK(sparse.devicePath == "/dev/sda");
    CHECK(sparse.sizeBytes == 1024);
    CHECK(sparse.model.empty());
    CHECK(sparse.vendor.empty());
    CHECK(sparse.transport.empty());
    CHECK_FALSE(sparse.removable.has_value());
    CHECK_FALSE(sparse.rotational.has_value());
    CHECK(result.volume("/dev/sda").drivePath == "/dev/sda");
    CHECK(result.volume("/dev/sda1").drivePath.empty());
    const auto &repeated = result.drives.back();
    CHECK(repeated.model == "B");
    CHECK(repeated.transport == "sata");
    CHECK(repeated.sizeBytes == 2048);
    CHECK(repeated.removable == false);
    CHECK_FALSE(repeated.rotational.has_value());
}

TEST_CASE("only a filesystem on a single known disk is linked to a drive") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-LUKS2-test-luks");
    const Lsblk result(
        "PATH=\"/dev/sda\" KNAME=\"sda\" PKNAME=\"\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"exfat\" SIZE=\"64\" "
        "MODEL=\"   \"\n"
        "PATH=\"/dev/sdb\" KNAME=\"sdb\" PKNAME=\"\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"\" SIZE=\"\" "
        "MODEL=\"B\"\n"
        "PATH=\"/dev/sdc\" KNAME=\"sdc\" PKNAME=\"\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"\" SIZE=\"64\" "
        "MODEL=\"C\"\n"
        "PATH=\"/dev/sdb1\" KNAME=\"sdb1\" PKNAME=\"sdb\" TYPE=\"part\" FSTYPE=\"crypto_LUKS\"\n"
        "PATH=\"/dev/mapper/luks\" KNAME=\"dm-0\" PKNAME=\"sdb1\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/mapper/vg-lv\" KNAME=\"dm-1\" PKNAME=\"sdb\" TYPE=\"lvm\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/md0\" KNAME=\"md0\" PKNAME=\"sdb\" TYPE=\"raid1\" FSTYPE=\"xfs\"\n"
        "PATH=\"/dev/md0\" KNAME=\"md0\" PKNAME=\"sdc\" TYPE=\"raid1\" FSTYPE=\"xfs\"\n"
        "PATH=\"/dev/md1p1\" KNAME=\"md1p1\" PKNAME=\"md1\" TYPE=\"part\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/loop0\" KNAME=\"loop0\" PKNAME=\"\" TYPE=\"loop\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/orphan1\" KNAME=\"orphan1\" PKNAME=\"\" TYPE=\"part\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/shared1\" KNAME=\"shared1\" PKNAME=\"sdb\" TYPE=\"part\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/shared1\" KNAME=\"shared1\" PKNAME=\"sdc\" TYPE=\"part\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/sdb2\" KNAME=\"sdb2\" PKNAME=\"sdb\" TYPE=\"part\" FSTYPE=\"btrfs\" UUID=\"pool\"\n"
        "PATH=\"/dev/sdc2\" KNAME=\"sdc2\" PKNAME=\"sdc\" TYPE=\"part\" FSTYPE=\"btrfs\" UUID=\"pool\"\n"
        "PATH=\"/dev/sdc3\" KNAME=\"sdc3\" PKNAME=\"sdc\" TYPE=\"part\" FSTYPE=\"btrfs\" UUID=\"single\"\n"
        "PATH=\"/dev/sdc4\" KNAME=\"sdc4\" PKNAME=\"sdc\" TYPE=\"part\" FSTYPE=\"btrfs\" UUID=\"\"\n",
        {},
        sys.root);
    REQUIRE(result.drives.size() == 3);
    CHECK(result.drives[0].model.empty());
    CHECK(result.drives[1].sizeBytes == 0);

    CHECK(result.volume("/dev/sda").drivePath == "/dev/sda");
    CHECK_FALSE(result.volume("/dev/sda").encrypted);
    CHECK_FALSE(result.volume("/dev/sda").lvm);
    const auto &encrypted = result.volume("/dev/mapper/luks");
    CHECK(encrypted.drivePath == "/dev/sdb");
    CHECK(encrypted.encrypted);
    CHECK_FALSE(encrypted.lvm);
    const auto &logical = result.volume("/dev/mapper/vg-lv");
    CHECK(logical.drivePath == "/dev/sdb");
    CHECK_FALSE(logical.encrypted);
    CHECK(logical.lvm);
    CHECK(result.volume("/dev/sdc3").drivePath == "/dev/sdc");
    const std::vector<std::string> unlinked =
        {"/dev/md0", "/dev/md1p1", "/dev/loop0", "/dev/orphan1", "/dev/shared1", "/dev/sdb2", "/dev/sdc2", "/dev/sdc4"};
    for (const auto &path : unlinked) {
        CAPTURE(path);
        CHECK(result.volume(path).drivePath.empty());
    }
    CHECK(result.volumes.size() == unlinked.size() + 4);
}

TEST_CASE("the device mapper UUID distinguishes encryption from integrity-only mappings") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-VERITY-test-verified");
    sys.setUuid("dm-1", "CRYPT-INTEGRITY-test-checked");
    sys.setUuid("dm-2", "CRYPT-LUKS2-test-secret");
    sys.setUuid("dm-3", "CRYPT-UNKNOWN-test-unknown");
    const Lsblk result(
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/mapper/verified\" KNAME=\"dm-0\" PKNAME=\"sda\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/mapper/checked\" KNAME=\"dm-1\" PKNAME=\"sda\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/mapper/secret\" KNAME=\"dm-2\" PKNAME=\"sda\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/mapper/unknown\" KNAME=\"dm-3\" PKNAME=\"sda\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/mapper/missing\" KNAME=\"dm-4\" PKNAME=\"sda\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n",
        {},
        sys.root);
    REQUIRE(result.volumes.size() == 5);
    for (const auto &volume : result.volumes) {
        CAPTURE(volume.devicePath);
        CHECK(volume.encrypted == (volume.devicePath == "/dev/mapper/secret"));
        CHECK(volume.drivePath == "/dev/sda");
    }
}

TEST_CASE("verity inherits the storage shared by its data and hash volumes") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-LUKS2-test-pv");
    sys.setUuid("dm-3", "CRYPT-VERITY-test-verified");
    const Lsblk result(
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/mapper/pv\" KNAME=\"dm-0\" PKNAME=\"sda\" TYPE=\"crypt\"\n"
        "PATH=\"/dev/mapper/data\" KNAME=\"dm-1\" PKNAME=\"dm-0\" TYPE=\"lvm\"\n"
        "PATH=\"/dev/mapper/hash\" KNAME=\"dm-2\" PKNAME=\"dm-0\" TYPE=\"lvm\"\n"
        "PATH=\"/dev/mapper/verified\" KNAME=\"dm-3\" PKNAME=\"dm-1\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/mapper/verified\" KNAME=\"dm-3\" PKNAME=\"dm-2\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n",
        {},
        sys.root);
    REQUIRE(result.volumes.size() == 1);
    const auto &verified = result.volume("/dev/mapper/verified");
    CHECK(verified.encrypted);
    CHECK(verified.lvm);
    CHECK(verified.drivePath == "/dev/sda");
}

TEST_CASE("encrypted logical volumes keep their filesystem and drive in either layer order") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-LUKS2-test-pv");
    sys.setUuid("dm-4", "CRYPT-LUKS1-test-archive");
    const std::string disk =
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/sda1\" KNAME=\"sda1\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"crypto_LUKS\"\n"
        "PATH=\"/dev/sda2\" KNAME=\"sda2\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"LVM2_member\"\n"
        "PATH=\"/dev/sda3\" KNAME=\"sda3\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"crypto_LUKS\"\n"; // locked
    const std::string mappings =
        "PATH=\"/dev/mapper/home\" KNAME=\"dm-1\" PKNAME=\"dm-0\" TYPE=\"lvm\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/home\"\n"
        "PATH=\"/dev/mapper/data\" KNAME=\"dm-2\" PKNAME=\"dm-0\" TYPE=\"lvm\" FSTYPE=\"xfs\"\n"
        "PATH=\"/dev/mapper/pv\" KNAME=\"dm-0\" PKNAME=\"sda1\" TYPE=\"crypt\" FSTYPE=\"LVM2_member\"\n"
        "PATH=\"/dev/mapper/lv\" KNAME=\"dm-3\" PKNAME=\"sda2\" TYPE=\"lvm\" FSTYPE=\"crypto_LUKS\"\n"
        "PATH=\"/dev/mapper/archive\" KNAME=\"dm-4\" PKNAME=\"dm-3\" TYPE=\"crypt\" FSTYPE=\"ext4\"\n";
    const Lsblk result(mappings + disk + mappings, {mounted("/dev/dm-1", "/home")}, sys.root);
    REQUIRE(result.volumes.size() == 3);
    for (const auto &volume : result.volumes) {
        CAPTURE(volume.devicePath);
        CHECK(volume.encrypted);
        CHECK(volume.lvm);
        CHECK(volume.drivePath == "/dev/sda");
    }
    const auto &home = result.volume("/dev/mapper/home");
    CHECK(home.mountPoint == "/home");
    CHECK(home.availBytes == 400);
    CHECK_FALSE(result.volume("/dev/mapper/data").mounted);
    CHECK_FALSE(result.volume("/dev/mapper/archive").mounted);
}

TEST_CASE("a thin logical volume inherits the encrypted drive shared by pool data and metadata") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-LUKS2-test-pv");
    const Lsblk result(
        "PATH=\"/dev/mapper/vg-root\" KNAME=\"dm-4\" PKNAME=\"dm-3\" TYPE=\"lvm\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/\"\n"
        "PATH=\"/dev/mapper/vg-pool-tpool\" KNAME=\"dm-3\" PKNAME=\"dm-1\" TYPE=\"lvm\"\n"
        "PATH=\"/dev/mapper/vg-pool_tmeta\" KNAME=\"dm-1\" PKNAME=\"dm-0\" TYPE=\"lvm\"\n"
        "PATH=\"/dev/mapper/vg-pool-tpool\" KNAME=\"dm-3\" PKNAME=\"dm-2\" TYPE=\"lvm\"\n"
        "PATH=\"/dev/mapper/vg-pool_tdata\" KNAME=\"dm-2\" PKNAME=\"dm-0\" TYPE=\"lvm\"\n"
        "PATH=\"/dev/mapper/pv\" KNAME=\"dm-0\" PKNAME=\"sda1\" TYPE=\"crypt\" FSTYPE=\"LVM2_member\"\n"
        "PATH=\"/dev/sda1\" KNAME=\"sda1\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"crypto_LUKS\"\n"
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n",
        {},
        sys.root);
    REQUIRE(result.volumes.size() == 1);
    const auto &root = result.volume("/dev/mapper/vg-root");
    CHECK(root.mountPoint == "/");
    CHECK(root.encrypted);
    CHECK(root.lvm);
    CHECK(root.drivePath == "/dev/sda");
}

TEST_CASE("a logical volume inherits encryption and drive ownership independently across all parents") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-LUKS2-test-first");
    sys.setUuid("dm-1", "CRYPT-LUKS2-test-second");
    std::string rows =
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/sdb\" KNAME=\"sdb\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/sda1\" KNAME=\"sda1\" PKNAME=\"sda\" TYPE=\"part\"\n"
        "PATH=\"/dev/sda2\" KNAME=\"sda2\" PKNAME=\"sda\" TYPE=\"part\"\n"
        "PATH=\"/dev/sdb1\" KNAME=\"sdb1\" PKNAME=\"sdb\" TYPE=\"part\"\n"
        "PATH=\"/dev/mapper/first\" KNAME=\"dm-0\" PKNAME=\"sda1\" TYPE=\"crypt\"\n";
    const auto volume = [](const std::string &parent) {
        return "PATH=\"/dev/mapper/data\" KNAME=\"dm-2\" PKNAME=\"" + parent + "\" TYPE=\"lvm\" FSTYPE=\"ext4\"\n";
    };
    rows += volume("dm-0");
    bool encrypted = false;
    std::string drive;
    SUBCASE("two encrypted partitions on one disk") {
        rows += "PATH=\"/dev/mapper/second\" KNAME=\"dm-1\" PKNAME=\"sda2\" TYPE=\"crypt\"\n" + volume("dm-1");
        encrypted = true;
        drive = "/dev/sda";
    }
    SUBCASE("two encrypted disks") {
        rows += "PATH=\"/dev/mapper/second\" KNAME=\"dm-1\" PKNAME=\"sdb1\" TYPE=\"crypt\"\n" + volume("dm-1");
        encrypted = true;
    }
    SUBCASE("only one encrypted partition on the same disk") {
        rows += volume("sda2");
        drive = "/dev/sda";
    }
    SUBCASE("an empty parent alongside a known one") {
        rows += volume("");
    }
    SUBCASE("a cyclic branch alongside a known one") {
        rows += "PATH=\"/dev/mapper/second\" KNAME=\"dm-1\" PKNAME=\"dm-2\" TYPE=\"crypt\"\n" + volume("dm-1");
    }
    const Lsblk result(rows, {}, sys.root);
    REQUIRE(result.volumes.size() == 1);
    const auto &data = result.volume("/dev/mapper/data");
    CHECK(data.lvm);
    CHECK(data.encrypted == encrypted);
    CHECK(data.drivePath == drive);
}

TEST_CASE("incomplete or conflicting device relationships retain only supported properties") {
    const SysBlock sys;
    sys.setUuid("dm-0", "CRYPT-LUKS2-test-pv");
    const std::string volume =
        "PATH=\"/dev/mapper/data\" KNAME=\"dm-1\" PKNAME=\"dm-0\" TYPE=\"lvm\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/data\"\n";
    const std::string parent = "PATH=\"/dev/mapper/pv\" KNAME=\"dm-0\" PKNAME=\"sda1\" TYPE=\"crypt\"\n";
    std::string rows = volume;
    bool encrypted = false;
    SUBCASE("missing parent") {}
    SUBCASE("missing partition beyond a known encrypted layer") {
        rows += parent;
        encrypted = true;
    }
    SUBCASE("two parents of the logical volume, only one encrypted") {
        rows += parent + "PATH=\"/dev/mapper/data\" KNAME=\"dm-1\" PKNAME=\"sdb1\" TYPE=\"lvm\" FSTYPE=\"ext4\"\n";
    }
    SUBCASE("two devices with the same kernel name") {
        rows += parent + "PATH=\"/dev/mapper/other\" KNAME=\"dm-0\" TYPE=\"lvm\"\n";
    }
    SUBCASE("cyclic relationship") {
        rows += "PATH=\"/dev/mapper/pv\" KNAME=\"dm-0\" PKNAME=\"dm-1\" TYPE=\"crypt\"\n";
    }
    const Lsblk result(rows, {mounted("/dev/mapper/data", "/data"), mounted("/dev/mapper/luks-vg", "/other")}, sys.root);
    REQUIRE(result.volumes.size() == 2);
    const auto &data = result.volume("/dev/mapper/data");
    CHECK(data.mountPoint == "/data");
    CHECK(data.drivePath.empty());
    CHECK(data.lvm);
    CHECK(data.encrypted == encrypted);
    const auto &other = result.volume("/dev/mapper/luks-vg");
    CHECK_FALSE(other.encrypted);
    CHECK_FALSE(other.lvm);
}

TEST_CASE("a Btrfs member identifies its drive without claiming exclusive ownership") {
    const Lsblk result(
        "PATH=\"/dev/sda1\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"btrfs\" UUID=\"pool\" MOUNTPOINTS=\"/data\"\n"
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\"\n"
        "PATH=\"/dev/sdb\" KNAME=\"sdb\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"btrfs\" UUID=\"pool\"\n"
        "PATH=\"/dev/sdc\" KNAME=\"sdc\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"btrfs\" UUID=\"\"\n"
        "PATH=\"/dev/sdd\" KNAME=\"sdd\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"btrfs\" UUID=\"single\"\n");
    REQUIRE(result.drives.size() == 4);
    CHECK(result.drives[0].hasUnassignedFileSystem);
    CHECK(result.drives[1].hasUnassignedFileSystem);
    CHECK(result.drives[2].hasUnassignedFileSystem);
    CHECK_FALSE(result.drives[3].hasUnassignedFileSystem);
    CHECK(result.volume("/dev/sda1").mountPoint == "/data");
    CHECK(result.volume("/dev/sda1").drivePath.empty());
    CHECK(result.volume("/dev/sdb").drivePath.empty());
    CHECK(result.volume("/dev/sdc").drivePath.empty());
    CHECK(result.volume("/dev/sdd").drivePath == "/dev/sdd");
}

TEST_CASE("mounted filesystems that lsblk misses stay next to the ones it reports") {
    const std::string disk = "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" MODEL=\"A\"\n";
    const std::string system =
        "PATH=\"/dev/sda1\" KNAME=\"sda1\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"ext4\" LABEL=\"System\" "
        "UUID=\"a\" MOUNTPOINTS=\"/\" SIZE=\"2000\"\n";
    std::vector<MountInfo> mounts = {mounted("/dev/sda1", "/"), mounted("/dev/sdb1", "/home", "xfs")};
    std::vector<std::string> expected = {"/", "/home"};
    std::string rows = disk + system;
    SUBCASE("without a row") {}
    SUBCASE("with a malformed row") {
        rows = disk + "PATH=\"/dev/sdb1\" TYPE=\"part\" FSTYPE=\"xfs\" MOUNTPOINTS=\"/ho\n" + system;
    }
    SUBCASE("with network, ZFS and snapshot mounts") {
        mounts.push_back(mounted("server:/share", "/share", "nfs4"));
        mounts.push_back(mounted("tank/home", "/home", "zfs")); // hides the filesystem below it
        mounts.push_back(mounted("tank/home@daily", "/home/.zfs/snapshot/daily", "zfs"));
        expected = {"/share", "/", "/home", "/home"};
    }

    const Lsblk result(rows, mounts);
    CHECK(result.mountPoints() == expected);
    REQUIRE(result.drives.size() == 1);
    CHECK(result.drives[0].model == "A");
    const auto &reported = result.volume("/dev/sda1");
    CHECK(reported.drivePath == "/dev/sda");
    CHECK(reported.label == "System");
    CHECK(reported.uuid == "a");
    CHECK(reported.sizeBytes == 2000);
    CHECK(reported.availBytes == 400);
    const auto &missed = result.volume("/dev/sdb1");
    CHECK(missed.drivePath.empty());
    CHECK(missed.mounted);
    CHECK(missed.fsType == "xfs");
    CHECK(missed.totalBytes == 1000);
    CHECK(missed.availBytes == 400);
    if (mounts.size() > 2) {
        CHECK(result.volume("tank/home").mounted);
        CHECK(result.volume("server:/share").kind == FileSystemType::Network);
        CHECK(result.volume("server:/share").totalBytes == 0);
    }
}

TEST_CASE("without lsblk output the mounted filesystems are listed alone") {
    const Lsblk result("", {mounted("/dev/sda1", "/"), mounted("/dev/sdb1", "/home"), mounted("proc", "/proc", "proc")});
    CHECK(result.drives.empty());
    CHECK(result.mountPoints() == std::vector<std::string>{"/", "/home"});
    for (const auto &volume : result.volumes)
        CHECK(volume.drivePath.empty());
}

TEST_CASE("a mounted partition without a type from lsblk stays below its drive") {
    const Lsblk result(
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"\"\n"
        "PATH=\"/dev/sda1\" KNAME=\"sda1\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"\" MOUNTPOINTS=\"/\"\n"
        "PATH=\"/dev/sda2\" KNAME=\"sda2\" PKNAME=\"sda\" TYPE=\"part\" FSTYPE=\"\" MOUNTPOINTS=\"\"\n",
        {mounted("/dev/sda1", "/", "xfs")});
    REQUIRE(result.volumes.size() == 1);
    CHECK(result.volumes[0].devicePath == "/dev/sda1");
    CHECK(result.volumes[0].drivePath == "/dev/sda");
    CHECK(result.volumes[0].fsType == "xfs");
    CHECK(result.volumes[0].availBytes == 400);
}

TEST_CASE("a device with several mounts or names is listed once") {
    const std::string row = "PATH=\"/dev/sda1\" TYPE=\"part\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/srv/data\\x0a/data\"\n";
    std::string device = "/dev/sda1";
    std::string rows;
    SUBCASE("without a row") {}
    SUBCASE("with a row") {
        rows = row;
    }
    SUBCASE("with a repeated row") {
        rows = row + row;
    }
    SUBCASE("with another name in the mount table") {
        rows = row;
        device = "/dev/root";
    }
    const Lsblk result(rows, {mounted(device, "/srv/data"), mounted(device, "/data")});
    REQUIRE(result.volumes.size() == 1);
    CHECK(result.volumes[0].devicePath == "/dev/sda1");
    CHECK(result.volumes[0].mountPoint == "/data");
    CHECK(result.volumes[0].totalBytes == 1000);
    CHECK(result.volumes[0].availBytes == 400);
}

TEST_CASE("eMMC boot areas belong to the same chip as the main disk") {
    const Lsblk result(
        "PATH=\"/dev/mmcblk0\" KNAME=\"mmcblk0\" TYPE=\"disk\" SUBSYSTEMS=\"block:mmc:platform\" SIZE=\"32000000000\"\n"
        "PATH=\"/dev/mmcblk0p1\" KNAME=\"mmcblk0p1\" PKNAME=\"mmcblk0\" TYPE=\"part\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/\"\n"
        "PATH=\"/dev/mmcblk0boot0\" KNAME=\"mmcblk0boot0\" TYPE=\"disk\" SUBSYSTEMS=\"block:mmc:platform\" SIZE=\"4194304\"\n"
        "PATH=\"/dev/mmcblk0boot1\" KNAME=\"mmcblk0boot1\" TYPE=\"disk\" SUBSYSTEMS=\"block:mmc:platform\" SIZE=\"4194304\"\n");
    REQUIRE(result.drives.size() == 1);
    CHECK(result.drives.front().devicePath == "/dev/mmcblk0");
    REQUIRE(result.volumes.size() == 1);
    CHECK(result.volume("/dev/mmcblk0p1").drivePath == "/dev/mmcblk0");
}

TEST_CASE("virtual disks are not drives but keep their filesystems") {
    const Lsblk result(
        "PATH=\"/dev/sda\" KNAME=\"sda\" TYPE=\"disk\" SUBSYSTEMS=\"block:scsi:pci\" FSTYPE=\"ext4\"\n"
        // An NVMe drive with native multipath is below /sys/devices/virtual too.
        "PATH=\"/dev/nvme0n1\" KNAME=\"nvme0n1\" TYPE=\"disk\" SUBSYSTEMS=\"block:nvme-subsystem\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/zram0\" KNAME=\"zram0\" TYPE=\"disk\" SUBSYSTEMS=\"block\" FSTYPE=\"ext4\" MOUNTPOINTS=\"/ram\"\n"
        "PATH=\"/dev/zd0\" KNAME=\"zd0\" TYPE=\"disk\" SUBSYSTEMS=\"block\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/nbd0\" KNAME=\"nbd0\" TYPE=\"disk\" SUBSYSTEMS=\"block\" FSTYPE=\"\"\n"
        "PATH=\"/dev/nbd0p1\" KNAME=\"nbd0p1\" PKNAME=\"nbd0\" TYPE=\"part\" SUBSYSTEMS=\"block\" FSTYPE=\"ext4\"\n"
        "PATH=\"/dev/unknown\" KNAME=\"unknown\" TYPE=\"disk\" SUBSYSTEMS=\"\" FSTYPE=\"ext4\"\n");
    REQUIRE(result.drives.size() == 2);
    CHECK(result.volume("/dev/sda").drivePath == "/dev/sda");
    CHECK(result.volume("/dev/nvme0n1").drivePath == "/dev/nvme0n1");
    for (const std::string &path : std::vector<std::string>{"/dev/zram0", "/dev/zd0", "/dev/nbd0p1", "/dev/unknown"}) {
        CAPTURE(path);
        CHECK(result.volume(path).drivePath.empty());
    }
    CHECK(result.volume("/dev/zram0").mountPoint == "/ram");
}

TEST_CASE("rotational lookup uses the disk's queue for partitions and reports unknown devices") {
    namespace fs = std::filesystem;
    const SysBlock sys;
    const fs::path root = sys.root;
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

    for (const auto *device :
         {"", "tank/data", "server:/export", "//server/share", "tmpfs", "/dev/null", "/dev/ldirstat-missing"})
        CHECK_FALSE(isRotationalDevice(device).has_value());
}
