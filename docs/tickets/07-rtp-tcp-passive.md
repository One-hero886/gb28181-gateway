# 07: RTP over TCP Passive（RFC 4571）收流与按需接入

**What to build:** 在 `StreamSession` 中抽出薄收流接缝 `IRtpReceiver`，新增 `RtpTcpPassiveReceiver` 复用 `PortPool(10000–20000)` 被动监听偶数端口、仅 `accept` 首个设备连接后即关 `listen_fd`、按 RFC 4571 两字节大端长度增量拆帧（支持粘包与任意半包，非法帧长 `< 12` 或 `FIN/RST` 隔离销毁单流）并跳过重排直喂 `PsDemuxer`；扩展国标 `INVITE` SDP 支持 `TCP/RTP/AVP` + `a=setup:passive` + `a=connection:new`；配置新增 `rtp_transport = "udp" | "tcp_passive"` 且支持冷启动 HTTP `?transport=tcp|udp` 按流覆盖。

**Blocked by:** None (can start immediately; builds on v1 tickets 01–06)

**Status:** ready-for-agent

- [ ] 固定样本单测覆盖 RFC 4571 2B 长度头拆跨半包、多帧粘包、合法 RFC 3550 载荷还原及非法帧长（`0`、`11`）立即报错不越界
- [ ] `BuildGbInviteSdp` / `ParseGbSdp` 正确生成并反解 `m=video <port> TCP/RTP/AVP 96`、`a=setup:passive`、`a=connection:new` 与 `y=` SSRC
- [ ] `RtpTcpPassiveReceiver` 复用 `PortPool` 偶数端口，接通第 1 个连接后立即关闭 `listen_fd` 拒绝后续连接，执行 SSRC 过滤（含 200 OK `y=` 覆盖）与每 tick `256` 帧读预算
- [ ] TCP 遇到非法帧长、畸形 RTP、对端 `FIN/RST`、5s 未连入/未出帧或 10s 静默时，仅销毁该 `StreamSession` 并原子归还端口，不影响同网关其他活跃流
- [ ] 配置项 `rtp_transport` 默认 `"udp"` 100% 兼容 v1；冷启动支持 `?transport=tcp|udp` 覆盖且 `/api/streams` 输出流传输模式
- [ ] 全量 CTest（含 v1 全部 17 套件及新增 TCP Passive 套件）在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
