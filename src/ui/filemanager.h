#pragma once

#include <QStringList>

class QWidget;

namespace ldirstat {

struct ScanInfo;

// Reveal one item or a selection from the same directory. `scan` describes the scan that the paths come from. It must
// stay current and outlive `parent`. The file manager can refuse later, which is ignored once the scan was replaced.
void showInFileManager(QWidget *parent, const ScanInfo &scan, const QStringList &paths);

} // namespace ldirstat
