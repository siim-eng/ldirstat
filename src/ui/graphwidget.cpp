#include "graphwidget.h"

namespace ldirstat {

void GraphWidget::paintNoAllocatedData(QPainter &painter, const QRect &area, const DirEntry &focus) const {
    if (focus.apparentSize == 0) return;

    painter.save();
    painter.setPen(palette().color(QPalette::PlaceholderText));
    painter.drawText(area,
                     Qt::AlignCenter | Qt::TextWordWrap,
                     tr("No allocated data to show.\nThese entries use no disk blocks (inline data, or a filesystem that "
                        "does not report block usage)."));
    painter.restore();
}

} // namespace ldirstat
