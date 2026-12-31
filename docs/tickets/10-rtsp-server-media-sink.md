# 10: RTSP 服务端接入 `MediaSink`（TCP Interleaved + UDP 输出）

**What to build:** 在单线程 `EventLoop` 上实现非阻塞 `RtspServer`（默认 `rtsp_port = 8554`，可配 `554` 或 `0` 禁用）与 `RtspSession`（实现 `MediaSink` 接缝，与 `HttpFlvSession` 零拷贝共享 `MediaSource` 与 1-GOP 缓存）；支持 `OPTIONS/DESCRIBE/SETUP/PLAY/TEARDOWN/GET_PARAMETER`，冷启动 `DESCRIBE` 挂起 `Pending` 等待首帧就绪返回 SDP（5s→`504`，离线→`404`）；支持 TCP Interleaved（复刻 4MB 慢客断连背压与每 tick 写预算）与 UDP 单播（60s 会话保活超时防僵尸流）；接入 `GatewayApp` 与 `gateway.toml` 并完成同流双协议并发回环测试。

**Blocked by:** 08: Catalog 目录查询、多通道领域模型与通道级点播, 09: RTSP 协议栈与 RFC 6184 H.264 零拷贝封包

**Status:** ready-for-agent

- [ ] `RtspServer` 按 `rtsp_port`（默认 `8554`，`0` 禁用）启停，端口冲突 fail-fast，`GatewayApp` 停机顺序零泄漏
- [ ] 冷启动 `DESCRIBE` 触发按需 `INVITE` 并挂起 `Pending`：首帧就绪返回含真实 `sprop-parameter-sets` 的 `200 OK`；超 `5s` 返回 `504` 并回收端口；离线通道返回 `404`；`DESCRIBE` 后放弃连接的客户端超时自动退订不漏流
- [ ] TCP Interleaved 客户端在缓冲超 `4MB` 时仅断开该慢客，同流正常 HTTP-FLV 与 RTSP 观众零丢帧
- [ ] UDP 单播客户端按 `client_port` 收流，超过 `rtsp_udp_session_timeout_ms`（测试缩短）无 `GET_PARAMETER`/保活时自动清理会话并允许流进入空闲回收
- [ ] 同一通道并发接入 HTTP-FLV + RTSP(TCP) + RTSP(UDP) 仅触发 1 次国标 `INVITE`；全部观众退订后才进入 `idle_timeout_ms` 并发送 `BYE` 归还端口
- [ ] 全量 CTest 在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
