#pragma once

#include <QByteArray>
#include <QClipboard>
#include <QGuiApplication>
#include <QList>
#include <QMimeData>
#include <QString>
#include <QStringList>
#include <QUrl>

namespace ldirstat {

inline void copyFilesToClipboard(const QStringList &paths) {
    if (paths.isEmpty()) return;

    QList<QUrl> urls;
    urls.reserve(paths.size());
    for (const QString &path : paths)
        urls.push_back(QUrl::fromLocalFile(path));

    auto *mimeData = new QMimeData;
    mimeData->setUrls(urls);
    // GTK/GNOME file managers (Nautilus, Thunar, Nemo) read this format to distinguish copy from cut.
    QByteArray gnomeCopiedFiles("copy");
    for (const QUrl &url : urls) {
        gnomeCopiedFiles.append('\n');
        gnomeCopiedFiles.append(url.toEncoded());
    }
    mimeData->setData(QStringLiteral("x-special/gnome-copied-files"), gnomeCopiedFiles);
    QGuiApplication::clipboard()->setMimeData(mimeData);
}

inline void copyPathsToClipboard(const QStringList &paths) {
    if (paths.isEmpty()) return;

    QGuiApplication::clipboard()->setText(paths.join(QLatin1Char('\n')));
}

} // namespace ldirstat
