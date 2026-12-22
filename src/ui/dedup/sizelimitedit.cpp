#include "sizelimitedit.h"

#include "appsettings.h"

#include <QHBoxLayout>
#include <QLineEdit>
#include <QRegularExpression>
#include <QSignalBlocker>
#include <QSlider>

#include <algorithm>
#include <array>
#include <cmath>

namespace ldirstat {
namespace {

constexpr int kSmallestPower = 12; // 4 KB
constexpr int kLargestPower = 33;  // 8 GB
constexpr int kLastStep = kLargestPower - kSmallestPower + 1;

uint64_t sizeAtStep(int step) {
    return step >= kLastStep ? kLargestSizeLimit : uint64_t{1} << (kSmallestPower + step);
}

int nearestStep(uint64_t bytes) {
    if (bytes >= (sizeAtStep(kLastStep - 1) + kLargestSizeLimit) / 2) return kLastStep;
    const int step = static_cast<int>(std::lround(std::log2(static_cast<double>(bytes)))) - kSmallestPower;
    return std::clamp(step, 0, kLastStep - 1);
}

} // namespace

std::optional<uint64_t> parseSizeLimit(const QString &text) {
    static const QRegularExpression pattern(QStringLiteral(R"(^\s*(\d+(?:[.,]\d*)?)\s*(?:([KMGT]?)(?:i?B)?)\s*$)"),
                                            QRegularExpression::CaseInsensitiveOption);
    const QRegularExpressionMatch match = pattern.match(text);
    if (!match.hasMatch()) return std::nullopt;
    bool ok = false;
    const double number = match.captured(1).replace(u',', u'.').toDouble(&ok);
    if (!ok) return std::nullopt;

    const QString prefix = match.captured(2).toUpper();
    const bool hasUnit = !prefix.isEmpty() || text.trimmed().endsWith(u'b', Qt::CaseInsensitive);
    const int power = hasUnit ? static_cast<int>(QStringLiteral("KMGT").indexOf(prefix.isEmpty() ? u' ' : prefix[0])) + 1 : 2;
    const double bytes = std::round(std::ldexp(number, 10 * power));
    // Clamp before the conversion, which is undefined for values that do not fit.
    return static_cast<uint64_t>(
        std::clamp(bytes, static_cast<double>(kSmallestSizeLimit), static_cast<double>(kLargestSizeLimit)));
}

QString formatSizeLimit(uint64_t bytes) {
    static constexpr std::array units{"B", "KB", "MB", "GB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    for (; value >= 1024 && unit + 1 < units.size(); ++unit)
        value /= 1024;
    QString number = QString::number(value, 'f', 2);
    while (number.endsWith(u'0'))
        number.chop(1);
    if (number.endsWith(u'.')) number.chop(1);
    return number + u' ' + QLatin1String(units[unit]);
}

uint64_t loadDuplicatesMinimumSize(const QSettings &settings) {
    bool ok = false;
    const qulonglong bytes = settings.value(settingskeys::kDuplicatesMinimumSize).toULongLong(&ok);
    return ok ? std::clamp<uint64_t>(bytes, kSmallestSizeLimit, kLargestSizeLimit) : kDefaultSizeLimit;
}

SizeLimitEdit::SizeLimitEdit(uint64_t bytes, QWidget *parent)
    : QWidget(parent),
      value_(std::clamp(bytes, kSmallestSizeLimit, kLargestSizeLimit)) {
    slider_ = new QSlider(Qt::Horizontal, this);
    slider_->setRange(0, kLastStep);
    slider_->setPageStep(3);
    slider_->setMinimumWidth(180);
    slider_->setValue(nearestStep(value_));
    edit_ = new QLineEdit(formatSizeLimit(value_), this);
    edit_->setFixedWidth(edit_->fontMetrics().horizontalAdvance(QStringLiteral("9999.99 MB")) + 24);
    setFocusProxy(edit_);

    auto *layout = new QHBoxLayout(this);
    layout->setContentsMargins(0, 0, 0, 0);
    layout->addWidget(slider_, 1);
    layout->addWidget(edit_);

    connect(slider_, &QSlider::valueChanged, this, [this](int step) {
        setValue(sizeAtStep(step));
        edit_->setText(formatSizeLimit(value_));
    });
    connect(edit_, &QLineEdit::editingFinished, this, &SizeLimitEdit::commitText);
}

void SizeLimitEdit::commitText() {
    // Untouched text can be a rounded form of the exact value.
    if (!edit_->isModified()) return;
    if (const std::optional<uint64_t> bytes = parseSizeLimit(edit_->text())) {
        const QSignalBlocker blocker(slider_);
        slider_->setValue(nearestStep(*bytes));
        setValue(*bytes);
    }
    edit_->setText(formatSizeLimit(value_));
}

void SizeLimitEdit::setValue(uint64_t bytes) {
    if (value_ == bytes) return;
    value_ = bytes;
    emit valueChanged(bytes);
}

} // namespace ldirstat
