#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ldirstat {

enum class FileSystemType : uint8_t {
    Real,
    Network,
    Virtual,
    Temporary,
    Special,
    Unknown,
};

struct MountInfo {
    std::string device;
    std::string mountPoint;
    std::string fsType;
    FileSystemType kind = FileSystemType::Unknown;
    uint64_t totalBytes = 0;
    uint64_t availBytes = 0;
    uint64_t freeBytes = 0;
    uint64_t totalInodes = 0;
    uint64_t freeInodes = 0;
    bool readOnly = false;

    bool isLocal() const { return kind == FileSystemType::Real || kind == FileSystemType::Temporary; }
    bool hasSpace() const { return totalBytes > 0; }
    uint64_t usedBytes() const { return totalBytes > freeBytes ? totalBytes - freeBytes : 0; }
    uint64_t reservedBytes() const { return freeBytes > availBytes ? freeBytes - availBytes : 0; }
};

// Path resolution can block. Query only on a worker.
MountInfo queryMountInfo(const std::string &path);

// Whether the kernel reports a mount's block device as rotational. Empty when unknown, for example for
// network, ZFS and in-memory filesystems. Btrfs on several disks reports only the listed one.
std::optional<bool> isRotationalDevice(const std::string &devicePath);

struct VolumeInfo {
    std::string devicePath;
    std::string mountPoint;
    std::string fsType;
    std::string label;
    std::string uuid;
    FileSystemType kind = FileSystemType::Unknown;
    uint64_t sizeBytes = 0;
    uint64_t totalBytes = 0;
    uint64_t availBytes = 0;
    bool mounted = false;
    bool removable = false;
    bool hotplug = false;
    bool readOnly = false;
    std::string drivePath; // the DriveInfo it is stored on; empty when unknown or not a single drive
    // Positive evidence from the device stack. A false flag means the layer was not detected.
    bool encrypted = false;
    bool lvm = false;

    // The full dataset name stays in devicePath, including any explicitly mounted snapshot.
    std::string_view zfsPoolName() const {
        if (!mounted || fsType != "zfs") return {};
        return std::string_view(devicePath).substr(0, devicePath.find_first_of("/@"));
    }
};

// Imported pools as reported by an optional, read-only discovery tool. Paths can name partitions or mappings.
struct ZfsPoolDevices {
    std::string name;
    std::vector<std::string> devicePaths;
    bool complete = true;
};
using ZfsPoolReader = std::vector<ZfsPoolDevices> (*)();

struct DriveInfo {
    std::string devicePath;
    std::string model;      // empty when unknown
    uint64_t sizeBytes = 0; // 0 when unknown
    std::string vendor;
    std::string transport;
    std::optional<bool> rotational;
    std::optional<bool> removable;
    bool hasUnassignedFileSystem = false; // A recognized filesystem here may span multiple drives.
    struct PoolMembership {
        std::string name;
        bool complete = false; // Every backing device in this pool resolved to a physical drive.
    };
    std::vector<PoolMembership> zfsPools;
};

// Reads mounted filesystems and a unified welcome-screen volume list.
class FileSystems {
public:
    // Reads /proc/self/mountinfo, lsblk and device mapper UUIDs from sysfs.
    // Calls readPools only when both a mounted ZFS dataset and physical drives are present.
    // Skips stat/statvfs on network mounts so a stalled share cannot block.
    void refresh(ZfsPoolReader readPools = nullptr);

    // Compatibility wrapper for existing callers.
    void readMounts();

    const VolumeInfo *findVolumeByDevice(std::string_view devicePath) const;

    const std::vector<MountInfo> &mounts() const { return mounts_; }
    const std::vector<VolumeInfo> &volumes() const { return volumes_; }
    // The physical drives that lsblk lists, in its order. Empty when lsblk fails.
    const std::vector<DriveInfo> &drives() const { return drives_; }

    static FileSystemType classifyFileSystem(std::string_view fsType);

private:
    std::vector<MountInfo> mounts_;
    std::vector<VolumeInfo> volumes_;
    std::vector<DriveInfo> drives_;
};

} // namespace ldirstat
