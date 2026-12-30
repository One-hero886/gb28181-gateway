# 04: 按需 INVITE 点播、StreamSession 状态隔离与 MediaSource 分发

**What to build:** 补齐 SIP `INVITE`（携带配置 `public_ip`、偶数 UDP 端口与 10 位十进制 `y=` SSRC）→ `200 OK` → 立即回复 `ACK` → `BYE` 对话流程；实现单流唯一隔离单元 `StreamSession`（独占 UDP fd、重排器、PS 解封装器、定时器与 SIP 对话）及五态生命周期（`Init → Inviting → Streaming ↔ IdleWait → Closing`）；实现零拷贝 `MediaSource`（不可变 `shared_ptr<const MediaFrame>`、最新 `SPS/PPS` 与最近 1 个 GOP 缓存）和 `MediaSink` 扩展缝。

**Blocked by:** 01: RTP 接收、端口池与 16 位回绕重排, 02: MPEG-PS 解封装与 H.264 AU/AVCC 输出, 03: SIP UDP 5060 设备注册、Digest MD5 鉴权与心跳保活

**Status:** ready-for-agent

**State machine (from SPEC-v1):**
```text
Init ──(首观众订阅: 分端口+INVITE+5s定时器)──► Inviting ──(200 OK→ACK→首帧SPS/PPS+IDR)──► Streaming
  │                                              │                                          │   ▲
  └────────────(5s超时/拒接/设备离线)─────────────┴──────────(10s无RTP/设备离线)────────────► Closing
                                                 Streaming ──(末观众断开)──► IdleWait ──(15s到期发BYE)──► Closing
                                                                            (15s内新观众接入则返回 Streaming)
```

- [ ] `INVITE` SDP 包含 `c=IN IP4 <public_ip>`、`m=video <even_port> RTP/AVP 96`、`a=rtpmap:96 PS/90000` 及 10 位十进制 `y=`，解析为 `uint32_t` 与 RTP 头 SSRC 严格一致（样本 A3）；收到 `200 OK` 立刻回带 `To tag` 的 `ACK`
- [ ] 冷启动首位 `FakeSink` 订阅触发 `INVITE`，首帧 `SPS/PPS + IDR` 到达后收到 `OnStreamReady` 与帧数据；离线设备立即回调 `404`；`5s`（可配置缩短）超时回调 `504` 并归还 UDP 端口
- [ ] 中途加入的第 2 个 `FakeSink` 立即收到最新 `SPS/PPS` 与最近 1 个 GOP 缓存
- [ ] 活跃流连续 `10s` 无 RTP 包时仅销毁该 `StreamSession`、关闭其所有 Sink、发 `BYE` 并归还端口，另一路并行流零受影响
- [ ] 最后一个 Sink 断开后进入 `IdleWait`：`15s` 内有新 Sink 接入取消定时器复用流；到期仍无观众发 `BYE` 并使 `PortPool` 空闲数 100% 恢复；设备心跳超时离线时联动销毁其活跃流
