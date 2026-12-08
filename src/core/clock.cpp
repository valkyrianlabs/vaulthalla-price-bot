// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/clock.hpp"

#include "pricebot/stop.hpp"

#include <cstdio>
#include <thread>

namespace vh::pricebot {

namespace {

// Howard Hinnant's civil-calendar conversions (public domain), so no time-zone database or locale is involved.
struct Civil {
    long long year;
    unsigned month;
    unsigned day;
};

Civil civil_from_days(long long z) {
    z += 719468;
    const long long era = (z >= 0 ? z : z - 146096) / 146097;
    const auto doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    const unsigned d = doy - (153 * mp + 2) / 5 + 1;
    const unsigned m = mp < 10 ? mp + 3 : mp - 9;
    return {static_cast<long long>(yoe) + era * 400 + (m <= 2 ? 1 : 0), m, d};
}

long long days_from_civil(long long y, unsigned m, unsigned d) {
    y -= m <= 2 ? 1 : 0;
    const long long era = (y >= 0 ? y : y - 399) / 400;
    const auto yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<long long>(doe) - 719468;
}

struct Fields {
    Civil date;
    long long hour, minute, second;
};

Fields fields(Seconds time) {
    const long long total = time.time_since_epoch().count();
    long long days = total / 86400;
    long long rest = total % 86400;
    if (rest < 0) {
        rest += 86400;
        --days;
    }
    return {civil_from_days(days), rest / 3600, rest % 3600 / 60, rest % 60};
}

bool digits(std::string_view text, std::size_t at, std::size_t count, long long& out) {
    out = 0;
    for (std::size_t i = at; i < at + count; ++i) {
        if (text[i] < '0' || text[i] > '9') return false;
        out = out * 10 + (text[i] - '0');
    }
    return true;
}

}  // namespace

Seconds SystemClock::now() const { return std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()); }

void SystemClock::sleep_for(std::chrono::seconds duration) const { std::this_thread::sleep_for(duration); }

bool SystemClock::wait_for(std::chrono::seconds duration, const StopSignal& stop) const { return stop.wait_for(duration); }

bool Clock::wait_for(std::chrono::seconds duration, const StopSignal& stop) const {
    if (stop.stop_requested()) return true;
    sleep_for(duration);
    return stop.stop_requested();
}

std::string iso_utc(Seconds time) {
    const Fields f = fields(time);
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%04lld-%02u-%02uT%02lld:%02lld:%02lldZ", f.date.year, f.date.month, f.date.day,
                  f.hour, f.minute, f.second);
    return buffer;
}

std::string catalog_version_at(Seconds time) {
    const Fields f = fields(time);
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%04lld%02u%02uT%02lld%02lld%02lldZ", f.date.year, f.date.month, f.date.day, f.hour,
                  f.minute, f.second);
    return buffer;
}

std::optional<Seconds> parse_iso_utc(std::string_view text) {
    // YYYY-MM-DDTHH:MM:SSZ
    if (text.size() != 20 || text[4] != '-' || text[7] != '-' || text[10] != 'T' || text[13] != ':' || text[16] != ':' ||
        text[19] != 'Z')
        return std::nullopt;
    long long y = 0, mo = 0, d = 0, h = 0, mi = 0, s = 0;
    if (!digits(text, 0, 4, y) || !digits(text, 5, 2, mo) || !digits(text, 8, 2, d) || !digits(text, 11, 2, h) ||
        !digits(text, 14, 2, mi) || !digits(text, 17, 2, s))
        return std::nullopt;
    if (mo < 1 || mo > 12 || d < 1 || h > 23 || mi > 59 || s > 59) return std::nullopt;
    const long long days = days_from_civil(y, static_cast<unsigned>(mo), static_cast<unsigned>(d));
    // Reject a day past the end of its month (2026-02-30) by converting back.
    const Civil back = civil_from_days(days);
    if (back.year != y || back.month != mo || back.day != d) return std::nullopt;
    return Seconds{std::chrono::seconds{days * 86400 + h * 3600 + mi * 60 + s}};
}

}  // namespace vh::pricebot
