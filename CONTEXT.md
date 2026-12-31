# gb28181-gateway — 项目上下文与范围边界（v1 已交付 · v2 规划）

> 本文件是 `gb28181-gateway` 的唯一事实来源（Source of Truth）。所有开发严格遵守 [AGENTS.md](./AGENTS.md)（`Ponytail lite`、C++17、零第三方依赖优先、十六进制样本与抓包验证、每条流状态隔离），术语以 [GLOSSARY.md](./GLOSSARY.md) 为准。

---

## 1. 项目定位与演进路线

构建运行在 **Linux** 上的轻量级、零第三方依赖 **GB/T 28181 多协议流媒体网关**：
- **v1（已交付并完成公网实播与压测）**：完成 SIP/UDP 注册鉴权、心跳保活、单通道按需 `INVITE` / `BYE`、`RTP over UDP` 16 位回绕重排、流式 MPEG-PS/H.264（含 B 帧）解封装、`MediaSource` 1-GOP 缓存与 **HTTP-FLV (Chunked)** 实时分发；2 核 2 GiB Release 实测 32 路并发（149.12 Mbps）仅占 19.4% 单核 CPU、34.3 MiB RSS，冷启动 44.14 ms、中途秒开 1.70 ms（见 [BENCHMARK.md](./docs/BENCHMARK.md)）。
- **v2（当前迭代）**：在保持单线程 `epoll + timerfd` Reactor、C++17 零第三方依赖、纯视频 H.264 与每流 `StreamSession` 隔离不变的前提下，补齐三大生产级能力：
  1. **RTP over TCP Passive（RFC 4571）**：穿透严格防火墙/NAT，支持按配置或冷启动 query 选择传输方式；
  2. **Catalog 目录查询与多通道点播**：拆分 `Device` 与 `Channel` 领域模型，支持 NVR 多通道分片 XML 目录发现与通道级点播（自动向下兼容 v1 单通道设备）；
  3. **RTSP 输出（TCP Interleaved + UDP）**：直接复用 `MediaSink` 零拷贝接缝，实现同一路国标流同时向 HTTP-FLV（浏览器 `flv.js`）与 RTSP（`ffplay`/VLC）分发。

---

## 2. 版本范围边界（v1 / v2 / v3+）

| 维度 | **v1（已交付）** | **v2（本轮新增 In Scope）** | **v3+（Out of Scope）** |
| :--- | :--- | :--- | :--- |
| **SIP 控制面** | SIP/UDP `:5060`；`REGISTER` (401 Digest MD5 / 空密码免鉴权)；`Keepalive` 90s 保活；`INVITE/200/ACK/BYE/CANCEL`；`public_ip` SDP | 注册后自动发 `MESSAGE(Query Catalog)`（带有限重传 + 可选周期刷新）；多包分片 `<SN>`/`<SumNum>` XML 合并解析；`Device → Channel` 多通道点播与父设备离线联动回收（兼容 v1 单通道） | SIP over TCP；历史回放 `Playback` / 下载 `Download`；云台控制 PTZ |
| **媒体收流** | `RTP over UDP`；每流独占偶数端口（`10000–20000`）；`SO_RCVBUF=4MB` + SSRC 过滤 + 64 槽/40ms 重排 | `RTP over TCP Passive`（RFC 4571 两字节大端长度帧、`TCP/RTP/AVP` + `a=setup:passive`）；复用 `PortPool(10000–20000)`；单连接 `accept` 后即关 `listen_fd`；跳过重排直喂 `PsDemuxer` | `RTP over TCP Active`；RTCP 统计/NACK/FEC |
| **解封装与编码** | 流式 MPEG-PS（`0xBA/BB/BC/BE/E0~EF`）+ 33 位 PTS/DTS 展开 + 连续 ES H.264 AU 切帧（含 B 帧） | 透传原始 90kHz `pts_90k`/`dts_90k` 到 `MediaFrame`；仍坚持**纯视频 H.264** | H.265（HEVC）解封装与透传；G.711A/AAC 音频解析与转码 |
| **分发与输出** | 零拷贝 `MediaSource`（1-GOP 缓存 + 中途 SPS/PPS 更新）+ **HTTP-FLV (Chunked)** + 4MB 慢客断连 | **RTSP 服务端**（默认 `:8554`，可配 `554` 或 `0` 禁用）：`OPTIONS/DESCRIBE/SETUP/PLAY/TEARDOWN/GET_PARAMETER`；TCP Interleaved（4MB 背压）+ UDP 单播（60s 会话保活超时）；RFC 6184 零拷贝 Single NALU/FU-A | RTMP；HLS；WebRTC；RTSP `PAUSE`/鉴权/推流 `ANNOUNCE` |
| **并发与存储** | 单线程 Linux `epoll + timerfd` Reactor；纯内存无录像 | 保持单线程 Reactor、零第三方依赖、纯内存无录像不变 | 多线程 `EventLoopPool`；FFmpeg fMP4 录像；SQLite |
| **观测与验证** | `GET /api/streams`、`web/index.html`、`gb_simulator`、`scripts/e2e_verify.sh`、`scripts/bench.sh` | `/api/streams` 扩展 `devices[].channels[]` 与 `streams[].channel_id`；`web/index.html` 支持多通道点击播放；`gb_simulator` 升级支持 TCP Passive 与 `--channels <N>`；`scripts/e2e_v2_verify.sh` | 管理写接口（手动开/停流）；登录鉴权；Prometheus |

---

## 3. v2 端到端数据流

```text
[国标 IPC / NVR / gb_simulator (--channels N, UDP / TCP Passive)]
   ├── SIP/UDP :5060             (REGISTER / 401 MD5 / Keepalive / Catalog / INVITE / ACK / BYE / CANCEL)
   ├── RTP/UDP :10000-20000      (每流独占偶数端口，经 RtpReorderBuffer 重排)
   └── RTP/TCP :10000-20000      (RFC 4571 被动监听，单连接 accept 后关 listen_fd，直喂 PsDemuxer)
            │
            ▼
┌──────────────────────────────────────────────────────────────────────────────┐
│              单线程 Linux epoll + timerfd Reactor (C++17, 零依赖)             │
│                                                                              │
│  SipServer ──► DeviceManager (Device 90s 保活 + Catalog 多通道表)             │
│      │                                                                       │
│      ▼ (按 channel_id 按需 INVITE 路由至父 Device / 离线联动清理全部子通道)    │
│  StreamSession (按 channel_id 隔离：IRtpReceiver + PsDemuxer + MediaSource)   │
│      │  MediaFrame 携带 90kHz pts_90k/dts_90k + 不可变 AVCC 载荷              │
│      ▼  MediaSink 零拷贝多协议分发接缝                                        │
│  ┌────────────────────────────────────┬────────────────────────────────────┐ │
│  │ HttpServer :8080 (HTTP-FLV)        │ RtspServer :8554 (RTSP/RTP)        │ │
│  │  • GET /live/<channel_id>.flv      │  • rtsp://host:8554/live/<ch_id>   │ │
│  │  • GET /api/streams (含通道表)     │  • TCP Interleaved ($ + 4MB 背压)  │ │
│  │  • web/index.html (多通道预览)     │  • UDP 单播 (60s 保活防僵尸流)      │ │
│  └────────────────────────────────────┴────────────────────────────────────┘ │
└──────────────────────────────────────────────────────────────────────────────┘
```

---

## 4. 核心运行时契约与默认阈值（均支持 `gateway.toml` 覆盖）

| 场景 | 契约行为 | 默认值 |
| :--- | :--- | :--- |
| **设备保活** | 收到 `Keepalive` 刷新租约；超时判离线并销毁该父设备下**全部活跃通道流** | `90s` |
| **Catalog 查询** | `REGISTER 200 OK` 后自动查询（重传 2 次/间隔 2s）；按 `(device_id, SN)` 合并分片 XML；单设备上限 | `256` 通道 / `catalog_refresh_ms=0` |
| **SIP 鉴权** | `REGISTER` 挑战 `401 (realm/nonce)` + Digest MD5；配置 `password=""` 时跳过鉴权 | 必填密码 |
| **媒体收流与端口池** | `rtp_transport = "udp" \| "tcp_passive"`（支持 `?transport=tcp\|udp` 冷启动覆盖）；UDP/TCP 共享偶数端口池 | `10000–20000`（UDP + TCP） |
| **UDP 重排 / TCP 拆帧** | UDP：`SO_RCVBUF=4MB` + 64 槽 / 40ms 重排；TCP Passive：RFC 4571 拆帧直喂 `PsDemuxer`，非法帧长 `<12` 或 `FIN/RST` 立即销毁单流 | `64` 槽 / `40ms` / `256` 帧/tick |
| **冷启动点播** | HTTP `GET` 或 RTSP `DESCRIBE` 触发按需 `INVITE` 并挂起 `Pending` 等 `SPS/PPS+IDR`；超时回 `504` 并回收端口 | `5s` |
| **中途秒开** | 新观众直发最新 `SPS/PPS` + 最近 `1 GOP` 缓存（上限 `2MB` / `600` 帧） | `1 GOP` |
| **慢客户端背压** | HTTP-FLV 与 RTSP TCP Interleaved 单连接待发缓冲超限均立即主动断开该连接 | `4MB` |
| **RTSP 服务端** | 监听端口（可配 `554` 或 `0` 禁用）；UDP 会话无保活则超时回收防僵尸流 | `rtsp_port=8554` / UDP `60s` |
| **上游静默 / 空闲回收** | 活跃流连续无 RTP 销毁流并发 `BYE`；最后观众（跨 HTTP-FLV 与 RTSP 统一计数）断开后空闲回收发 `BYE` | `10s` / `15s` |

> **云服务器部署提醒**：启用 v2 的 TCP Passive 与 RTSP 后，阿里云安全组/防火墙除原有 `UDP 5060`、`TCP 8080`、`UDP 10000–20000` 外，**必须补充放行 `TCP 10000–20000` 与 `TCP 8554`（或自定义的 `rtsp_port`）**。

---

## 5. 技术栈与验证契约

- **技术栈**：Linux、C++17（`g++ >= 8`）、CMake、POSIX `epoll` + `timerfd` + `signalfd` + Socket，**零第三方库依赖**；开发全程开启 `-Wall -Wextra -Wpedantic` 与 `-fsanitize=address,undefined`（ASan/UBSan）。
- **协议测试基线（强制）**：
  1. 每个新增协议模块（RFC 4571 帧、TCP Passive SDP、Catalog 分片 XML、RTSP 解析/SDP `sprop-parameter-sets`/RFC 6184 Single NALU & FU-A & Interleaved `$` 帧）必须配有**固定十六进制/文本样本单元测试**；
  2. 升级零依赖 `gb_simulator` 支持 TCP Passive 推流与 `--channels <N>` 多通道分片 Catalog 应答及多通道并发推流；
  3. 端到端验收标准：**同一通道经 TCP Passive 推含 B 帧 `test.ps`，并发拉取 HTTP-FLV + RTSP(TCP) + RTSP(UDP) 经 `ffmpeg -v error` 全部 0 错码 + `tshark`（`sip || rtp || rtsp || http`）逐字段核对 + ASan/UBSan `SIGINT` 零泄漏**。

---

## 6. 架构决策记录（ADRs）

- [0001-cpp17-zero-third-party-deps-v1.md](./docs/adr/0001-cpp17-zero-third-party-deps-v1.md) — 语言标准定为 C++17，坚持零第三方依赖并延后录像
- [0002-single-thread-epoll-with-stream-isolation.md](./docs/adr/0002-single-thread-epoll-with-stream-isolation.md) — 采用单线程 `epoll + timerfd` Reactor 与每流 `StreamSession` 隔离
- [0003-per-stream-dynamic-udp-port-pool.md](./docs/adr/0003-per-stream-dynamic-udp-port-pool.md) — 每流独占动态偶数媒体端口池（`10000–20000`）
- [0004-v1-http-flv-h264-only-and-on-demand-pull.md](./docs/adr/0004-v1-http-flv-h264-only-and-on-demand-pull.md) — 坚持 H.264 纯视频、按需拉流与 4MB 慢客断连背压
- [0005-rtp-tcp-passive-rfc4571-shared-port-pool.md](./docs/adr/0005-rtp-tcp-passive-rfc4571-shared-port-pool.md) — v2 引入 RTP over TCP Passive（RFC 4571），复用端口池、单连接硬隔离并跳过重排直喂 PS 解封装
- [0006-device-channel-split-with-v1-fallback.md](./docs/adr/0006-device-channel-split-with-v1-fallback.md) — v2 拆分 `Device` 与 `Channel` 领域模型，自动 Catalog 查询并向下兼容 v1 单通道设备
- [0007-rtsp-output-over-shared-media-sink.md](./docs/adr/0007-rtsp-output-over-shared-media-sink.md) — v2 基于共享 `MediaSink` 新增 RTSP 输出（默认 `:8554`，TCP Interleaved + UDP），H.265/G.711 留至 v3
