#include "zfspools.h"

#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QStandardPaths>

namespace ldirstat {
namespace {

void collectDevices(const QJsonObject &vdevs, ZfsPoolDevices &pool, bool online) {
    for (const auto &value : vdevs) {
        const auto device = value.toObject();
        const auto state = device.value("state");
        const bool healthy = state.isUndefined() ? online : state.toString() == "ONLINE";
        if (device.contains("vdevs")) {
            const auto children = device.value("vdevs").toObject();
            if (children.isEmpty()) pool.complete = false;
            collectDevices(children, pool, healthy);
            continue;
        }

        // With -LP the resolved name can differ from the stored path. Some OpenZFS versions then
        // omit both vdev_type and state on the leaf. Require an online ancestor and a match in lsblk.
        const auto type = device.value("vdev_type");
        const auto name = device.value("name").toString();
        if (!healthy || (!type.isUndefined() && type.toString() != "disk") || !name.startsWith("/dev/")) {
            pool.complete = false;
            continue;
        }
        pool.devicePaths.push_back(name.toStdString());
    }
}

std::vector<ZfsPoolDevices> parsePools(const QByteArray &output) {
    const auto pools = QJsonDocument::fromJson(output).object().value("pools").toObject();
    std::vector<ZfsPoolDevices> result;
    for (auto it = pools.begin(); it != pools.end(); ++it) {
        const auto info = it.value().toObject();
        const auto name = info.value("name").toString();
        if (name.isEmpty() || name != it.key()) continue;
        ZfsPoolDevices pool{.name = name.toStdString()};
        const bool online = info.value("state").toString() == "ONLINE";
        // Only devices storing data and metadata belong here. Logs, cache and idle spares are separate classes.
        const auto data = info.value("vdevs").toObject();
        if (data.isEmpty()) pool.complete = false;
        collectDevices(data, pool, online);
        for (const auto *key : {"special", "dedup"}) {
            const auto group = info.value(key);
            if (!group.isUndefined() && !group.isObject()) pool.complete = false;
            collectDevices(group.toObject(), pool, online);
        }
        if (!pool.devicePaths.empty()) result.push_back(std::move(pool));
    }
    return result;
}

} // namespace

std::vector<ZfsPoolDevices> readZfsPools() {
    auto program = QStandardPaths::findExecutable(QStringLiteral("zpool"));
    // Desktop sessions can omit the system administration directories from PATH.
    if (program.isEmpty() && QFileInfo::exists(QStringLiteral("/dev/zfs")))
        program = QStandardPaths::findExecutable(QStringLiteral("zpool"), {"/usr/sbin", "/sbin"});
    if (program.isEmpty()) return {};

    // Refresh is synchronous. Limit both the wait and QProcess's internal read buffer.
    constexpr int kTimeoutMs = 250;
    constexpr qint64 kMaxOutput = 1024LL * 1024;
    QProcess process;
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    QObject::connect(&process, &QProcess::readyReadStandardOutput, &process, [&process] {
        if (process.bytesAvailable() > kMaxOutput) process.kill();
    });
    process.start(program, {"status", "-j", "-P", "-L"}, QIODevice::ReadOnly);
    if (!process.waitForFinished(kTimeoutMs)) {
        if (process.state() != QProcess::NotRunning) {
            process.kill();
            process.waitForFinished();
        }
        return {};
    }
    if (process.exitStatus() != QProcess::NormalExit || process.exitCode() != 0 || process.bytesAvailable() > kMaxOutput)
        return {};
    return parsePools(process.readAllStandardOutput());
}

} // namespace ldirstat
