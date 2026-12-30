#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>

namespace gb28181 {

using TimerId = uint64_t;
using IoCallback = std::function<void(uint32_t events)>;

class EventLoop {
public:
    EventLoop();
    ~EventLoop();

    EventLoop(const EventLoop&) = delete;
    EventLoop& operator=(const EventLoop&) = delete;

    bool AddFd(int fd, uint32_t events, IoCallback cb);
    bool ModFd(int fd, uint32_t events);
    void DelFd(int fd);

    TimerId RunAfter(uint64_t delay_ms, std::function<void()> cb);
    TimerId RunEvery(uint64_t interval_ms, std::function<void()> cb);
    void CancelTimer(TimerId id);

    void Run();
    void Quit();

    static uint64_t NowMs();

private:
    using ScheduleMap = std::multimap<uint64_t, TimerId>;

    struct FdEntry {
        int fd{-1};
        IoCallback cb;
    };

    struct TimerEntry {
        uint64_t deadline_ms{0};
        uint64_t interval_ms{0};
        ScheduleMap::iterator sched_it;
        bool in_schedule{false};
        std::function<void()> cb;
    };

    TimerId AddTimer(uint64_t delay_ms, uint64_t interval_ms, std::function<void()> cb);
    void OnTimerReadable();
    void RearmTimerFd();

    int epoll_fd_{-1};
    int timer_fd_{-1};
    bool running_{false};
    bool timer_armed_{false};
    uint64_t armed_deadline_ms_{0};
    uint64_t next_fd_token_{1};
    TimerId next_timer_id_{1};
    std::unordered_map<int, uint64_t> fd_to_token_;
    std::unordered_map<uint64_t, FdEntry> fd_entries_;
    std::unordered_map<TimerId, TimerEntry> timers_;
    ScheduleMap schedule_;
};

} // namespace gb28181
