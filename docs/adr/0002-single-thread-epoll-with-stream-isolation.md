# Use single-threaded epoll + timerfd Reactor with per-stream isolation in v1

We run SIP (UDP 5060), all per-stream RTP UDP sockets, HTTP-FLV connections, and timers inside a single Linux `epoll + timerfd` event loop, isolating every active stream inside its own `StreamSession` object instead of introducing a multi-threaded `EventLoopPool` in v1. This removes mutexes, `eventfd` cross-thread dispatch, and lifetime races while keeping single-core throughput sufficient for dozens of live streams and full Wireshark verification.

## Considered Options

- **Multi-threaded One-Loop-Per-Thread (`EventLoopPool` + `eventfd`)**: higher ceiling for hundreds of concurrent streams, but adds cross-thread shutdown races and synchronization complexity before the protocol state machines are battle-tested.

## Consequences

- Because one blocked write or stalled stream would affect the shared loop, every socket must be strictly non-blocking (`SOCK_NONBLOCK`), slow HTTP-FLV clients exceeding `4MB` queued send buffer are disconnected immediately, and upstream streams silent for `10s` are torn down cleanly.
- Keeping all per-stream state encapsulated inside `StreamSession` preserves a clean migration path to multi-threaded loops in v2 if load testing requires it.
