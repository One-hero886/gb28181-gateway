# 01: RTP 接收、端口池与 16 位回绕重排

**What to build:** 搭建 C++17 零第三方依赖 CMake 工程与单线程 Linux `epoll + timerfd` 事件循环；实现每流独占偶数 UDP 端口池（`10000–20000`）、RFC 3550 零拷贝包解析（含 CSRC / Extension / Padding 与畸形包防御）、以及 64 槽位 16 位 `seq` 回绕乱序重排器（`40ms` 超时推进）。完成后可独立通过全部十六进制样本验收与本机 UDP 乱序收包测试。

**Blocked by:** None (can start immediately)

**Status:** done

- [x] CMake（C++17、`-Wall -Wextra -Wpedantic`、可选 `-DENABLE_ASAN=ON`）零外部依赖构建通过，CTest 可运行
- [x] 单线程 `EventLoop`（`epoll + timerfd`）支持 `AddFd/ModFd/DelFd`、`RunAfter/RunEvery/CancelTimer` 与 `Quit`，单测覆盖定时触发、取消定时器与 UDP 回环收发
- [x] `PortPool(10000, 20000)` 仅分配偶数端口、不重复分配、归还后可复用、耗尽返回 `std::nullopt`（样本 B4）
- [x] `ParseRtpPacket` 通过 30 字节含 `CSRC + Extension + Padding` 的固定十六进制样本（样本 B1），并对 `len=11`、`V!=2`、截断 `CC`/`X`、非法 `Padding` 返回 `false` 且 ASan 0 越界（样本 B2）
- [x] `RtpReorderBuffer` 通过跨 `65535 → 0` 回绕乱序与重复/过旧包过滤样本（`{65534,1,0,1,65535,2,65534}` → `{65534,65535,0,1,2}`）、`40ms` 丢包超时推进样本、以及 `diff >= 64` 窗口溢出推进样本（样本 B3）
- [x] 单 UDP fd 设置 `SO_RCVBUF = 4MB` 且可过滤指定 `SSRC`
