// Copyright (c) 2026 Valkyrian Labs LLC
#include "pricebot/stop.hpp"

#include <cerrno>
#include <climits>
#include <csignal>
#include <fcntl.h>
#include <poll.h>
#include <system_error>
#include <unistd.h>

namespace vh::pricebot {

namespace {

static_assert(std::atomic<bool>::is_always_lock_free, "a signal handler may only touch lock-free atomics");

std::atomic<const StopSignal*> g_handler_target{nullptr};

extern "C" void on_stop_signal(int /*signal*/) {
    const int saved = errno;
    if (const StopSignal* stop = g_handler_target.load()) stop->request_stop();
    errno = saved;
}

void set_flags(int fd) {
    if (::fcntl(fd, F_SETFD, FD_CLOEXEC) != 0 || ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL) | O_NONBLOCK) != 0)
        throw std::system_error(errno, std::generic_category(), "cannot configure the stop pipe");
}

}  // namespace

StopSignal::StopSignal() {
    int fds[2];
    if (::pipe(fds) != 0) throw std::system_error(errno, std::generic_category(), "cannot create the stop pipe");
    read_fd_ = fds[0];
    write_fd_ = fds[1];
    try {
        set_flags(read_fd_);
        set_flags(write_fd_);
    } catch (...) {
        ::close(read_fd_);
        ::close(write_fd_);
        throw;
    }
}

StopSignal::~StopSignal() {
    const StopSignal* self = this;
    g_handler_target.compare_exchange_strong(self, nullptr);
    ::close(read_fd_);
    ::close(write_fd_);
}

void StopSignal::request_stop() const noexcept {
    requested_.store(true);
    const char byte = 1;
    // A full pipe already wakes every waiter; nothing else can go wrong that a handler could act on.
    [[maybe_unused]] const ssize_t written = ::write(write_fd_, &byte, 1);
}

bool StopSignal::stop_requested() const noexcept { return requested_.load(); }

bool StopSignal::wait_for(std::chrono::milliseconds duration) const {
    const auto deadline = std::chrono::steady_clock::now() + duration;
    while (!stop_requested()) {
        const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - std::chrono::steady_clock::now());
        if (left.count() <= 0) break;
        pollfd fd{read_fd_, POLLIN, 0};
        const int timeout = left.count() > INT_MAX ? INT_MAX : static_cast<int>(left.count());
        if (::poll(&fd, 1, timeout) < 0 && errno != EINTR)
            throw std::system_error(errno, std::generic_category(), "cannot wait on the stop pipe");
    }
    return stop_requested();
}

void install_stop_handlers(const StopSignal& stop) {
    g_handler_target.store(&stop);
    struct sigaction action {};
    action.sa_handler = on_stop_signal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = SA_RESTART;
    for (const int signal : {SIGTERM, SIGINT})
        if (::sigaction(signal, &action, nullptr) != 0)
            throw std::system_error(errno, std::generic_category(), "cannot install the stop signal handlers");
}

}  // namespace vh::pricebot
