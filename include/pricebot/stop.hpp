// Copyright (c) 2026 Valkyrian Labs LLC
#pragma once

#include <atomic>
#include <chrono>

// A one-way stop request that a signal handler may raise and that waits can be interrupted by: the hosted daemon's
// SIGTERM/SIGINT. request_stop() only stores a flag and writes one byte to a pipe, both async-signal-safe; wait_for()
// polls the pipe's read end, so a wait in progress wakes at once. Once requested, a stop stays requested.
namespace vh::pricebot {

class StopSignal {
public:
    // Throws std::system_error when the pipe cannot be created.
    StopSignal();
    StopSignal(const StopSignal&) = delete;
    StopSignal& operator=(const StopSignal&) = delete;
    ~StopSignal();

    // Async-signal-safe.
    void request_stop() const noexcept;
    [[nodiscard]] bool stop_requested() const noexcept;

    // Waits `duration` or until a stop is requested, whichever is first. Returns stop_requested().
    bool wait_for(std::chrono::milliseconds duration) const;

private:
    mutable std::atomic<bool> requested_{false};
    int read_fd_{-1};
    int write_fd_{-1};
};

// Routes SIGTERM and SIGINT to `stop.request_stop()` for the rest of the process (the daemon's `run`). `stop` must
// outlive every signal that can arrive.
void install_stop_handlers(const StopSignal& stop);

}  // namespace vh::pricebot
