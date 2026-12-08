#pragma once

#include "audio_backend.hpp"
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <csignal>
#include <poll.h>
#include <pthread.h>
#include <stdexcept>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <thread>
#include <unistd.h>

namespace crossfeed {

// Construct before backends/IPC create threads so they inherit the blocked mask.
class ShutdownSignals {
public:
    ShutdownSignals() {
        sigset_t mask;
        sigemptyset(&mask);
        sigaddset(&mask, SIGINT);
        sigaddset(&mask, SIGTERM);
        if (pthread_sigmask(SIG_BLOCK, &mask, &previous_) != 0)
            throw std::runtime_error("Cannot block shutdown signals");
        fd_ = signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK);
        if (fd_ < 0) {
            pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
            throw std::runtime_error("Cannot create shutdown signal descriptor");
        }
    }
    ~ShutdownSignals() {
        if (fd_ >= 0) {
            // Drain any remaining queued SIGINT/SIGTERM before restoring the
            // signal mask so a duplicate signal cannot terminate clean exit.
            signalfd_siginfo info{};
            while (true) {
                const ssize_t n = read(fd_, &info, sizeof(info));
                if (n == static_cast<ssize_t>(sizeof(info))) continue;
                if (n < 0 && errno == EINTR) continue;
                break;
            }
            close(fd_);
        }
        pthread_sigmask(SIG_SETMASK, &previous_, nullptr);
    }
    int fd() const { return fd_; }
    ShutdownSignals(const ShutdownSignals&) = delete;
    ShutdownSignals& operator=(const ShutdownSignals&) = delete;
private:
    sigset_t previous_{};
    int fd_ = -1;
};

// Declare after the backend: this joined watcher must die before its target.
class ShutdownWatcher {
public:
    ShutdownWatcher(const ShutdownSignals& signals, AudioBackend& backend)
        : wake_fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
        if (wake_fd_ < 0)
            throw std::runtime_error("Cannot create shutdown wakeup descriptor");
        thread_ = std::thread([this, &signals, &backend] {
            while (!done_.load(std::memory_order_acquire)) {
                pollfd pfds[2] = {
                    {signals.fd(), POLLIN, 0},
                    {wake_fd_, POLLIN, 0},
                };
                const int rc = poll(pfds, 2, -1);
                if (rc < 0) {
                    if (errno == EINTR) continue;
                    break;
                }
                if (pfds[0].revents & POLLIN) {
                    signalfd_siginfo info{};
                    bool signaled = false;
                    while (true) {
                        const ssize_t n = read(signals.fd(), &info, sizeof(info));
                        if (n == static_cast<ssize_t>(sizeof(info))) {
                            signaled = true;
                            continue;
                        }
                        if (n < 0 && errno == EINTR) continue;
                        break;
                    }
                    if (signaled) backend.stop();
                }
                if (pfds[1].revents & POLLIN) {
                    uint64_t val = 0;
                    (void)read(wake_fd_, &val, sizeof(val));
                }
            }
        });
    }
    ~ShutdownWatcher() {
        done_.store(true, std::memory_order_release);
        if (wake_fd_ >= 0) {
            const uint64_t one = 1;
            (void)write(wake_fd_, &one, sizeof(one));
        }
        if (thread_.joinable()) thread_.join();
        if (wake_fd_ >= 0) close(wake_fd_);
    }
    ShutdownWatcher(const ShutdownWatcher&) = delete;
    ShutdownWatcher& operator=(const ShutdownWatcher&) = delete;
private:
    std::atomic<bool> done_{false};
    int wake_fd_ = -1;
    std::thread thread_;
};

} // namespace crossfeed
