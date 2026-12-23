// SPDX-License-Identifier: GPL-2.0-or-later
// bbport-switch: the boost::asio timer subset the event queues use (equeue.cpp, bbgpu.cpp),
// without Asio's socket reactor, which libnx cannot back. One io_context runs every timer's
// waits in deadline order on the kernel service thread; run() returns when no wait is pending,
// as Asio's does, and KernelSignalRequest() starts it again. Destroying a timer or re-arming
// it with expires_at drops its pending waits without calling them.
#pragma once
#include <boost/system/error_code.hpp>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <utility>

namespace boost::asio {
class steady_timer;

class io_context {
public:
    using clock = std::chrono::steady_clock;

    void run() {
        std::unique_lock lock{mutex_};
        while (!waits_.empty()) {
            auto first = waits_.begin();
            if (first->first > clock::now()) {
                ready_.wait_until(lock, first->first);
                continue;
            }
            auto handler = std::move(first->second.handler);
            waits_.erase(first);
            lock.unlock();
            handler(boost::system::error_code{});
            lock.lock();
        }
    }
    void restart() {}

private:
    friend class steady_timer;
    struct Wait {
        const steady_timer* owner;
        std::function<void(const boost::system::error_code&)> handler;
    };
    void add(const steady_timer* owner, clock::time_point when,
             std::function<void(const boost::system::error_code&)> handler) {
        {
            std::scoped_lock lock{mutex_};
            waits_.emplace(when, Wait{owner, std::move(handler)});
        }
        ready_.notify_all();
    }
    void drop(const steady_timer* owner) {
        {
            std::scoped_lock lock{mutex_};
            for (auto it = waits_.begin(); it != waits_.end();)
                it = it->second.owner == owner ? waits_.erase(it) : std::next(it);
        }
        ready_.notify_all();
    }

    std::mutex mutex_;
    std::condition_variable ready_;
    std::multimap<clock::time_point, Wait> waits_;
};

class steady_timer {
public:
    using clock_type = io_context::clock;
    using time_point = clock_type::time_point;
    using duration = clock_type::duration;

    template <typename Rep, typename Period>
    steady_timer(io_context& context, std::chrono::duration<Rep, Period> after)
        : context_{context},
          expiry_{clock_type::now() + std::chrono::duration_cast<duration>(after)} {}
    ~steady_timer() { context_.drop(this); }
    steady_timer(const steady_timer&) = delete;
    steady_timer& operator=(const steady_timer&) = delete;

    time_point expiry() const { return expiry_; }
    std::size_t expires_at(time_point when) {
        context_.drop(this);
        expiry_ = when;
        return 0;
    }
    std::size_t cancel() {
        context_.drop(this);
        return 0;
    }
    template <typename Handler>
    void async_wait(Handler&& handler) {
        context_.add(this, expiry_, std::forward<Handler>(handler));
    }

private:
    io_context& context_;
    time_point expiry_;
};
} // namespace boost::asio
