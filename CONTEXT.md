# gb28181-gateway — 项目上下文与第一版（v1）范围边界

> 本文件是 `gb28181-gateway` **第一版（v1）** 的唯一事实来源（Source of Truth）。所有开发严格遵守 [AGENTS.md](./AGENTS.md)（`Ponytail lite`、C++17、零第三方依赖优先、十六进制样本与抓包验证、每条流状态隔离）。

---

## 1. 项目定位与 v1 核心目标

构建一个运行在 **Linux** 上的轻量级 **GB/T 28181 安防国标流媒体网关**：
- 完成国标设备 **SIP 注册鉴权、心跳保活、按需 `INVITE` 点播与空闲 `BYE` 停流**；
- 通过 **动态偶数 UDP 端口池** 接收 **RTP（MPEG-PS）** 媒体流，经 16 位回绕乱序重排与流式 PS 解封装提取 **H.264** 裸帧；
- 通过零拷贝共享 `MediaSource` 与 GOP 缓存，以 **HTTP-FLV（Chunked）** 实时分发给浏览器（`flv.js`）和 `ffplay`，做到端到端可抓包、零外部库依赖、单流故障完全隔离。

---

## 2. 第一版范围（In Scope vs Out of Scope）

| 维度 | **v1 明确要做（In Scope）** | **v1 明确不做（Out of Scope / 留 v2）** |
| :--- | :--- | :--- |
| **SIP 控制面** | SIP over UDP（5060）；`REGISTER`（401 Digest MD5，空密码免鉴权调试）；`MESSAGE(Keepalive)` 保活；`INVITE/200 OK/ACK/BYE`；SDP `public_ip` 公网配置；默认单设备单通道（以 20 位 `DeviceID` 标识流），非 Keepalive `MESSAGE` 回 `200 OK` | SIP over TCP；多级 `Catalog` 目录树解析与持久化；历史回放 `Playback` / 下载 `Download`；云台控制 PTZ |
| **媒体收流** | `RTP over UDP`；每流独占 1 个动态偶数端口（`10000–20000`）；单 fd `SO_RCVBUF=4MB` + SSRC 校验；64 槽位 16 位回绕重排（40ms 超时） | `RTP over TCP Passive/Active (RFC 4571)`；RTCP 统计/NACK/FEC |
| **解封装与编码** | MPEG-PS（`0xBA/0xBB/0xBC/0xBE/0xE0~EF`）+ 33 位 PTS/DTS + 连续 ES H.264 Access Unit 切帧；**仅纯视频 H.264** | H.265（HEVC）；音频 PES（G.711A / AAC）解析与转码 |
| **分发与输出** | 零拷贝 `MediaSource`（`shared_ptr<const MediaFrame>`）+ 最新 `SPS/PPS` 与最近 1 个 GOP 缓存；**仅 HTTP-FLV（Chunked）**，通过 `MediaSink` 预留扩展缝 | RTMP 服务端/推流客户端；RTSP Server；HLS / WebRTC |
| **录像与存储** | 无（纯内存设备与流状态管理） | FFmpeg 免转码 fMP4 录像；SQLite 索引与点播回放 |
| **并发与网络** | 单线程 Linux `epoll` + `timerfd` Reactor；每流独立 `StreamSession` 状态隔离 | 多线程 One-Loop-Per-Thread `EventLoopPool` 与 `eventfd` 跨线程调度 |
| **观测与配置** | 极简 `.toml/.ini` 自解析配置；`stderr` 结构化日志；`GET /api/streams` 只读状态 JSON（手拼）；极简 `web/index.html`（`flv.js`） | 管理写接口（手动开/停流）；鉴权登录；Prometheus/第三方日志库 |

---

## 3. v1 端到端数据流

```text
[国标摄像头 / 自研 GB28181 模拟推流器]
   ├── SIP/UDP :5060  (REGISTER / 401 MD5 / Keepalive / INVITE / ACK / BYE)
   └── RTP/UDP :10000-20000 (每流独占 1 个偶数端口，MPEG-PS 承载 H.264)
            │
            ▼
┌──────────────────────────────────────────────────────────────────────┐
│           单线程 Linux epoll + timerfd Reactor (C++17, 零依赖)         │
│                                                                      │
│  SipServer ──► DeviceManager (90s 心跳超时清理)                       │
│      │                                                               │
│      ▼ (按需 INVITE / 空闲 15s BYE)                                   │
│  StreamSession (每条流独立隔离：独占 UDP fd + RtpReorder + PsDemuxer)  │
│      │  10s 无 RTP 静默自动销毁该流，不影响其他流                       │
│      ▼                                                               │
│  MediaSource (只读帧引用计数共享 + 最新 SPS/PPS + 最近 1 GOP 缓存)     │
│      │  MediaSink 抽象接口（v2 可平滑接 RTMP / RTSP）                  │
│      ▼                                                               │
│  HttpServer :8080                                                    │
│   ├── GET /live/<device_id>.flv  (冷启动 Pending 5s→504; 4MB 断慢客)  │
│   ├── GET /api/streams           (只读设备/流/丢包/重排 JSON)          │
│   └── web/index.html             (flv.js 实时预览页)                  │
└──────────────────────────────────────────────────────────────────────┘
```

---

## 4. 核心运行时契约与默认阈值（均支持配置覆盖）

| 场景 | 契约行为 | 默认值 |
| :--- | :--- | :--- |
| **设备保活** | 收到 `Keepalive` 刷新租约；超时判离线并销毁该设备所有活跃 `StreamSession` | `90s` |
| **SIP 鉴权** | `REGISTER` 挑战 `401 (realm/nonce)` + Digest MD5；配置 `password=""` 时跳过鉴权 | 必填密码 |
| **RTP 端口池** | 偶数端口按需分配、`BYE`/异常立即归还（匹配云服务器已放行防火墙段） | `10000–20000` |
| **RTP 重排与缓冲** | 单 UDP fd `SO_RCVBUF=4MB`；64 槽位环形窗口（`SeqDiff` 处理 `65535→0` 回绕） | `64` 槽 / `40ms` |
| **冷启动点播** | 首个观众触发 `INVITE`，HTTP 连接挂起为 `Pending` 等 `SPS/PPS + IDR`；超时回 `504` 并回收半开流 | `5s` |
| **中途秒开** | 新观众直发 `FLV Header(0x01) → AVC SeqHeader → 最近 1 GOP 缓存` | `1 GOP` |
| **慢客户端背压** | 单 HTTP 连接待发缓冲超限直接主动断开该连接，绝不阻塞主 `epoll` 与其他观众 | `4MB` |
| **上游静默断流** | 活跃流连续无 RTP 包则关闭所有下游、尽力发 `BYE`、释放 UDP fd 与 `StreamSession` | `10s` |
| **无观众空闲回收** | 最后观众断开后启动空闲定时器；期间有新观众则取消复用，否则发 `BYE` 回收 | `15s` |

---

## 5. 领域对象与每流状态隔离边界

- **`DeviceSession`**：代表一台注册上来的国标设备（`device_id`、`peer_ip:port`、`last_keepalive_ms`、`auth_nonce`）。
- **`StreamSession`**：代表一路活跃媒体流的**唯一隔离单元**，独占 1 个 UDP 收流 `fd`、1 个 `RtpReorderBuffer`、1 个 `PsDemuxer`、1 个 `MediaSource`、以及对应的 SIP 对话标识（`call_id`/`from_tag`/`to_tag`/`ssrc`）和独立超时计时。销毁 `StreamSession` 必须一次性摘除 `epoll`、关闭 `fd`、归还端口、关闭其下所有 `MediaSink`，做到零状态泄漏。
- **`MediaSource` / `MediaSink`**：发布/订阅解耦边界。`MediaSource` 持有不可变 `std::shared_ptr<const MediaFrame>`、最新 `SPS/PPS` 与最近 1 个 GOP；`HttpFlvSession` 实现 `MediaSink`（单连接独立发送队列与 4MB 水位检查）。

---

## 6. 技术栈与验证契约

- **技术栈**：Linux、C++17（`g++ >= 8`）、CMake、POSIX `epoll` + `timerfd` + Socket，**零第三方库依赖**；开发全程开启 `-Wall -Wextra -Wpedantic` 与 `-fsanitize=address,undefined`（ASan/UBSan）。
- **协议测试基线（强制）**：
  1. 每个协议模块（SIP/Digest MD5、RTP/16 位回绕、MPEG-PS/PSM/33 位 PTS、H.264/AVCC、FLV/Chunked）必须配有**固定十六进制报文样本单元测试**；
  2. 配套自研零依赖 **GB28181 模拟推流器**（支持 SIP 注册/鉴权/心跳/`INVITE` 应答 + RTP-PS 推流 + 乱序/回绕/断流注入）；
  3. 端到端验收标准：**Wireshark 抓包（`sip || rtp || http`）逐字段核对 + `ffplay` / Chrome `flv.js` 零花屏播放 + ASan 退出零泄漏**。

---

## 7. 架构决策记录（ADRs）

- [0001-cpp17-zero-third-party-deps-v1.md](./docs/adr/0001-cpp17-zero-third-party-deps-v1.md) — 语言标准定为 C++17，v1 坚持零第三方依赖并砍掉录像
- [0002-single-thread-epoll-with-stream-isolation.md](./docs/adr/0002-single-thread-epoll-with-stream-isolation.md) — v1 采用单线程 `epoll + timerfd` Reactor 与 `StreamSession` 隔离
- [0003-per-stream-dynamic-udp-port-pool.md](./docs/adr/0003-per-stream-dynamic-udp-port-pool.md) — RTP 收流采用每流独占动态偶数 UDP 端口池（`10000–20000`）
- [0004-v1-http-flv-h264-only-and-on-demand-pull.md](./docs/adr/0004-v1-http-flv-h264-only-and-on-demand-pull.md) — v1 限定 HTTP-FLV 纯 H.264 输出、按需拉流与 4MB 慢客断连背压
