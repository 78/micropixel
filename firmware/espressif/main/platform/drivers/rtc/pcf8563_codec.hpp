// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

// Register-level conversion for the NXP PCF8563 real-time clock (calendar
// registers 0x02..0x08). This header stays free of ESP-IDF headers so host
// tests can cover the BCD and calendar arithmetic; the I2C transport lives in
// pcf8563.hpp and the system-clock policy in the board's RtcClock.
namespace micropixel::platform::drivers::pcf8563 {

// Calendar registers 0x02..0x08 in wire order. Unlike RX8130, PCF8563 places
// Days (0x05) before Weekdays (0x06), carries the Voltage Low flag (VL) in bit
// 7 of VL_seconds (0x02), and carries the Century bit (C) in bit 7 of
// Century_months (0x07; 0 = 2000..2099, matching Seeed's D1001 BSP).
struct Fields final {
    uint8_t vl_second{};
    uint8_t minute{};
    uint8_t hour{};
    uint8_t day{};
    uint8_t weekday{};
    uint8_t century_month{};
    uint8_t year{};
};

inline constexpr uint8_t kCalendarRegisterSize = 7U;
inline constexpr uint8_t kVoltageLowMask = 0x80U;
inline constexpr uint8_t kCenturyMask = 0x80U;

// Decoded calendar value in UTC.
struct Time final {
    uint16_t year{};
    uint8_t month{};
    uint8_t day{};
    uint8_t hour{};
    uint8_t minute{};
    uint8_t second{};
};

inline constexpr int64_t kSecondsPerMinute = 60;
inline constexpr int64_t kSecondsPerHour = 3600;
inline constexpr int64_t kSecondsPerDay = 86400;

inline constexpr uint16_t kEarliestPlausibleYear = 2024U;
inline constexpr uint16_t kLatestPlausibleYear = 2099U;
inline constexpr uint16_t kFirstTwoDigitYear = 2000U;
inline constexpr uint16_t kLastTwoDigitYear = 2099U;

[[nodiscard]] constexpr bool VoltageLow(const Fields& fields) { return (fields.vl_second & kVoltageLowMask) != 0U; }

[[nodiscard]] constexpr bool IsBcdByte(uint8_t value) { return (value & 0x0FU) <= 9U && ((value >> 4U) & 0x0FU) <= 9U; }

[[nodiscard]] constexpr uint8_t ToBcd(uint8_t value) {
    return static_cast<uint8_t>(((value / 10U) << 4U) | (value % 10U));
}

[[nodiscard]] constexpr uint8_t FromBcd(uint8_t value) {
    return static_cast<uint8_t>((static_cast<uint32_t>(value >> 4U) & 0x0FU) * 10U + (value & 0x0FU));
}

// Days since 1970-01-01 for a proleptic Gregorian date (days_from_civil).
[[nodiscard]] constexpr int64_t DaysFromCivil(uint16_t year, uint8_t month, uint8_t day) {
    const int32_t adjusted_year = static_cast<int32_t>(year) - (month <= 2U ? 1 : 0);
    const int32_t era = (adjusted_year >= 0 ? adjusted_year : adjusted_year - 399) / 400;
    const uint32_t year_of_era = static_cast<uint32_t>(adjusted_year - era * 400);
    const int32_t month_offset = month > 2U ? -3 : 9;
    const uint32_t day_of_year =
        static_cast<uint32_t>((153 * (static_cast<int32_t>(month) + month_offset) + 2) / 5) + day - 1U;
    const uint32_t day_of_era = year_of_era * 365U + year_of_era / 4U - year_of_era / 100U + day_of_year;
    return static_cast<int64_t>(era) * 146097 + static_cast<int64_t>(day_of_era) - 719468;
}

// Inverse of DaysFromCivil.
constexpr void CivilFromDays(int64_t days, uint16_t& year, uint8_t& month, uint8_t& day) {
    days += 719468;
    const int64_t era = (days >= 0 ? days : days - 146096) / 146097;
    const uint32_t day_of_era = static_cast<uint32_t>(days - era * 146097);
    const uint32_t year_of_era = (day_of_era - day_of_era / 1460U + day_of_era / 36524U - day_of_era / 146096U) / 365U;
    const int64_t computed_year = static_cast<int64_t>(year_of_era) + era * 400;
    const uint32_t day_of_year = day_of_era - (365U * year_of_era + year_of_era / 4U - year_of_era / 100U);
    const uint32_t month_prime = (5U * day_of_year + 2U) / 153U;
    const int32_t month_adjust = month_prime < 10U ? 3 : -9;
    day = static_cast<uint8_t>(day_of_year - (153U * month_prime + 2U) / 5U + 1U);
    month = static_cast<uint8_t>(static_cast<int32_t>(month_prime) + month_adjust);
    year = static_cast<uint16_t>(computed_year + (month <= 2U ? 1 : 0));
}

// Weekday with Sunday = 0 (PCF8563 Weekdays register 0x06); 1970-01-01 was Thursday.
[[nodiscard]] constexpr uint8_t WeekdayFromEpochSeconds(int64_t seconds) {
    int64_t days = seconds / kSecondsPerDay;
    if (seconds % kSecondsPerDay < 0) {
        --days;
    }
    int64_t weekday = (days + 4) % 7;
    if (weekday < 0) {
        weekday += 7;
    }
    return static_cast<uint8_t>(weekday);
}

[[nodiscard]] constexpr bool IsValidCalendar(const Time& time) {
    return time.month >= 1U && time.month <= 12U && time.day >= 1U && time.day <= 31U && time.hour <= 23U &&
           time.minute <= 59U && time.second <= 59U;
}

[[nodiscard]] constexpr bool IsPlausible(const Time& time) {
    return time.year >= kEarliestPlausibleYear && time.year <= kLatestPlausibleYear && IsValidCalendar(time);
}

[[nodiscard]] constexpr int64_t ToEpochSeconds(const Time& time) {
    return DaysFromCivil(time.year, time.month, time.day) * kSecondsPerDay +
           static_cast<int64_t>(time.hour) * kSecondsPerHour + static_cast<int64_t>(time.minute) * kSecondsPerMinute +
           time.second;
}

[[nodiscard]] constexpr bool FromEpochSeconds(int64_t seconds, Time& out) {
    int64_t days = seconds / kSecondsPerDay;
    int64_t seconds_of_day = seconds % kSecondsPerDay;
    if (seconds_of_day < 0) {
        seconds_of_day += kSecondsPerDay;
        --days;
    }
    uint16_t year = 0U;
    uint8_t month = 0U;
    uint8_t day = 0U;
    CivilFromDays(days, year, month, day);
    out = {year,
           month,
           day,
           static_cast<uint8_t>(seconds_of_day / kSecondsPerHour),
           static_cast<uint8_t>((seconds_of_day / kSecondsPerMinute) % kSecondsPerMinute),
           static_cast<uint8_t>(seconds_of_day % kSecondsPerMinute)};
    return year >= kFirstTwoDigitYear && year <= kLastTwoDigitYear;
}

[[nodiscard]] constexpr bool Decode(const Fields& fields, Time& out) {
    const uint8_t second = static_cast<uint8_t>(fields.vl_second & 0x7FU);
    const uint8_t minute = static_cast<uint8_t>(fields.minute & 0x7FU);
    const uint8_t hour = static_cast<uint8_t>(fields.hour & 0x3FU);
    const uint8_t day = static_cast<uint8_t>(fields.day & 0x3FU);
    const uint8_t weekday = static_cast<uint8_t>(fields.weekday & 0x07U);
    const uint8_t month = static_cast<uint8_t>(fields.century_month & 0x1FU);
    if (!IsBcdByte(second) || !IsBcdByte(minute) || !IsBcdByte(hour) || !IsBcdByte(day) || !IsBcdByte(month) ||
        !IsBcdByte(fields.year) || weekday > 6U) {
        return false;
    }
    const uint16_t century_base = (fields.century_month & kCenturyMask) != 0U ? 1900U : 2000U;
    const Time decoded{static_cast<uint16_t>(century_base + FromBcd(fields.year)),
                       FromBcd(month),
                       FromBcd(day),
                       FromBcd(hour),
                       FromBcd(minute),
                       FromBcd(second)};
    out = decoded;
    return IsValidCalendar(decoded);
}

constexpr void Encode(const Time& time, Fields& out) {
    // Clearing bit 7 of VL_seconds clears the chip's voltage-loss flag.
    out.vl_second = static_cast<uint8_t>(ToBcd(time.second) & 0x7FU);
    out.minute = ToBcd(time.minute);
    out.hour = ToBcd(time.hour);
    out.day = ToBcd(time.day);
    out.weekday = WeekdayFromEpochSeconds(ToEpochSeconds(time));
    // Century bit = 0 for 2000..2099 (consistent with Seeed's D1001 BSP).
    out.century_month = static_cast<uint8_t>(ToBcd(time.month) & 0x1FU);
    out.year = ToBcd(static_cast<uint8_t>(time.year % 100U));
}

}  // namespace micropixel::platform::drivers::pcf8563
