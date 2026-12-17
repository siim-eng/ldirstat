#define DOCTEST_CONFIG_IMPLEMENT_WITH_MAIN
#include "doctest/doctest.h"

#include "filelist/filelistfilters.h"

#include <QDate>
#include <QDateTime>
#include <QString>
#include <QTime>

#include <optional>

namespace doctest {
template<> struct StringMaker<QString> {
    static String convert(const QString &value) { return ('"' + value + '"').toUtf8().constData(); }
};
} // namespace doctest

using ldirstat::describeModifiedRange;
using ldirstat::epochMinutes;
using ldirstat::formatModifiedRange;
using ldirstat::kOpenEndMinutes;
using ldirstat::kOpenStartMinutes;
using ldirstat::localTimeOfMinutes;
using ldirstat::ModifiedPreset;
using ldirstat::modifiedPresetRange;
using ldirstat::ModifiedTimeRange;

namespace {

// Local time, like the File List's Modified column.
QDateTime local(int year, int month, int day, int hour, int minute, int second = 0) {
    return QDateTime(QDate(year, month, day), QTime(hour, minute, second));
}

uint32_t minutes(int year, int month, int day, int hour, int minute) {
    return epochMinutes(local(year, month, day, hour, minute));
}

} // namespace

TEST_CASE("epochMinutes rounds down and clamps to the stored minute range") {
    CHECK(epochMinutes(QDateTime()) == 0);
    CHECK(epochMinutes(QDateTime::fromSecsSinceEpoch(-120)) == 0);
    CHECK(epochMinutes(QDateTime::fromSecsSinceEpoch(119)) == 1);
    CHECK(epochMinutes(QDateTime::fromSecsSinceEpoch(120)) == 2);
    CHECK(epochMinutes(QDateTime::fromSecsSinceEpoch(static_cast<qint64>(kOpenEndMinutes) * 60 + 600)) == kOpenEndMinutes);
    CHECK(epochMinutes(localTimeOfMinutes(29'000'000)) == 29'000'000);
}

TEST_CASE("Modified presets turn into fixed ranges at the time they are picked") {
    const QDateTime now = local(2026, 12, 10, 14, 22, 37);

    SUBCASE("Any and Custom have no range of their own") {
        CHECK_FALSE(modifiedPresetRange(ModifiedPreset::Any, now).has_value());
        CHECK_FALSE(modifiedPresetRange(ModifiedPreset::Custom, now).has_value());
    }

    SUBCASE("Today starts at local midnight and has an open end") {
        const std::optional<ModifiedTimeRange> today = modifiedPresetRange(ModifiedPreset::Today, now);
        REQUIRE(today.has_value());
        CHECK(today->minMinutes == minutes(2026, 12, 10, 0, 0));
        CHECK(today->maxMinutes == kOpenEndMinutes);
    }

    SUBCASE("Last ... starts that far back from now, to the minute") {
        const std::optional<ModifiedTimeRange> week = modifiedPresetRange(ModifiedPreset::Last7Days, now);
        const std::optional<ModifiedTimeRange> month = modifiedPresetRange(ModifiedPreset::Last30Days, now);
        const std::optional<ModifiedTimeRange> year = modifiedPresetRange(ModifiedPreset::Last12Months, now);
        REQUIRE(week.has_value());
        REQUIRE(month.has_value());
        REQUIRE(year.has_value());
        CHECK(week->minMinutes == minutes(2026, 12, 3, 14, 22));
        CHECK(month->minMinutes == minutes(2026, 11, 10, 14, 22));
        CHECK(year->minMinutes == minutes(2025, 12, 10, 14, 22));
        CHECK(year->maxMinutes == kOpenEndMinutes);
    }

    SUBCASE("Older than ... ends the minute before the matching Last ... starts") {
        const std::optional<ModifiedTimeRange> older1 = modifiedPresetRange(ModifiedPreset::OlderThan1Year, now);
        const std::optional<ModifiedTimeRange> older2 = modifiedPresetRange(ModifiedPreset::OlderThan2Years, now);
        const std::optional<ModifiedTimeRange> older5 = modifiedPresetRange(ModifiedPreset::OlderThan5Years, now);
        const std::optional<ModifiedTimeRange> last12 = modifiedPresetRange(ModifiedPreset::Last12Months, now);
        REQUIRE(older1.has_value());
        REQUIRE(older2.has_value());
        REQUIRE(older5.has_value());
        REQUIRE(last12.has_value());
        CHECK(older1->minMinutes == kOpenStartMinutes);
        CHECK(older1->maxMinutes + 1 == last12->minMinutes);
        CHECK(older2->maxMinutes == minutes(2024, 12, 10, 14, 21));
        CHECK(older5->maxMinutes == minutes(2021, 12, 10, 14, 21));
    }
}

TEST_CASE("formatModifiedRange shows whole local days as dates") {
    CHECK(formatModifiedRange({minutes(2023, 10, 19, 0, 0), minutes(2024, 1, 4, 23, 59)}) == "2023-10-19 – 2024-01-04");
    CHECK(formatModifiedRange({minutes(2024, 6, 1, 0, 0), minutes(2024, 6, 1, 23, 59)}) == "2024-06-01");
    CHECK(formatModifiedRange({minutes(2023, 10, 19, 22, 57), minutes(2024, 1, 4, 0, 22)})
          == "2023-10-19 22:57 – 2024-01-04 00:22");
    // One end at a whole day is not enough.
    CHECK(formatModifiedRange({minutes(2023, 10, 19, 0, 0), minutes(2024, 1, 4, 0, 22)})
          == "2023-10-19 00:00 – 2024-01-04 00:22");
}

TEST_CASE("formatModifiedRange names open ends") {
    CHECK(formatModifiedRange({minutes(2023, 10, 19, 0, 0), kOpenEndMinutes}) == "since 2023-10-19");
    CHECK(formatModifiedRange({minutes(2023, 10, 19, 22, 57), kOpenEndMinutes}) == "since 2023-10-19 22:57");
    CHECK(formatModifiedRange({kOpenStartMinutes, minutes(2024, 1, 4, 23, 59)}) == "until 2024-01-04");
    CHECK(formatModifiedRange({kOpenStartMinutes, minutes(2024, 1, 4, 0, 22)}) == "until 2024-01-04 00:22");
    CHECK(formatModifiedRange({kOpenStartMinutes, kOpenEndMinutes}) == "any known time");
}

TEST_CASE("describeModifiedRange shows every bound to the minute") {
    CHECK(describeModifiedRange({minutes(2023, 10, 19, 0, 0), minutes(2024, 1, 4, 23, 59)})
          == "Modified 2023-10-19 00:00 through 2024-01-04 23:59");
    CHECK(describeModifiedRange({kOpenStartMinutes, minutes(2024, 1, 4, 23, 59)}) == "Modified 2024-01-04 23:59 or earlier");
    CHECK(describeModifiedRange({minutes(2023, 10, 19, 22, 57), kOpenEndMinutes}) == "Modified 2023-10-19 22:57 or later");
}
