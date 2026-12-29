#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>

namespace ldirstat {

// Maps the int value of a scroll bar to a position in a list of rows with equal height.
// The value counts pixels. If the list has more pixels than an int can hold, the value counts rows.
struct RowScroll {
    int rows = 0;
    int rowHeight = 1;
    int viewHeight = 0;

    int64_t contentHeight() const { return int64_t{rows} * rowHeight; }
    int pixelsPerStep() const { return contentHeight() > std::numeric_limits<int>::max() ? rowHeight : 1; }
    int maximum() const { return stepsFor(contentHeight() - viewHeight); }
    int pageStep() const { return std::max(1, viewHeight / pixelsPerStep()); }
    int singleStep() const { return rowHeight / pixelsPerStep(); }

    // The first visible pixel of the list.
    int64_t offset(int value) const { return int64_t{value} * pixelsPerStep(); }
    // The top of a row, relative to the top of the view.
    int64_t rowTop(int row, int value) const { return int64_t{row} * rowHeight - offset(value); }
    int rowAt(int y, int value) const { return static_cast<int>((offset(value) + y) / rowHeight); }

    // The value closest to `value` that shows the whole row.
    int valueToShow(int row, int value) const {
        const int64_t top = rowTop(row, value);
        if (top < 0) return stepsFor(int64_t{row} * rowHeight);
        if (top + rowHeight > viewHeight) return stepsFor((int64_t{row} + 1) * rowHeight - viewHeight);
        return value;
    }

    // `rest` keeps the pixels that are less than a step for the next movement.
    int valueAfterWheel(int value, int pixels, int &rest) const {
        const int64_t moved = int64_t{rest} + pixels;
        const int64_t steps = moved / pixelsPerStep();
        rest = static_cast<int>(moved % pixelsPerStep());
        return static_cast<int>(std::clamp<int64_t>(value - steps, 0, maximum()));
    }

private:
    // Rounds up, so that the last row can be shown completely.
    int stepsFor(int64_t pixels) const {
        return static_cast<int>(std::max<int64_t>(0, (pixels + pixelsPerStep() - 1) / pixelsPerStep()));
    }
};

} // namespace ldirstat
