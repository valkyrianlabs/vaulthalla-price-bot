// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <chrono>
#include <optional>
#include <string>
#include <string_view>

// The one clock refresh, publish and the daemon read, so tests run on a fixed time and never wait. Times are whole
// seconds in UTC, as the reference writes them (utc_now_iso(): microseconds dropped, "Z" suffix).
namespace vh::pricebot {

using Seconds = std::chrono::sys_seconds;

class StopSignal;

class Clock {
public:
    virtual ~Clock() = default;
    [[nodiscard]] virtual Seconds now() const = 0;
    // Waits between fetch retries. A test clock advances its time instead of sleeping.
    virtual void sleep_for(std::chrono::seconds duration) const = 0;
    // The daemon's waits: `duration` or until `stop` is requested, whichever is first; returns whether a stop was
    // requested. The default sleeps the whole duration (sleep_for) and only checks `stop` before and after; a clock that
    // can be interrupted overrides it.
    virtual bool wait_for(std::chrono::seconds duration, const StopSignal& stop) const;
};

// The system clock, truncated to whole seconds.
class SystemClock final : public Clock {
public:
    [[nodiscard]] Seconds now() const override;
    void sleep_for(std::chrono::seconds duration) const override;
    bool wait_for(std::chrono::seconds duration, const StopSignal& stop) const override;
};

// "2026-12-07T12:00:00Z" (utc_now_iso()).
[[nodiscard]] std::string iso_utc(Seconds time);

// The inverse of iso_utc for exactly that form; anything else is nullopt.
[[nodiscard]] std::optional<Seconds> parse_iso_utc(std::string_view text);

// "20261207T120000Z" (make_catalog_version()).
[[nodiscard]] std::string catalog_version_at(Seconds time);

}  // namespace vh::pricebot
