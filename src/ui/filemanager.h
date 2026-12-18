#pragma once

#include <QStringList>

class QWidget;

namespace ldirstat {

// Reveal one item or a selection from the same directory.
void showInFileManager(QWidget *parent, const QStringList &paths);

} // namespace ldirstat
