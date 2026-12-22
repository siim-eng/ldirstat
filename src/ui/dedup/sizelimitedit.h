#pragma once

#include <QString>
#include <QWidget>

#include <cstdint>
#include <optional>

class QLineEdit;
class QSettings;
class QSlider;

namespace ldirstat {

inline constexpr uint64_t kSmallestSizeLimit = uint64_t{4} << 10;
inline constexpr uint64_t kLargestSizeLimit = uint64_t{10} << 30;
inline constexpr uint64_t kDefaultSizeLimit = uint64_t{1} << 20;

// "1.5 MB", "700k" or "2 GiB", in 1024-based units. A number without a unit means MB.
std::optional<uint64_t> parseSizeLimit(const QString &text);
// The largest fitting unit with at most two decimals.
QString formatSizeLimit(uint64_t bytes);

uint64_t loadDuplicatesMinimumSize(const QSettings &settings);

// A logarithmic slider linked to an edit box. The slider moves in powers of two up to 8 GB, then 10 GB.
// A typed size is kept exactly and moves the slider to the nearest step.
class SizeLimitEdit : public QWidget {
    Q_OBJECT

public:
    explicit SizeLimitEdit(uint64_t bytes, QWidget *parent = nullptr);

    uint64_t value() const { return value_; }

    // Takes over text that is still being edited. Invalid text reverts to the last valid size.
    void commitText();

signals:
    void valueChanged(uint64_t bytes);

private:
    void setValue(uint64_t bytes);

    QSlider *slider_ = nullptr;
    QLineEdit *edit_ = nullptr;
    uint64_t value_ = kDefaultSizeLimit;
};

} // namespace ldirstat
