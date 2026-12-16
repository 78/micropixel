// SPDX-License-Identifier: Apache-2.0
#include <cstdint>
#include <cstdlib>
#include <iostream>

#include "platform/drivers/rtc/pcf8563_codec.hpp"

namespace {

using micropixel::platform::drivers::pcf8563::Decode;
using micropixel::platform::drivers::pcf8563::Encode;
using micropixel::platform::drivers::pcf8563::Fields;
using micropixel::platform::drivers::pcf8563::FromBcd;
using micropixel::platform::drivers::pcf8563::FromEpochSeconds;
using micropixel::platform::drivers::pcf8563::IsBcdByte;
using micropixel::platform::drivers::pcf8563::IsPlausible;
using micropixel::platform::drivers::pcf8563::kCenturyMask;
using micropixel::platform::drivers::pcf8563::kVoltageLowMask;
using micropixel::platform::drivers::pcf8563::Time;
using micropixel::platform::drivers::pcf8563::ToBcd;
using micropixel::platform::drivers::pcf8563::ToEpochSeconds;
using micropixel::platform::drivers::pcf8563::VoltageLow;
using micropixel::platform::drivers::pcf8563::WeekdayFromEpochSeconds;

void Check(bool condition, const char* message) {
    if (!condition) {
        std::cerr << "FAIL: " << message << '\n';
        std::exit(1);
    }
}

void BcdConversion() {
    static_assert(ToBcd(0U) == 0x00U);
    static_assert(ToBcd(9U) == 0x09U);
    static_assert(ToBcd(26U) == 0x26U);
    static_assert(ToBcd(59U) == 0x59U);
    static_assert(FromBcd(0x00U) == 0U);
    static_assert(FromBcd(0x26U) == 26U);
    static_assert(FromBcd(0x59U) == 59U);
    static_assert(IsBcdByte(0x00U));
    static_assert(IsBcdByte(0x59U));
    static_assert(!IsBcdByte(0x1AU));
    static_assert(!IsBcdByte(0xA0U));
}

void VoltageLowFlag() {
    static_assert(VoltageLow(Fields{kVoltageLowMask | 0x59U, 0x00U, 0x00U, 0x01U, 0x00U, 0x01U, 0x26U}));
    static_assert(!VoltageLow(Fields{0x59U, 0x00U, 0x00U, 0x01U, 0x00U, 0x01U, 0x26U}));

    Fields encoded{};
    encoded.vl_second = kVoltageLowMask;
    Encode(Time{2026U, 10U, 4U, 13U, 0U, 59U}, encoded);
    Check(!VoltageLow(encoded), "Encode must clear the voltage-low flag");
    Check(encoded.vl_second == 0x59U, "encoded seconds must retain BCD value after clearing VL");
}

void EpochAnchors() {
    Check(ToEpochSeconds(Time{1970U, 1U, 1U, 0U, 0U, 0U}) == 0, "1970-01-01 is the epoch");
    Check(ToEpochSeconds(Time{2000U, 3U, 1U, 0U, 0U, 0U}) == 951868800, "2000-03-01 anchor");
    Check(ToEpochSeconds(Time{2024U, 1U, 1U, 0U, 0U, 0U}) == 1704067200, "2024-01-01 anchor");
    Check(ToEpochSeconds(Time{2026U, 10U, 4U, 13U, 0U, 0U}) == 1791118800, "2026-10-04 anchor");
    Check(ToEpochSeconds(Time{2026U, 12U, 31U, 23U, 59U, 59U}) == 1798761599, "end-of-year anchor");
    Check(ToEpochSeconds(Time{2028U, 2U, 29U, 12U, 34U, 56U}) == 1835440496, "leap-day anchor");
    Check(WeekdayFromEpochSeconds(0) == 4U, "1970-01-01 was a Thursday");
    Check(WeekdayFromEpochSeconds(1791118800) == 0U, "2026-10-04 is a Sunday");
}

void RoundTripsEveryMinute() {
    for (int64_t seconds = 1704067200; seconds < 1798761600; seconds += 60) {
        Time decoded{};
        Check(FromEpochSeconds(seconds, decoded), "in-range epoch must decode");
        Check(ToEpochSeconds(decoded) == seconds, "epoch decode/encode round trip");
    }

    // Exercise wire-register round trip across leap day and year boundaries.
    constexpr Time kSamples[] = {
        {2024U, 2U, 29U, 23U, 59U, 59U},
        {2024U, 3U, 1U, 0U, 0U, 0U},
        {2026U, 12U, 31U, 23U, 59U, 59U},
        {2028U, 2U, 29U, 12U, 34U, 56U},
        {2099U, 12U, 31U, 23U, 59U, 59U},
    };
    for (const Time& sample : kSamples) {
        Fields fields{};
        Encode(sample, fields);
        Time decoded{};
        Check(Decode(fields, decoded), "encoded sample must decode");
        Check(decoded.year == sample.year && decoded.month == sample.month && decoded.day == sample.day &&
                  decoded.hour == sample.hour && decoded.minute == sample.minute && decoded.second == sample.second,
              "wire-register round trip must preserve calendar fields");
    }
}

void DecodeMasksReservedBitsAndCentury() {
    // Unused bits (VL bit 7 of seconds, bit 7 of minutes, bits 6-7 of hours,
    // bits 6-7 of days, bits 3-7 of weekdays, bits 5-6 of months) must be
    // masked out.
    const Fields fields{0x59U | kVoltageLowMask, 0x59U | 0x80U, 0x13U | 0xC0U, 0x04U | 0xC0U,
                        0x00U | 0xF8U,           0x10U | 0x60U, 0x26U};
    Time decoded{};
    Check(Decode(fields, decoded), "reserved bits must not invalidate a reading");
    Check(decoded.year == 2026U && decoded.month == 10U && decoded.day == 4U && decoded.hour == 13U &&
              decoded.minute == 59U && decoded.second == 59U,
          "masked fields must keep their value");

    // Century bit = 1 selects 1900..1999.
    const Fields century_1900{0x00U, 0x00U, 0x00U, 0x31U, 0x05U, static_cast<uint8_t>(0x12U | kCenturyMask), 0x99U};
    Check(Decode(century_1900, decoded), "century-bit reading must decode");
    Check(decoded.year == 1999U && decoded.month == 12U && decoded.day == 31U,
          "century bit set must decode to 1900..1999");
    Check(!IsPlausible(decoded), "1999 is outside the plausible wall-clock window");
}

void DecodeRejectsNoise() {
    Time decoded{};
    // Non-BCD second (low nibble > 9).
    Check(!Decode(Fields{0x4AU, 0x00U, 0x00U, 0x01U, 0x00U, 0x01U, 0x24U}, decoded), "non-BCD second is rejected");
    // Non-BCD year.
    Check(!Decode(Fields{0x00U, 0x00U, 0x00U, 0x01U, 0x00U, 0x01U, 0xFAU}, decoded), "non-BCD year is rejected");
    // Day 0 is valid BCD but not a calendar date.
    Check(!Decode(Fields{0x00U, 0x00U, 0x00U, 0x00U, 0x00U, 0x01U, 0x24U}, decoded), "day 0 is rejected");
    // Month 13.
    Check(!Decode(Fields{0x00U, 0x00U, 0x00U, 0x01U, 0x00U, 0x13U, 0x24U}, decoded), "month 13 is rejected");
    // Hour 24.
    Check(!Decode(Fields{0x00U, 0x00U, 0x24U, 0x01U, 0x00U, 0x01U, 0x24U}, decoded), "hour 24 is rejected");
    // Weekday 7 is outside Sunday..Saturday (0..6).
    Check(!Decode(Fields{0x00U, 0x00U, 0x00U, 0x01U, 0x07U, 0x01U, 0x24U}, decoded), "weekday 7 is rejected");
}

void EncodeWritesWireOrderWithWeekday() {
    Fields fields{};
    Encode(Time{2026U, 10U, 4U, 13U, 59U, 59U}, fields);
    Check(fields.vl_second == 0x59U && fields.minute == 0x59U && fields.hour == 0x13U && fields.day == 0x04U &&
              fields.century_month == 0x10U && fields.year == 0x26U,
          "encoded calendar must be BCD in PCF8563 wire order");
    Check(fields.weekday == 0x00U, "Sunday must encode as weekday 0");
    Check((fields.century_month & kCenturyMask) == 0U, "2000..2099 must clear the century bit");

    Fields monday{};
    Encode(Time{2026U, 10U, 5U, 0U, 0U, 0U}, monday);
    Check(monday.weekday == 0x01U, "Monday must encode as weekday 1");
}

void PlausibilityWindow() {
    static_assert(IsPlausible(Time{2026U, 10U, 4U, 13U, 0U, 0U}));
    static_assert(!IsPlausible(Time{2000U, 1U, 1U, 0U, 0U, 0U}));
    static_assert(!IsPlausible(Time{2023U, 12U, 31U, 23U, 59U, 59U}));
    static_assert(!IsPlausible(Time{2026U, 0U, 4U, 0U, 0U, 0U}));
    static_assert(!IsPlausible(Time{2026U, 10U, 4U, 24U, 0U, 0U}));

    Time decoded{};
    Check(!FromEpochSeconds(0, decoded), "1970 predates the chip's two-digit year range");
    Check(FromEpochSeconds(946684800, decoded) && decoded.year == 2000U, "2000 is the oldest storable year");
    Check(!IsPlausible(decoded), "a never-set calendar is not plausible");
    Check(!FromEpochSeconds(4102444800, decoded), "2100 must not be stored");
}

}  // namespace

int main() {
    BcdConversion();
    VoltageLowFlag();
    EpochAnchors();
    RoundTripsEveryMinute();
    DecodeMasksReservedBitsAndCentury();
    DecodeRejectsNoise();
    EncodeWritesWireOrderWithWeekday();
    PlausibilityWindow();
    return 0;
}
