#include "filesystem.h"
#include "mountinfo_p.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/sysmacros.h>
#include <unistd.h>

namespace ldirstat {

namespace {

bool isOctalDigit(char ch) {
    return ch >= '0' && ch <= '7';
}

int hexDigitValue(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return -1;
}

std::string decodeProcMountField(std::string_view input) {
    std::string output;
    output.reserve(input.size());

    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '\\' && i + 3 < input.size() && isOctalDigit(input[i + 1]) && isOctalDigit(input[i + 2])
            && isOctalDigit(input[i + 3])) {
            const int value = ((input[i + 1] - '0') << 6) | ((input[i + 2] - '0') << 3) | (input[i + 3] - '0');
            output.push_back(static_cast<char>(value));
            i += 3;
            continue;
        }

        output.push_back(input[i]);
    }

    return output;
}

std::string decodeLsblkValue(std::string_view input) {
    std::string output;
    output.reserve(input.size());

    for (size_t i = 0; i < input.size(); ++i) {
        if (input[i] != '\\') {
            output.push_back(input[i]);
            continue;
        }

        if (i + 3 < input.size() && input[i + 1] == 'x') {
            const int hi = hexDigitValue(input[i + 2]);
            const int lo = hexDigitValue(input[i + 3]);
            if (hi >= 0 && lo >= 0) {
                output.push_back(static_cast<char>((hi << 4) | lo));
                i += 3;
                continue;
            }
        }

        if (i + 1 >= input.size()) {
            output.push_back('\\');
            continue;
        }

        const char escape = input[++i];
        switch (escape) {
        case 'n': output.push_back('\n'); break;
        case 't': output.push_back('\t'); break;
        case '\\': output.push_back('\\'); break;
        case '"': output.push_back('"'); break;
        default: output.push_back(escape); break;
        }
    }

    return output;
}

bool betterMountPoint(std::string_view candidate, std::string_view current) {
    if (candidate.empty()) return false;
    if (current.empty()) return true;
    return candidate.size() < current.size();
}

std::optional<uint64_t> parseNumber(std::string_view text) {
    if (text.empty()) return std::nullopt;
    uint64_t value = 0;
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size()) return std::nullopt;
    return value;
}

std::optional<bool> parseFlag(std::string_view text) {
    if (text == "0") return false;
    if (text == "1") return true;
    return std::nullopt;
}

std::string trimmed(const std::string &text) {
    constexpr auto kSpace = " \t\n\r\f\v";
    const auto start = text.find_first_not_of(kSpace);
    if (start == std::string::npos) return {};
    return text.substr(start, text.find_last_not_of(kSpace) - start + 1);
}

std::vector<std::string> splitMountPoints(std::string_view mountPoints) {
    std::vector<std::string> result;

    size_t start = 0;
    while (start <= mountPoints.size()) {
        const size_t end = mountPoints.find('\n', start);
        const std::string_view item =
            end == std::string_view::npos ? mountPoints.substr(start) : mountPoints.substr(start, end - start);

        if (!item.empty() && item != "[SWAP]") result.emplace_back(item);

        if (end == std::string_view::npos) break;

        start = end + 1;
    }

    return result;
}

bool parseLsblkLine(const std::string &line, std::unordered_map<std::string, std::string> &fields) {
    fields.clear();

    size_t pos = 0;
    while (pos < line.size()) {
        while (pos < line.size() && std::isspace(static_cast<unsigned char>(line[pos])))
            ++pos;
        if (pos == line.size()) return true;

        const size_t keyStart = pos;
        while (pos < line.size() && line[pos] != '=')
            ++pos;
        if (pos == line.size() || keyStart == pos) return false;

        const std::string key = line.substr(keyStart, pos - keyStart);
        ++pos;

        if (pos == line.size() || line[pos] != '"') return false;
        ++pos;

        std::string rawValue;
        bool foundClosingQuote = false;
        while (pos < line.size()) {
            const char ch = line[pos++];
            if (ch == '"') {
                foundClosingQuote = true;
                break;
            }

            if (ch == '\\' && pos < line.size()) {
                rawValue.push_back(ch);
                rawValue.push_back(line[pos++]);
                continue;
            }

            rawValue.push_back(ch);
        }

        if (!foundClosingQuote) return false;

        fields.emplace(key, decodeLsblkValue(rawValue));
    }

    return true;
}

constexpr auto kMountInfoPath = "/proc/self/mountinfo";

struct MountRecord {
    uint64_t id = 0;
    MountInfo info;
};

std::optional<MountRecord> parseMountRecord(std::string_view line) {
    // Only spaces separate fields. Other control characters can occur in Linux names.
    const auto next = [&line] {
        const auto end = line.find(' ');
        const auto field = line.substr(0, end);
        line = end == std::string_view::npos ? std::string_view{} : line.substr(end + 1);
        return field;
    };
    const auto id = parseNumber(next());
    if (!id || !parseNumber(next())) return std::nullopt; // mount and parent IDs
    const auto deviceNumber = next();
    const auto colon = deviceNumber.find(':');
    if (colon == std::string_view::npos || !parseNumber(deviceNumber.substr(0, colon))
        || !parseNumber(deviceNumber.substr(colon + 1)))
        return std::nullopt;
    if (next().empty()) return std::nullopt; // root within the filesystem
    const auto point = next();
    const auto options = next();
    if (!point.starts_with('/') || options.empty()) return std::nullopt;
    for (auto field = next(); field != "-"; field = next()) {
        if (field.empty()) return std::nullopt;
    }
    const auto type = next();
    const auto source = next(); // proc and tmpfs can have an empty source field.
    const auto superOptions = next();
    if (type.empty() || superOptions.empty()) return std::nullopt;

    MountInfo info;
    info.mountPoint = decodeProcMountField(point);
    if (info.mountPoint.ends_with(" (deleted)")) return std::nullopt;
    info.device = decodeProcMountField(source);
    info.fsType = decodeProcMountField(type);
    info.kind = FileSystems::classifyFileSystem(info.fsType);
    const auto readOnly = [](std::string_view flags) {
        return flags.substr(0, flags.find(',')) == "ro";
    };
    info.readOnly = readOnly(options) || readOnly(superOptions);
    return MountRecord{*id, std::move(info)};
}

std::vector<MountInfo> readProcMounts() {
    std::vector<MountInfo> mounts;
    std::ifstream file(kMountInfoPath);
    std::string line;
    while (std::getline(file, line)) {
        auto record = parseMountRecord(line);
        if (!record) continue;
        auto &info = record->info;

        // The welcome screen only needs local disk capacity. Network queries can stall.
        if (info.kind == FileSystemType::Real) {
            struct statvfs stats{};
            if (statvfs(info.mountPoint.c_str(), &stats) == 0) mountdetail::applyCapacity(info, stats);
        }
        mounts.push_back(std::move(info));
    }
    return mounts;
}

// `mountPoints` are the ones that lsblk lists for the device. They find it if the mount table has another name for it,
// such as /dev/root.
const MountInfo *findBestMountedLocal(const std::vector<MountInfo> &mounts,
                                      const std::string &devicePath,
                                      const std::vector<std::string> &mountPoints) {
    const auto findBest = [&mounts](const auto &matches) {
        const MountInfo *best = nullptr;
        for (const auto &mount : mounts) {
            // A ZFS dataset can cover a block device's mount point. It always has its own mount-table entry.
            if (mount.kind != FileSystemType::Real || mount.fsType == "zfs" || !matches(mount)) continue;
            if (!best || betterMountPoint(mount.mountPoint, best->mountPoint)) best = &mount;
        }
        return best;
    };

    if (const auto *mount = findBest([&](const MountInfo &info) { return info.device == devicePath; })) return mount;
    return findBest([&](const MountInfo &info) {
        return std::find(mountPoints.begin(), mountPoints.end(), info.mountPoint) != mountPoints.end();
    });
}

VolumeInfo volumeFromMount(const MountInfo &mount) {
    VolumeInfo volume;
    volume.devicePath = mount.device;
    volume.mountPoint = mount.mountPoint;
    volume.fsType = mount.fsType;
    volume.kind = mount.kind;
    volume.sizeBytes = mount.totalBytes;
    volume.totalBytes = mount.totalBytes;
    volume.availBytes = mount.availBytes;
    volume.mounted = true;
    return volume;
}

void mergeLocalVolume(VolumeInfo &dst, const VolumeInfo &src) {
    if (!src.mountPoint.empty() && betterMountPoint(src.mountPoint, dst.mountPoint)) dst.mountPoint = src.mountPoint;

    if (!src.fsType.empty()) dst.fsType = src.fsType;
    if (!src.label.empty()) dst.label = src.label;
    if (!src.uuid.empty()) dst.uuid = src.uuid;

    dst.kind = src.kind;
    dst.sizeBytes = std::max(dst.sizeBytes, src.sizeBytes);
    if (src.totalBytes > 0) dst.totalBytes = src.totalBytes;
    if (src.availBytes > 0 || src.totalBytes > 0) dst.availBytes = src.availBytes;
    dst.mounted = dst.mounted || src.mounted;
    dst.removable = dst.removable || src.removable;
    dst.hotplug = dst.hotplug || src.hotplug;
    dst.readOnly = dst.readOnly || src.readOnly;
}

// Empty when lsblk is missing or fails.
std::string runLsblk() {
    const std::string command =
        "lsblk -P -b -o PATH,KNAME,PKNAME,TYPE,SUBSYSTEMS,FSTYPE,LABEL,UUID,MOUNTPOINTS,SIZE,RM,HOTPLUG,RO,MODEL";
    // A single unsupported column makes lsblk reject the whole request.
    for (const auto &query : {command + ",VENDOR,TRAN,ROTA", command}) {
        // NOLINTNEXTLINE(bugprone-command-processor): fixed command strings, no user input.
        FILE *pipe = popen(query.c_str(), "r");
        if (!pipe) return {};

        std::string output;
        std::array<char, 4096> chunk{};
        while (const size_t size = fread(chunk.data(), 1, chunk.size(), pipe))
            output.append(chunk.data(), size);
        if (pclose(pipe) == 0) return output;
    }
    return {};
}

} // namespace

MountInfo mountdetail::findMount(std::istream &fdInfo, std::istream &mounts) {
    std::string line;
    while (std::getline(fdInfo, line)) {
        if (!line.starts_with("mnt_id:")) continue;
        const auto start = line.find_first_not_of(" \t", sizeof("mnt_id:") - 1);
        if (start == std::string::npos) return {};
        const auto id = parseNumber(std::string_view(line).substr(start));
        if (!id) return {};
        while (std::getline(mounts, line)) {
            auto record = parseMountRecord(line);
            if (record && record->id == *id) return std::move(record->info);
        }
        break;
    }
    return {};
}

namespace {

// lsblk reports the two boot areas of an eMMC chip as disks.
bool isMmcBootArea(std::string_view name) {
    if (name.starts_with("/dev/")) name.remove_prefix(5);
    return name.starts_with("mmcblk") && (name.ends_with("boot0") || name.ends_with("boot1"));
}

// lsblk calls every CRYPT-* mapping "crypt", including VERITY and INTEGRITY.
// Only a recognized encryption subtype establishes that this layer encrypts data.
bool isEncryptedMapping(const std::string &sysBlock, const std::string &name) {
    if (sysBlock.empty() || !name.starts_with("dm-") || !parseNumber(std::string_view(name).substr(3))) return false;
    std::ifstream file(sysBlock + '/' + name + "/dm/uuid");
    std::string uuid;
    if (!std::getline(file, uuid)) return false;
    return uuid.starts_with("CRYPT-LUKS1-") || uuid.starts_with("CRYPT-LUKS2-") || uuid.starts_with("CRYPT-PLAIN-")
           || uuid.starts_with("CRYPT-TCRYPT-") || uuid.starts_with("CRYPT-BITLK-") || uuid.starts_with("CRYPT-FVAULT2-")
           || uuid.starts_with("CRYPT-LOOPAES-");
}

// lsblk identifies a volume by path, but names its parent by kernel name. Keep the intermediate
// devices too, even when they have no filesystem of their own.
class BlockDevices {
public:
    void add(const std::string &path,
             const std::string &kernelName,
             const std::string &parent,
             const std::string &type,
             const std::string &fsType,
             bool physical) {
        const auto [it, added] = devices_.try_emplace(path);
        auto &device = it->second;
        if (!kernelName.empty()) {
            const auto [name, unique] = byName_.emplace(kernelName, &device);
            if (!unique && name->second != &device) name->second = nullptr;
        }
        if (added) {
            device.type = type;
            device.kernelName = kernelName;
        } else {
            if (device.type != type) device.type.clear();
            if (device.kernelName != kernelName) device.kernelName.clear();
        }
        device.physical = device.physical || physical;
        // The device name could have been reused between the two discovery commands.
        if (!fsType.empty() && fsType != "zfs_member") device.otherSignature = true;
        // An empty PKNAME is a missing branch, even if another row supplies a parent.
        if (std::ranges::find(device.parents, parent) == device.parents.end()) device.parents.push_back(parent);
    }

    void resolve(const std::string &sysBlock) {
        std::vector<Device *> ready;
        for (auto &[path, device] : devices_) {
            if (device.type == "disk" && device.physical) device.storage.drivePath = path;
            device.storage.lvm = device.type == "lvm";
            device.storage.encrypted =
                device.type == "crypt" && find(device.kernelName) == &device && isEncryptedMapping(sysBlock, device.kernelName);
            if (device.type == "part" || device.type == "lvm" || device.type == "crypt") {
                for (const auto &name : device.parents) {
                    if (auto *parent = find(name)) {
                        parent->children.push_back(&device);
                        ++device.pending;
                    } else {
                        device.common = Storage{}; // A missing or ambiguous parent confirms nothing.
                    }
                }
            }
            if (!device.pending) ready.push_back(&device);
        }

        // Resolve shared ancestors once, parents first. Devices in or depending on a cycle
        // never become ready and keep only their directly observed properties.
        while (!ready.empty()) {
            auto &device = *ready.back();
            ready.pop_back();
            if (device.common) {
                device.storage.drivePath = device.common->drivePath;
                device.storage.encrypted = device.storage.encrypted || device.common->encrypted;
                device.storage.lvm = device.storage.lvm || device.common->lvm;
            }
            for (auto *child : device.children) {
                if (child->common)
                    child->common->keepCommon(device.storage);
                else
                    child->common = device.storage;
                if (--child->pending == 0) ready.push_back(child);
            }
        }
    }

    void apply(VolumeInfo &volume) const {
        const auto &storage = devices_.at(volume.devicePath).storage;
        volume.drivePath = storage.drivePath;
        volume.encrypted = storage.encrypted;
        volume.lvm = storage.lvm;
    }

    void linkPools(const std::vector<ZfsPoolDevices> &pools,
                   const std::vector<VolumeInfo> &volumes,
                   std::vector<DriveInfo> &drives) const {
        // A shared disk can hold partitions from several pools, but one leaf cannot belong to two pools.
        std::unordered_map<const Device *, std::string_view> owners;
        for (const auto &pool : pools) {
            for (const auto &path : pool.devicePaths) {
                if (const auto *device = poolDevice(path)) {
                    const auto [it, added] = owners.emplace(device, pool.name);
                    if (!added && it->second != pool.name) it->second = {};
                }
            }
        }

        for (const auto &pool : pools) {
            if (pool.name.empty() || std::ranges::find(volumes, pool.name, &VolumeInfo::zfsPoolName) == volumes.end()) continue;
            bool complete = pool.complete;
            std::unordered_set<std::string_view> paths;
            for (const auto &path : pool.devicePaths) {
                const auto *device = poolDevice(path);
                if (!device || device->otherSignature || owners.at(device) != pool.name || device->storage.drivePath.empty()) {
                    complete = false;
                    continue;
                }
                paths.insert(device->storage.drivePath);
            }
            for (auto &drive : drives) {
                if (paths.contains(drive.devicePath)) drive.zfsPools.push_back({pool.name, complete});
            }
        }
    }

private:
    struct Storage {
        std::string_view drivePath;
        bool encrypted = false;
        bool lvm = false;

        void keepCommon(const Storage &other) {
            if (drivePath != other.drivePath) drivePath = {};
            encrypted = encrypted && other.encrypted;
            lvm = lvm && other.lvm;
        }
    };
    struct Device {
        std::string kernelName;
        std::string type;
        bool physical = false;
        bool otherSignature = false;
        std::vector<std::string> parents;
        std::vector<Device *> children;
        size_t pending = 0;
        Storage storage;
        std::optional<Storage> common; // Intersection of the parents resolved so far.
    };

    Device *find(const std::string &name) const {
        const auto it = byName_.find(name);
        return it == byName_.end() ? nullptr : it->second;
    }

    const Device *poolDevice(const std::string &path) const {
        if (!path.starts_with("/dev/")) return nullptr;
        // zpool -LP may report /dev/dm-0 where lsblk lists /dev/mapper/... with KNAME=dm-0.
        const auto it = devices_.find(path);
        const auto *byPath = it == devices_.end() ? nullptr : &it->second;
        const auto name = byName_.find(path.substr(5));
        if (name == byName_.end()) return byPath;
        if (byPath && name->second != byPath) return nullptr;
        return name->second;
    }

    std::unordered_map<std::string, Device> devices_;
    std::unordered_map<std::string, Device *> byName_;
};

// Adds the physical drives and recognized filesystems from `lsblk -P` output. Returns the devices, as the mount table
// names them, that these filesystems cover.
std::unordered_set<std::string> appendLsblkVolumes(std::istream &output,
                                                   const std::vector<MountInfo> &mounts,
                                                   std::vector<VolumeInfo> &volumes,
                                                   std::vector<DriveInfo> &drives,
                                                   BlockDevices &devices,
                                                   const std::string &sysBlock) {
    std::unordered_set<std::string> covered;
    const size_t firstVolume = volumes.size();
    std::unordered_map<std::string, std::string> fields;
    std::unordered_map<std::string, size_t> byDevice;

    std::string line;
    while (std::getline(output, line)) {
        if (!parseLsblkLine(line, fields)) continue;

        const std::string &devicePath = fields["PATH"];
        std::string &fsType = fields["FSTYPE"];
        const std::string &type = fields["TYPE"];
        const std::string &kernelName = fields["KNAME"];
        if (devicePath.empty()) continue;

        const uint64_t sizeBytes = parseNumber(fields["SIZE"]).value_or(0);
        // zram, nbd and ZFS volumes are disks to lsblk too, but no bus or driver follows "block" in their chain.
        const bool physical = type == "disk" && fields["SUBSYSTEMS"].find(':') != std::string::npos
                              && !isMmcBootArea(kernelName.empty() ? devicePath : kernelName);
        devices.add(devicePath, kernelName, fields["PKNAME"], type, fsType, physical);
        if (physical) {
            // A whole disk is identifiable by path even without a kernel name. Repeated rows can fill gaps.
            auto it = std::ranges::find(drives, devicePath, &DriveInfo::devicePath);
            auto &drive = it == drives.end() ? drives.emplace_back() : *it;
            drive.devicePath = devicePath;
            if (drive.model.empty()) drive.model = trimmed(fields["MODEL"]);
            if (!drive.sizeBytes) drive.sizeBytes = sizeBytes;
            if (drive.vendor.empty()) drive.vendor = trimmed(fields["VENDOR"]);
            if (drive.transport.empty()) drive.transport = trimmed(fields["TRAN"]);
            if (!drive.rotational) drive.rotational = parseFlag(fields["ROTA"]);
            if (!drive.removable) drive.removable = parseFlag(fields["RM"]);
        }

        // Only the mount table identifies a mounted dataset and its scan target.
        if (fsType == "zfs" || fsType == "zfs_member") continue;
        const auto mountPoints = splitMountPoints(fields["MOUNTPOINTS"]);
        const MountInfo *mountedInfo = findBestMountedLocal(mounts, devicePath, mountPoints);
        // lsblk gets the type from udev, which can lack the device.
        if (fsType.empty() && mountedInfo) fsType = mountedInfo->fsType;

        const FileSystemType kind = FileSystems::classifyFileSystem(fsType);
        if (kind != FileSystemType::Real) continue;

        VolumeInfo volume;
        volume.devicePath = devicePath;
        volume.fsType = fsType;
        volume.kind = kind;
        volume.sizeBytes = sizeBytes;
        volume.label = fields["LABEL"];
        volume.uuid = fields["UUID"];
        volume.removable = fields["RM"] == "1";
        volume.hotplug = fields["HOTPLUG"] == "1";
        volume.readOnly = fields["RO"] == "1";

        for (const std::string &mountPoint : mountPoints) {
            volume.mounted = true;
            if (betterMountPoint(mountPoint, volume.mountPoint)) volume.mountPoint = mountPoint;
        }

        if (mountedInfo) {
            covered.insert(mountedInfo->device);
            volume.mounted = true;
            if (betterMountPoint(mountedInfo->mountPoint, volume.mountPoint)) volume.mountPoint = mountedInfo->mountPoint;
            volume.totalBytes = mountedInfo->totalBytes;
            volume.availBytes = mountedInfo->availBytes;
        }

        const auto [it, added] = byDevice.emplace(devicePath, volumes.size());
        if (added)
            volumes.push_back(std::move(volume));
        else
            mergeLocalVolume(volumes[it->second], volume);
    }

    devices.resolve(sysBlock);

    // Devices that share a UUID are members of one Btrfs filesystem, which no single drive holds.
    std::unordered_map<std::string, int> btrfsMembers;
    for (size_t i = firstVolume; i < volumes.size(); ++i)
        if (volumes[i].fsType == "btrfs") ++btrfsMembers[volumes[i].uuid];

    for (size_t i = firstVolume; i < volumes.size(); ++i) {
        VolumeInfo &volume = volumes[i];
        devices.apply(volume);
        // A Btrfs member identifies its drive even when we cannot assign the whole filesystem to it.
        // Without a UUID we cannot rule out other members.
        if (volume.fsType == "btrfs" && (volume.uuid.empty() || btrfsMembers[volume.uuid] > 1)) {
            const auto drive = std::ranges::find(drives, volume.drivePath, &DriveInfo::devicePath);
            if (drive != drives.end()) drive->hasUnassignedFileSystem = true;
            volume.drivePath.clear();
        }
    }
    return covered;
}

// Adds one volume per mounted local device or ZFS dataset that is not covered yet. Skips automounted ZFS snapshots.
void appendMountedVolumes(const std::vector<MountInfo> &mounts,
                          const std::unordered_set<std::string> &covered,
                          std::vector<VolumeInfo> &volumes) {
    std::unordered_map<std::string, size_t> byDevice;

    for (const auto &mount : mounts) {
        if (mount.kind != FileSystemType::Real || covered.contains(mount.device)) continue;
        if (mount.fsType == "zfs" && mount.mountPoint.find("/.zfs/snapshot/") != std::string::npos) continue;

        auto it = byDevice.find(mount.device);
        if (it == byDevice.end()) {
            const size_t index = volumes.size();
            byDevice.emplace(mount.device, index);
            volumes.push_back(volumeFromMount(mount));
            continue;
        }

        VolumeInfo &volume = volumes[it->second];
        if (betterMountPoint(mount.mountPoint, volume.mountPoint)) {
            volume.mountPoint = mount.mountPoint;
            volume.totalBytes = mount.totalBytes;
            volume.availBytes = mount.availBytes;
        }

        volume.sizeBytes = std::max(volume.sizeBytes, mount.totalBytes);
    }
}

} // namespace

std::vector<VolumeInfo> mountdetail::mergeVolumes(const std::vector<MountInfo> &mounts,
                                                  std::istream &lsblk,
                                                  std::vector<DriveInfo> &drives,
                                                  const std::string &sysBlock,
                                                  ZfsPoolReader readPools) {
    drives.clear();
    std::vector<VolumeInfo> volumes;
    volumes.reserve(mounts.size() + 8);

    for (const auto &mount : mounts) {
        if (mount.kind != FileSystemType::Network) continue;
        volumes.push_back(volumeFromMount(mount));
    }

    BlockDevices devices;
    const auto covered = appendLsblkVolumes(lsblk, mounts, volumes, drives, devices, sysBlock);
    appendMountedVolumes(mounts, covered, volumes);
    if (readPools && !drives.empty() && std::ranges::any_of(volumes, [](const auto &v) { return !v.zfsPoolName().empty(); }))
        devices.linkPools(readPools(), volumes, drives);
    return volumes;
}

void mountdetail::applyCapacity(MountInfo &info, const struct statvfs &stats) {
    info.readOnly = info.readOnly || (stats.f_flag & ST_RDONLY) != 0;
    info.totalInodes = stats.f_files;
    info.freeInodes = stats.f_ffree;
    const auto unit = stats.f_frsize != 0 ? stats.f_frsize : stats.f_bsize;
    if (unit == 0 || stats.f_blocks == 0) return;
    info.totalBytes = static_cast<uint64_t>(stats.f_blocks) * unit;
    info.freeBytes = static_cast<uint64_t>(stats.f_bfree) * unit;
    info.availBytes = static_cast<uint64_t>(stats.f_bavail) * unit;
}

std::optional<bool> mountdetail::readRotational(const std::string &sysDevice) {
    for (const char *queue : {"/queue/rotational", "/../queue/rotational"}) {
        std::ifstream file(sysDevice + queue);
        int value = 0;
        if (file >> value) return value != 0;
    }
    return std::nullopt;
}

std::optional<bool> isRotationalDevice(const std::string &devicePath) {
    struct stat st{};
    if (!devicePath.starts_with("/dev/") || stat(devicePath.c_str(), &st) != 0 || !S_ISBLK(st.st_mode)) return std::nullopt;
    return mountdetail::readRotational("/sys/dev/block/" + std::to_string(major(st.st_rdev)) + ':'
                                       + std::to_string(minor(st.st_rdev)));
}

MountInfo queryMountInfo(const std::string &path) {
    const int fd = open(path.c_str(), O_PATH | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return {};
    struct CloseDirectory {
        int fd;
        ~CloseDirectory() { close(fd); }
    } guard{fd};

    std::ifstream fdInfo("/proc/self/fdinfo/" + std::to_string(fd));
    std::ifstream mounts(kMountInfoPath);
    auto info = mountdetail::findMount(fdInfo, mounts);
    if (info.isLocal()) {
        struct statvfs stats{};
        if (fstatvfs(fd, &stats) == 0) mountdetail::applyCapacity(info, stats);
    }
    return info;
}

FileSystemType FileSystems::classifyFileSystem(std::string_view fsType) {
    if (fsType == "ext4" || fsType == "xfs" || fsType == "btrfs" || fsType == "f2fs" || fsType == "zfs" || fsType == "vfat"
        || fsType == "exfat" || fsType == "ntfs" || fsType == "ntfs3")
        return FileSystemType::Real;

    if (fsType == "nfs" || fsType == "nfs4" || fsType == "cifs" || fsType == "smb3" || fsType == "fuse.sshfs")
        return FileSystemType::Network;

    if (fsType == "tmpfs" || fsType == "ramfs") return FileSystemType::Temporary;

    if (fsType == "proc" || fsType == "sysfs" || fsType == "devtmpfs" || fsType == "devpts" || fsType == "cgroup"
        || fsType == "cgroup2" || fsType == "securityfs" || fsType == "pstore" || fsType == "debugfs" || fsType == "tracefs"
        || fsType == "configfs" || fsType == "fusectl" || fsType == "mqueue" || fsType == "hugetlbfs" || fsType == "fuse.portal"
        || fsType == "autofs" || fsType == "nsfs" || fsType == "binfmt_misc" || fsType == "efivarfs" || fsType == "bpf"
        || fsType == "selinuxfs")
        return FileSystemType::Virtual;

    if (fsType == "fuse.gvfsd-fuse") return FileSystemType::Special;

    return FileSystemType::Unknown;
}

void FileSystems::refresh(ZfsPoolReader readPools) {
    mounts_ = readProcMounts();
    std::istringstream lsblk(runLsblk());
    volumes_ = mountdetail::mergeVolumes(mounts_, lsblk, drives_, "/sys/class/block", readPools);
}

void FileSystems::readMounts() {
    refresh();
}

const VolumeInfo *FileSystems::findVolumeByDevice(std::string_view devicePath) const {
    for (const auto &volume : volumes_) {
        if (volume.devicePath == devicePath) return &volume;
    }
    return nullptr;
}

} // namespace ldirstat
