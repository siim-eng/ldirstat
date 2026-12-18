#include "windowsettings.h"
#include "appsettings.h"

#include <QByteArray>
#include <QGuiApplication>
#include <QLatin1String>
#include <QMargins>
#include <QScreen>
#include <QSettings>
#include <QString>
#include <QWidget>

#include <algorithm>
#include <cstdint>

namespace ldirstat {

namespace {

constexpr QLatin1String kFlameGraphValue("flameGraph");
constexpr QLatin1String kHeaderTreeMapValue("headerTreeMap");
constexpr QLatin1String kPackedTreeMapValue("packedTreeMap");
constexpr auto kSavedWindowStates = Qt::WindowMaximized | Qt::WindowFullScreen;

QLatin1String graphTypeToString(GraphType type) {
    switch (type) {
    case GraphType::FlameGraph: return kFlameGraphValue;
    case GraphType::HeaderTreeMap: return kHeaderTreeMapValue;
    case GraphType::PackedTreeMap: return kPackedTreeMapValue;
    }
    return kPackedTreeMapValue;
}

GraphType graphTypeFromString(const QString &value) {
    if (value == kFlameGraphValue) return GraphType::FlameGraph;
    if (value == kHeaderTreeMapValue) return GraphType::HeaderTreeMap;
    if (value == kPackedTreeMapValue) return GraphType::PackedTreeMap;
    return kDefaultGraphType;
}

bool isValidRect(const QRect &rect) {
    return rect.isValid() && !rect.isEmpty();
}

QRect fallbackScreenRect(const QList<QRect> &availableScreens, const QRect &primaryAvailable) {
    if (isValidRect(primaryAvailable)) return primaryAvailable;
    for (const QRect &screen : availableScreens) {
        if (isValidRect(screen)) return screen;
    }
    return {};
}

QList<QRect> currentAvailableScreens(QRect &primaryAvailable) {
    QList<QRect> availableScreens;
    const QList<QScreen *> screens = QGuiApplication::screens();
    availableScreens.reserve(screens.size());
    for (const QScreen *screen : screens) {
        if (screen) availableScreens.push_back(screen->availableGeometry());
    }
    const QScreen *primary = QGuiApplication::primaryScreen();
    primaryAvailable = primary ? primary->availableGeometry() : QRect();
    return availableScreens;
}

} // namespace

GraphType loadGraphType(QSettings &settings) {
    settings.sync();
    return graphTypeFromString(settings.value(settingskeys::kGraphType).toString());
}

void saveGraphType(QSettings &settings, GraphType type) {
    settings.setValue(settingskeys::kGraphType, QString(graphTypeToString(type)));
    settings.sync();
}

QRect clampWindowRectToScreens(const QRect &windowRect, const QList<QRect> &availableScreens, const QRect &primaryAvailable) {
    if (!isValidRect(windowRect)) return windowRect;

    int64_t bestOverlapArea = 0;
    QRect bestScreen;
    for (const QRect &screen : availableScreens) {
        if (!isValidRect(screen)) continue;
        const QRect overlap = windowRect.intersected(screen);
        if (overlap.isEmpty()) continue;
        const int64_t area = static_cast<int64_t>(overlap.width()) * static_cast<int64_t>(overlap.height());
        if (area > bestOverlapArea) {
            bestOverlapArea = area;
            bestScreen = screen;
        }
    }

    if (bestOverlapArea > 0) {
        const int width = std::min(windowRect.width(), bestScreen.width());
        const int height = std::min(windowRect.height(), bestScreen.height());
        const int maxX = bestScreen.left() + bestScreen.width() - width;
        const int maxY = bestScreen.top() + bestScreen.height() - height;
        const int x = std::clamp(windowRect.left(), bestScreen.left(), maxX);
        const int y = std::clamp(windowRect.top(), bestScreen.top(), maxY);
        return QRect(x, y, width, height);
    }

    const QRect fallback = fallbackScreenRect(availableScreens, primaryAvailable);
    if (!isValidRect(fallback)) return windowRect;

    const int width = std::min(windowRect.width(), fallback.width());
    const int height = std::min(windowRect.height(), fallback.height());
    const int x = fallback.left() + (fallback.width() - width) / 2;
    const int y = fallback.top() + (fallback.height() - height) / 2;
    return QRect(x, y, width, height);
}

void saveWindowGeometry(const QWidget &window, QSettings &settings) {
    const QByteArray geometry = window.saveGeometry();
    if (!geometry.isEmpty()) settings.setValue(settingskeys::kMainWindowGeometry, geometry);

    const auto state = window.windowState() & kSavedWindowStates;
    settings.setValue(settingskeys::kMainWindowState, state.toInt());
    const QRect normalRect = state && isValidRect(window.normalGeometry()) ? window.normalGeometry() : window.geometry();
    if (isValidRect(normalRect)) settings.setValue(settingskeys::kMainWindowNormalGeometry, normalRect);

    settings.sync();
}

void clampWindowFrameToScreens(QWidget &window, const QList<QRect> &availableScreens, const QRect &primaryAvailable) {
    if (window.windowState() & kSavedWindowStates) return;

    const QRect geo = window.geometry();
    const QRect frame = window.frameGeometry();
    const QRect currentFrame = isValidRect(frame) ? frame : geo;
    if (!isValidRect(currentFrame)) return;

    const QRect clampedFrame = clampWindowRectToScreens(currentFrame, availableScreens, primaryAvailable);
    if (clampedFrame == currentFrame) return;

    const QMargins frameMargins = isValidRect(frame) && isValidRect(geo) ? QMargins(geo.left() - frame.left(),
                                                                                    geo.top() - frame.top(),
                                                                                    frame.right() - geo.right(),
                                                                                    frame.bottom() - geo.bottom())
                                                                         : QMargins();

    QRect targetClient = clampedFrame.marginsRemoved(frameMargins);
    if (!isValidRect(targetClient)) {
        targetClient = QRect(clampedFrame.left() + frameMargins.left(),
                             clampedFrame.top() + frameMargins.top(),
                             std::max(1, targetClient.width()),
                             std::max(1, targetClient.height()));
    }
    window.setGeometry(targetClient);
}

void clampWindowFrameToScreens(QWidget &window) {
    QRect primaryAvailable;
    const QList<QRect> availableScreens = currentAvailableScreens(primaryAvailable);
    clampWindowFrameToScreens(window, availableScreens, primaryAvailable);
}

bool restoreWindowGeometry(QWidget &window,
                           QSettings &settings,
                           const QSize &defaultSize,
                           const QList<QRect> &availableScreens,
                           const QRect &primaryAvailable) {
    settings.sync();
    const QRect savedNormalRect = settings.value(settingskeys::kMainWindowNormalGeometry).toRect();
    const auto savedState = settings.value(settingskeys::kMainWindowState);
    // Older settings may only have Qt's geometry record, which Qt can reject after a screen change.
    const bool restoredLegacy = (!isValidRect(savedNormalRect) || !savedState.isValid())
                                && window.restoreGeometry(settings.value(settingskeys::kMainWindowGeometry).toByteArray());
    if (isValidRect(savedNormalRect) || restoredLegacy) {
        const auto state = savedState.isValid() ? Qt::WindowStates::fromInt(savedState.toInt()) : window.windowState();
        const QRect normalRect = isValidRect(savedNormalRect) ? savedNormalRect : window.normalGeometry();
        const QRect clamped = clampWindowRectToScreens(normalRect, availableScreens, primaryAvailable);
        window.setWindowState(Qt::WindowNoState);
        window.setGeometry(clamped);
        window.setWindowState(state & kSavedWindowStates);
        if (window.isVisible()) clampWindowFrameToScreens(window, availableScreens, primaryAvailable);
        return true;
    }

    QSize targetSize = defaultSize;
    const QRect fallback = fallbackScreenRect(availableScreens, primaryAvailable);
    if (isValidRect(fallback)) {
        targetSize.setWidth(std::min(targetSize.width(), fallback.width()));
        targetSize.setHeight(std::min(targetSize.height(), fallback.height()));
    }
    window.resize(targetSize);
    if (window.isVisible()) clampWindowFrameToScreens(window, availableScreens, primaryAvailable);
    return false;
}

bool restoreWindowGeometry(QWidget &window, QSettings &settings, const QSize &defaultSize) {
    QRect primaryAvailable;
    const QList<QRect> availableScreens = currentAvailableScreens(primaryAvailable);
    return restoreWindowGeometry(window, settings, defaultSize, availableScreens, primaryAvailable);
}

} // namespace ldirstat
