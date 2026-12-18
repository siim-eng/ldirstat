#pragma once

#include <QDesktopServices>
#include <QList>
#include <QObject>
#include <QUrl>

namespace ldirstat::test {

struct FileUrlRecorder : QObject {
    Q_OBJECT

public:
    FileUrlRecorder() { QDesktopServices::setUrlHandler("file", this, "record"); }
    ~FileUrlRecorder() override { QDesktopServices::unsetUrlHandler("file"); }

    QList<QUrl> urls;

public slots:
    void record(const QUrl &url) { urls.push_back(url); }
};

} // namespace ldirstat::test
