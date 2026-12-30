# Use C++17 with zero third-party dependencies in v1 (defer recording)

We adopt **C++17** with **zero third-party libraries** for v1—hand-writing the minimal SIP/MD5/XML/TOML/JSON/logging/test helpers and deferring fMP4 recording (FFmpeg + SQLite) to v2—so the gateway compiles cleanly on any Linux host with GCC and keeps every protocol byte transparent and verifiable.

## Considered Options

- **C++14 + zero deps** (initial `AGENTS.md`): misses `std::string_view` and `std::optional`, which eliminate heap allocations across SIP/HTTP/SDP parsing; since target deployment is Linux GCC with native C++17 support, upgrading to C++17 has zero friction.
- **Full `方案A.md` stack** (`eXosip2`, `pugixml`, `spdlog`, `toml++`, `nlohmann/json`, `FFmpeg`, `SQLite3`, `GTest`): pulls heavy build/link complexity into v1 and hides protocol internals behind wrappers before the core streaming loop is proven.

## Consequences

- `AGENTS.md` is updated from `C++14` to `C++17`.
- MP4 recording and VOD playback are out of scope for v1; introducing `libavformat` / `SQLite3` becomes an isolated v2 decision.
- Protocol parsers use `std::string_view` and native `assert`-based hex-fixture tests rather than external frameworks.
