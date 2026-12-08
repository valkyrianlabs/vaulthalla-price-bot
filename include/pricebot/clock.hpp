// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

// The one clock refresh and publish read, so tests run on a fixed time. Times are whole seconds in UTC, as the
// reference writes them (utc_now_iso(): microseconds dropped, "Z" suffix).
namespace vh::pricebot {

using Seconds = std::chrono::sys_seconds;

class Clock {
public:
    virtual ~Clock() = default;
    [[nodiscard]] virtual Seconds now() const = 0;
    // Waits between fetch retries. A test clock advances its time instead of sleeping.
    virtual void sleep_for(std::chrono::seconds duration) const = 0;
};

// The system clock, truncated to whole seconds.
class SystemClock final : public Clock {
public:
    [[nodiscard]] Seconds now() const override;
    void sleep_for(std::chrono::seconds duration) const override;
};

// "2026-12-07T12:00:00Z" (utc_now_iso()).
[[nodiscard]] std::string iso_utc(Seconds time);

// The inverse of iso_utc for exactly that form; anything else is nullopt.
[[nodiscard]] std::optional<Seconds> parse_iso_utc(std::string_view text);

// "20261207T120000Z" (make_catalog_version()).
[[nodiscard]] std::string catalog_version_at(Seconds time);

}  // namespace vh::pricebot
