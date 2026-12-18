#include "filemanager.h"

#include <QDBusConnection>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDesktopServices>
#include <QFileInfo>
#include <QMessageBox>
#include <QUrl>

namespace ldirstat {

void showInFileManager(QWidget *parent, const QStringList &paths) {
    if (paths.isEmpty()) return;

    const auto openFolder = [parent, folder = QFileInfo(paths.front()).path()] {
        if (!QDesktopServices::openUrl(QUrl::fromLocalFile(folder)))
            QMessageBox::warning(parent, QObject::tr("Show in File Manager"), QObject::tr("Unable to open \"%1\".").arg(folder));
    };

    const QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected()) {
        openFolder();
        return;
    }

    QStringList uris;
    uris.reserve(paths.size());
    for (const QString &path : paths)
        uris.append(QUrl::fromLocalFile(path).toString(QUrl::FullyEncoded));

    const QString service = QStringLiteral("org.freedesktop.FileManager1");
    QDBusMessage request = QDBusMessage::createMethodCall(service,
                                                          QStringLiteral("/org/freedesktop/FileManager1"),
                                                          service,
                                                          QStringLiteral("ShowItems"));
    request << uris << QString{};
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(request), parent);
    QObject::connect(watcher, &QDBusPendingCallWatcher::finished, parent, [openFolder](QDBusPendingCallWatcher *call) {
        call->deleteLater();
        if (call->isError()) openFolder();
    });
}

} // namespace ldirstat
