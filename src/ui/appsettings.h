#pragma once

#include <QLatin1String>
#include <QSettings>
#include <QString>

namespace ldirstat {

// The app's settings file: ~/.config/LDirStat/LDirStat.conf ($XDG_CONFIG_HOME), INI text (Qt's native format
// on Linux; QSettings::IniFormat would name the same file LDirStat.ini). Construct one where a setting is
// read or written. It is cheap, and sync() rereads the file when another LDirStat process has changed it.
//
// The names are passed here instead of being set on QCoreApplication, because an organization name would
// also move the debug log (QStandardPaths::AppLocalDataLocation) into a nested LDirStat/LDirStat folder.
class AppSettings : public QSettings {
public:
    AppSettings()
        : QSettings(QStringLiteral("LDirStat"), QStringLiteral("LDirStat")) {}
};

// Every key in the settings file, so its layout is documented in one place. Group keys by feature
// ("Group/key" is written as [Group] key=... in the INI file). Keep a key's meaning when changing its code:
// the file outlives app versions, and an older LDirStat may read what a newer one wrote.
namespace settingskeys {

// QStringList: the directories of the most recent finished scans, newest first (see recentdirectories.h).
inline constexpr QLatin1String kRecentDirectories("RecentDirectories/paths");

// QByteArray: QWidget::saveGeometry() for compatibility with settings without separate geometry and state.
inline constexpr QLatin1String kMainWindowGeometry("MainWindow/geometry");

// int: Qt::WindowMaximized and Qt::WindowFullScreen flags, independent of the saved screen width.
inline constexpr QLatin1String kMainWindowState("MainWindow/state");

// QRect: MainWindow's unmaximized client geometry, kept alongside kMainWindowGeometry so multi-monitor
// screen selection and clamping use the saved rect directly rather than Qt's screen-index relocation.
inline constexpr QLatin1String kMainWindowNormalGeometry("MainWindow/normalGeometry");

// QString: selected graph type ("flameGraph", "headerTreeMap", or "packedTreeMap").
inline constexpr QLatin1String kGraphType("MainWindow/graphType");

// 64-bit bytes: smallest file that the duplicate search considers. Clamped when loaded.
inline constexpr QLatin1String kDuplicatesMinimumSize("Duplicates/minimumSize");

// bool: compare files byte by byte before reporting them as duplicates.
inline constexpr QLatin1String kDuplicatesVerifyBytes("Duplicates/verifyBytes");

} // namespace settingskeys

} // namespace ldirstat
