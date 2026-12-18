#pragma once

#include <QList>
#include <QRect>
#include <QSize>

#include <cstdint>

class QSettings;
class QWidget;

namespace ldirstat {

enum class GraphType : uint8_t {
    FlameGraph,
    HeaderTreeMap,
    PackedTreeMap,
};

inline constexpr GraphType kDefaultGraphType = GraphType::PackedTreeMap;

// Reads the saved graph type from settings, falling back to kDefaultGraphType if unset or invalid.
GraphType loadGraphType(QSettings &settings);

// Persists the selected graph type to settings.
void saveGraphType(QSettings &settings, GraphType type);

// Clamps windowRect so it fits completely inside a connected screen's available geometry.
// Chooses the screen with the largest overlap area. If windowRect does not overlap any screen
// (for example, a previously connected monitor was unplugged or the rect falls in an L-shaped
// dead zone), centers the size-clamped rect on primaryAvailable (or the first valid screen).
QRect clampWindowRectToScreens(const QRect &windowRect, const QList<QRect> &availableScreens, const QRect &primaryAvailable);

// Saves the normal client rectangle and maximized/fullscreen flags independently of Qt's geometry record.
void saveWindowGeometry(const QWidget &window, QSettings &settings);

// Restores the top-level window's geometry and clamps the saved normal rectangle against the
// connected screens' available geometries. Returns true if saved geometry was restored, or false
// if defaultSize (clamped to the fallback screen) was applied instead.
//
// Platform limitations:
// - Window frame borders may not be known until after show(); call clampWindowFrameToScreens()
//   once the window is visible (and after leaving maximized/fullscreen) to clamp frameGeometry().
// - On Wayland, compositors control top-level placement, so absolute positions are best-effort.
// - On multi-monitor X11, QScreen::availableGeometry() may include space reserved for panels.
bool restoreWindowGeometry(QWidget &window,
                           QSettings &settings,
                           const QSize &defaultSize,
                           const QList<QRect> &availableScreens,
                           const QRect &primaryAvailable);

// Convenience overload querying QGuiApplication::screens() and QGuiApplication::primaryScreen().
bool restoreWindowGeometry(QWidget &window, QSettings &settings, const QSize &defaultSize);

// Clamps a non-maximized, non-fullscreen window so its full frameGeometry() fits within a single
// connected screen's availableGeometry(). Does nothing while maximized/fullscreen or if the frame
// already fits.
void clampWindowFrameToScreens(QWidget &window, const QList<QRect> &availableScreens, const QRect &primaryAvailable);

// Convenience overload querying QGuiApplication::screens() and QGuiApplication::primaryScreen().
void clampWindowFrameToScreens(QWidget &window);

} // namespace ldirstat
