#include "reactor/event_loop.h"

#include <sys/epoll.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <utility>
#include <vector>

namespace gb28181 {

EventLoop::EventLoop() {
    epoll_fd_ = epoll_create1(EPOLL_CLOEXEC);
    timer_fd_ = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    if (epoll_fd_ >= 0 && timer_fd_ >= 0) {
        AddFd(timer_fd_, EPOLLIN, [this](uint32_t) { OnTimerReadable(); });
    }
}

EventLoop::~EventLoop() {
    if (timer_fd_ >= 0) {
        DelFd(timer_fd_);
        close(timer_fd_);
        timer_fd_ = -1;
    }
    if (epoll_fd_ >= 0) {
        close(epoll_fd_);
        epoll_fd_ = -1;
    }
}

uint64_t EventLoop::NowMs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

bool EventLoop::AddFd(int fd, uint32_t events, IoCallback cb) {
    if (epoll_fd_ < 0 || fd < 0 || fd_to_token_.count(fd) != 0) return false;
    // Monotonic token in epoll_event.data.u64 prevents same-batch fd reuse mis-delivery
    const uint64_t token = next_fd_token_++;
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = token;
    if (epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, fd, &ev) != 0) {
        return false;
    }
    fd_to_token_[fd] = token;
    fd_entries_[token] = FdEntry{fd, std::move(cb)};
    return true;
}

bool EventLoop::ModFd(int fd, uint32_t events) {
    if (epoll_fd_ < 0 || fd < 0) return false;
    auto it = fd_to_token_.find(fd);
    if (it == fd_to_token_.end()) return false;
    epoll_event ev{};
    ev.events = events;
    ev.data.u64 = it->second;
    return epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, fd, &ev) == 0;
}

void EventLoop::DelFd(int fd) {
    if (epoll_fd_ < 0 || fd < 0) return;
    auto it = fd_to_token_.find(fd);
    if (it != fd_to_token_.end()) {
        fd_entries_.erase(it->second);
        fd_to_token_.erase(it);
    }
    epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
}

TimerId EventLoop::AddTimer(uint64_t delay_ms, uint64_t interval_ms, std::function<void()> cb) {
    const TimerId id = next_timer_id_++;
    const uint64_t deadline = NowMs() + delay_ms;
    auto sched_it = schedule_.emplace(deadline, id);
    timers_[id] = TimerEntry{deadline, interval_ms, sched_it, true, std::move(cb)};
    RearmTimerFd();
    return id;
}

TimerId EventLoop::RunAfter(uint64_t delay_ms, std::function<void()> cb) {
    return AddTimer(delay_ms, 0, std::move(cb));
}

TimerId EventLoop::RunEvery(uint64_t interval_ms, std::function<void()> cb) {
    const uint64_t safe_interval = interval_ms > 0 ? interval_ms : 1;
    return AddTimer(safe_interval, safe_interval, std::move(cb));
}

void EventLoop::CancelTimer(TimerId id) {
    auto it = timers_.find(id);
    if (it == timers_.end()) return;
    if (it->second.in_schedule) {
        schedule_.erase(it->second.sched_it);
    }
    timers_.erase(it);
    RearmTimerFd();
}

void EventLoop::RearmTimerFd() {
    if (timer_fd_ < 0) return;

    if (schedule_.empty()) {
        if (timer_armed_) {
            itimerspec its{};
            timerfd_settime(timer_fd_, 0, &its, nullptr);
            timer_armed_ = false;
            armed_deadline_ms_ = 0;
        }
        return;
    }

    const uint64_t next_deadline = schedule_.begin()->first;
    if (timer_armed_ && armed_deadline_ms_ == next_deadline) {
        return;
    }

    const uint64_t now = NowMs();
    itimerspec its{};
    if (next_deadline <= now) {
        its.it_value.tv_nsec = 1;
    } else {
        const uint64_t diff_ms = next_deadline - now;
        its.it_value.tv_sec = static_cast<time_t>(diff_ms / 1000);
        its.it_value.tv_nsec = static_cast<long>((diff_ms % 1000) * 1000000ULL);
    }
    timerfd_settime(timer_fd_, 0, &its, nullptr);
    timer_armed_ = true;
    armed_deadline_ms_ = next_deadline;
}

void EventLoop::OnTimerReadable() {
    uint64_t expirations = 0;
    while (read(timer_fd_, &expirations, sizeof(expirations)) > 0) {}
    timer_armed_ = false;

    const uint64_t now = NowMs();
    std::vector<TimerId> due;
    while (!schedule_.empty() && schedule_.begin()->first <= now) {
        const TimerId id = schedule_.begin()->second;
        schedule_.erase(schedule_.begin());
        auto it = timers_.find(id);
        if (it != timers_.end()) {
            it->second.in_schedule = false;
            due.push_back(id);
        }
    }

    for (size_t idx = 0; idx < due.size(); ++idx) {
        const TimerId id = due[idx];
        auto it = timers_.find(id);
        if (it == timers_.end()) continue;
        if (!running_) {
            // Re-queue remaining due timers so Quit() inside an earlier callback never drops repeating/one-shot timers.
            it->second.sched_it = schedule_.emplace(it->second.deadline_ms, id);
            it->second.in_schedule = true;
            continue;
        }
        auto cb = it->second.cb;
        const uint64_t interval = it->second.interval_ms;

        if (interval > 0) {
            const uint64_t next_deadline = now + interval;
            it->second.deadline_ms = next_deadline;
            it->second.sched_it = schedule_.emplace(next_deadline, id);
            it->second.in_schedule = true;
        } else {
            timers_.erase(it);
        }

        if (cb) cb();
    }

    RearmTimerFd();
}

void EventLoop::Run() {
    if (epoll_fd_ < 0) return;
    running_ = true;
    constexpr int kMaxEvents = 64;
    epoll_event events[kMaxEvents];

    while (running_) {
        const int n = epoll_wait(epoll_fd_, events, kMaxEvents, -1);
        if (n < 0) {
            if (errno == EINTR) continue;
            break;
        }
        for (int i = 0; i < n && running_; ++i) {
            const uint64_t token = events[i].data.u64;
            auto it = fd_entries_.find(token);
            if (it == fd_entries_.end()) continue;
            auto cb = it->second.cb;
            if (cb) cb(events[i].events);
        }
    }
}

void EventLoop::Quit() {
    running_ = false;
}

} // namespace gb28181
