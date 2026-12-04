#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "appsettings.h"
#include "recentdirectories.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QSettings>
#include <QStringList>
#include <QTemporaryDir>

namespace doctest {
template<> struct StringMaker<QString> {
    static String convert(const QString &value) { return ('"' + value + '"').toUtf8().constData(); }
};
template<> struct StringMaker<QStringList> {
    static String convert(const QStringList &value) {
        return ("[\"" + value.join(QStringLiteral("\", \"")) + "\"]").toUtf8().constData();
    }
};
} // namespace doctest

using ldirstat::addRecentDirectory;
using ldirstat::clearRecentDirectories;
using ldirstat::kMaxRecentDirectories;
using ldirstat::recentDirectories;
using ldirstat::removeRecentDirectory;

namespace {

// A settings file in a temporary directory, so the tests never touch ~/.config.
struct SettingsFixture {
    QTemporaryDir dir;
    QString fileName = dir.filePath(QStringLiteral("LDirStat.conf"));
    QSettings settings{fileName, QSettings::IniFormat};

    // QSettings objects on one file share an in-process cache, so reading the same file again would not
    // parse it. A copy is parsed from disk, like another LDirStat process or the next start would.
    QStringList readFromDisk() {
        settings.sync();
        const QString copyName = dir.filePath(QStringLiteral("copy.conf"));
        QFile::remove(copyName);
        REQUIRE(QFile::copy(fileName, copyName));
        QSettings copy(copyName, QSettings::IniFormat);
        return recentDirectories(copy);
    }
};

// Points $HOME (which QDir::homePath() reads on every call) somewhere else for one test.
struct HomeOverride {
    QByteArray oldHome = qgetenv("HOME");
    bool hadHome = qEnvironmentVariableIsSet("HOME");

    explicit HomeOverride(const QString &home) { qputenv("HOME", home.toLocal8Bit()); }
    ~HomeOverride() {
        if (hadHome)
            qputenv("HOME", oldHome);
        else
            qunsetenv("HOME");
    }
    HomeOverride(const HomeOverride &) = delete;
    HomeOverride &operator=(const HomeOverride &) = delete;
};

} // namespace

TEST_CASE("recent directories: an empty settings file gives an empty list") {
    SettingsFixture f;
    REQUIRE(f.dir.isValid());
    CHECK(recentDirectories(f.settings).isEmpty());
}

TEST_CASE("recent directories: the newest is first") {
    SettingsFixture f;
    addRecentDirectory(f.settings, QStringLiteral("/a"));
    addRecentDirectory(f.settings, QStringLiteral("/b"));
    addRecentDirectory(f.settings, QStringLiteral("/c"));
    CHECK(recentDirectories(f.settings) == QStringList{"/c", "/b", "/a"});
    CHECK(f.readFromDisk() == QStringList{"/c", "/b", "/a"});
}

TEST_CASE("recent directories: opening a listed directory again moves it to the top without a duplicate") {
    SettingsFixture f;
    addRecentDirectory(f.settings, QStringLiteral("/a"));
    addRecentDirectory(f.settings, QStringLiteral("/b"));
    addRecentDirectory(f.settings, QStringLiteral("/c"));
    addRecentDirectory(f.settings, QStringLiteral("/a"));
    CHECK(recentDirectories(f.settings) == QStringList{"/a", "/c", "/b"});

    addRecentDirectory(f.settings, QStringLiteral("/a"));
    CHECK(recentDirectories(f.settings) == QStringList{"/a", "/c", "/b"});
}

TEST_CASE("recent directories: spellings of the same path are one entry") {
    SettingsFixture f;
    addRecentDirectory(f.settings, QStringLiteral("/home/u/projects/"));
    addRecentDirectory(f.settings, QStringLiteral("/home/u/./projects"));
    addRecentDirectory(f.settings, QStringLiteral("/home//u/x/../projects"));
    CHECK(recentDirectories(f.settings) == QStringList{"/home/u/projects"});
}

TEST_CASE("recent directories: only the newest eight are kept") {
    SettingsFixture f;
    for (int i = 1; i <= 10; ++i)
        addRecentDirectory(f.settings, QStringLiteral("/dir%1").arg(i));

    const QStringList paths = recentDirectories(f.settings);
    REQUIRE(paths.size() == kMaxRecentDirectories);
    CHECK(paths.front() == "/dir10");
    CHECK(paths.back() == "/dir3");
    CHECK_FALSE(paths.contains("/dir2"));

    // Opening the oldest entry again keeps it and still holds eight.
    addRecentDirectory(f.settings, QStringLiteral("/dir3"));
    const QStringList after = recentDirectories(f.settings);
    CHECK(after.size() == kMaxRecentDirectories);
    CHECK(after.front() == "/dir3");
    CHECK(after.back() == "/dir4");
}

TEST_CASE("recent directories: remove and clear") {
    SettingsFixture f;
    addRecentDirectory(f.settings, QStringLiteral("/a"));
    addRecentDirectory(f.settings, QStringLiteral("/b"));
    addRecentDirectory(f.settings, QStringLiteral("/c"));

    removeRecentDirectory(f.settings, QStringLiteral("/b/"));
    CHECK(recentDirectories(f.settings) == QStringList{"/c", "/a"});

    removeRecentDirectory(f.settings, QStringLiteral("/not-listed"));
    CHECK(recentDirectories(f.settings) == QStringList{"/c", "/a"});

    clearRecentDirectories(f.settings);
    CHECK(recentDirectories(f.settings).isEmpty());
    CHECK_FALSE(f.settings.contains(ldirstat::settingskeys::kRecentDirectories));
}

TEST_CASE("recent directories: paths with separators, quotes and spaces survive a reload") {
    SettingsFixture f;
    const QStringList paths = {
        "/home/u/a, b",
        "/home/u/\"quoted\"",
        "/home/u/semi;colon=eq#hash",
        "/home/u/back\\slash",
        "/home/u/Ühiskond ümber",
        "/home/u/ leading and trailing ",
        "/home/u/R&D",
    };
    for (auto it = paths.rbegin(); it != paths.rend(); ++it)
        addRecentDirectory(f.settings, *it);

    CHECK(f.readFromDisk() == paths);
}

TEST_CASE("recent directories: one entry survives a reload") {
    // INI stores a one-element list as a plain string; it must still read back as that one path.
    SettingsFixture f;
    addRecentDirectory(f.settings, QStringLiteral("/home/u/a, b"));

    CHECK(f.readFromDisk() == QStringList{"/home/u/a, b"});
}

TEST_CASE("recent directories: a hand-edited list is cleaned when read") {
    SettingsFixture f;
    f.settings.setValue(ldirstat::settingskeys::kRecentDirectories,
                        QStringList{"/a/", "", "/b", "/a", "/c", "/d", "/e", "/f", "/g", "/h", "/i", "/j"});
    CHECK(recentDirectories(f.settings) == QStringList{"/a", "/b", "/c", "/d", "/e", "/f", "/g", "/h"});
}

TEST_CASE("recent directories: home and / are not listed, as they have buttons of their own") {
    SettingsFixture f;
    // Home reached through a symlink, like /home -> /var/home: the command line passes the canonical path.
    REQUIRE(QDir(f.dir.path()).mkpath(QStringLiteral("var/home/u")));
    REQUIRE(QFile::link(f.dir.filePath(QStringLiteral("var/home")), f.dir.filePath(QStringLiteral("home"))));
    const QString home = f.dir.filePath(QStringLiteral("home/u"));
    const QString canonicalHome = QFileInfo(home).canonicalFilePath();
    REQUIRE(canonicalHome != home);
    const HomeOverride homeOverride(home);

    addRecentDirectory(f.settings, QStringLiteral("/a"));
    addRecentDirectory(f.settings, QStringLiteral("/"));
    addRecentDirectory(f.settings, home);
    addRecentDirectory(f.settings, home + QStringLiteral("/"));
    addRecentDirectory(f.settings, canonicalHome);
    CHECK(recentDirectories(f.settings) == QStringList{"/a"});

    // A list saved before this rule, or edited by hand, drops them when read.
    f.settings.setValue(ldirstat::settingskeys::kRecentDirectories, QStringList{"/", "/b", home, canonicalHome, "/a"});
    CHECK(recentDirectories(f.settings) == QStringList{"/b", "/a"});

    // A directory inside home is still listed.
    addRecentDirectory(f.settings, home + QStringLiteral("/projects"));
    CHECK(recentDirectories(f.settings).front() == home + QStringLiteral("/projects"));
}
