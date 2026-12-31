# gb28181-gateway — 项目上下文与范围边界（v1/v2 已交付 · v3 规划）

> 本文件是 `gb28181-gateway` 的唯一事实来源（Source of Truth）。所有开发严格遵守 [AGENTS.md](./AGENTS.md)（`Ponytail lite`、C++17、零第三方依赖优先、十六进制样本与抓包验证、每条流状态隔离），术语以 [GLOSSARY.md](./GLOSSARY.md) 为准。

---

## 1. 项目定位与演进路线

构建运行在 **Linux** 上的轻量级、零第三方依赖 **GB/T 28181 多协议流媒体网关**：
- **v1（已交付并完成公网实播与压测）**：完成 SIP/UDP 注册鉴权、心跳保活、单通道按需 `INVITE` / `BYE`、`RTP over UDP` 16 位回绕重排、流式 MPEG-PS/H.264（含 B 帧）解封装、`MediaSource` 1-GOP 缓存与 **HTTP-FLV (Chunked)** 实时分发；2 核 2 GiB Release 实测 32 路并发（149.12 Mbps）仅占 19.4% 单核 CPU、34.3 MiB RSS，冷启动 44.14 ms、中途秒开 1.70 ms（见 [BENCHMARK.md](./docs/BENCHMARK.md)）。
- **v2（已交付并上线公网演示）**：在保持单线程 `epoll + timerfd` Reactor、C++17 零第三方依赖与每流 `StreamSession` 隔离的前提下，完成 **RTP over TCP Passive（RFC 4571）**、**Catalog 多通道目录查询与通道级点播**、**RTSP（TCP Interleaved + UDP）输出**；28 套 CTest 与 `normal`/`coalesce`/`split` 三模式 E2E 全绿。
- **v3（当前迭代）**：补齐真实国标摄像头的**双视频编码与音频能力**，仍坚持 C++17 零第三方依赖、单线程 Reactor 与每流隔离：
  1. **PSM 编码识别与 H.265（HEVC）解封装**：以 MPEG-PS PSM（`0xBC`）为唯一事实来源识别 H.264（`0x1B`）/ H.265（`0x24`）/ G.711A（`0x90`）/ G.711U（`0x91`）（无 PSM 时视频回退 H.264 兼容 v1）；新增 H.265 VPS/SPS/PPS 提取、IRAP（`16..21`）关键帧判定与 `first_slice_segment_in_pic_flag` AU 切帧；
  2. **H.265 RTSP 输出（RFC 7798）与 HTTP-FLV 明确拒绝（`415`）**：新增 `H265RtpPacketizer`（Single NALU + 3 字节头 FU `Type=49` + IRAP 前内联 VPS/SPS/PPS）及 `sprop-vps/sps/pps` SDP；HTTP-FLV 对 H.265 返回 `415 Unsupported Media Type` 并提示 RTSP 地址（不做 Enhanced FLV），播放页标注 `H.265`；
  3. **G.711A/U 音频、RTSP 双 Track（+ RTCP SR）与 HTTP-FLV `?audio=1`**：解析音频 PES（`0xC0..0xDF`）并统一按 20ms/160B 切帧；RTSP 在检测到音频时输出双轨（`trackID=0` 视频 + `trackID=1` PCMA PT=8 / PCMU PT=0）并发送同源 90kHz 锚定的 **28 字节 RTCP SR** 实现音画同步；HTTP-FLV 默认保持纯视频保护浏览器 `flv.js`，传入 `?audio=1` 时透传 FLV `SoundFormat=7/8` 音频 Tag。

---

## 2. 版本范围边界（v1 / v2 / v3 / v4+）

| 维度 | **v1（已交付）** | **v2（已交付）** | **v3（本轮新增 In Scope）** | **v4+（Out of Scope）** |
| :--- | :--- | :--- | :--- | :--- |
| **SIP 控制面** | SIP/UDP `:5060`；`REGISTER` (401 MD5)；`Keepalive` 90s；`INVITE/ACK/BYE/CANCEL` | 自动 `Catalog` 查询 + 分片 XML 合并；`Device → Channel` 多通道点播与离线联动回收 | 保持不变（编码识别在 PS 媒体面完成） | SIP over TCP；历史回放 `Playback` / 下载；PTZ |
| **媒体收流** | `RTP over UDP`（`10000–20000`）；64 槽/40ms 重排 | `RTP over TCP Passive`（RFC 4571）；单连接硬隔离；跳过重排直喂 `PsDemuxer` | 保持不变（支持承载 H.264/H.265 + G.711 PS） | `RTP over TCP Active`；NACK/FEC |
| **解封装与编码** | MPEG-PS + 33 位 PTS/DTS + H.264（含 B 帧）AU 切帧 | 透传 90kHz `pts_90k`/`dts_90k` 到 `MediaFrame` | **PSM 唯一事实来源**（`0x1B`/`0x24`/`0x90`/`0x91`，无 PSM 视频回退 H.264、音频忽略）；**H.265 解包**（VPS/SPS/PPS + IRAP `16..21` + 单比特首 slice 切帧）；**G.711A/U** 20ms/160B 音频 PES 切帧 | AAC 解封装与转码；AV1；多音轨 |
| **分发与输出** | `MediaSource`（1-GOP 缓存）+ **HTTP-FLV (Chunked)** + 4MB 慢客断连 | **RTSP 服务端**（`:8554`，TCP Interleaved + UDP，RFC 6184 H.264） | **RTSP**：RFC 7798 H.265（FU `Type=49`、`sprop-vps/sps/pps`）+ 双 Track（`trackID=0/1`，PCMA PT=8 / PCMU PT=0，无音频保持单轨）+ **28B RTCP SR** 音画同步；**HTTP-FLV**：H.265 回 **`415`**（不做 Enhanced FLV），H.264 默认纯视频、`?audio=1` 写 FLV `SoundFormat=7/8` | Enhanced FLV (`hvc1`)；RTMP；HLS；WebRTC；RTSP `PAUSE`/鉴权/`ANNOUNCE` |
| **并发与存储** | 单线程 `epoll + timerfd` Reactor；纯内存无录像 | 保持单线程零依赖不变 | 保持单线程零依赖不变 | 多线程 `EventLoopPool`；录像；SQLite |
| **观测与验证** | `/api/streams`、`web/index.html`、`gb_simulator`、`e2e_verify.sh`、`bench.sh` | `/api/streams` 通道表、`web/index.html` 多通道、`e2e_v2_verify.sh` | `/api/streams` 增 `video_codec`/`audio_codec`；`web/index.html` 标注 `H.265` 并提示 RTSP；`generate_test_ps_v3.sh`（ffmpeg+Python 封装国标 PS）；`gb_simulator` 补音频 PES 循环时间戳偏移；`e2e_v3_verify.sh` | 管理写接口；登录鉴权；Prometheus |

---

## 3. v3 端到端数据流

```text
[国标 IPC / NVR / gb_simulator (H.264/H.265 + G.711A/U, UDP / TCP Passive)]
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
│      │  PSM 识别编码：H.264(0x1B)/H.265(0x24) + PCMA(0x90)/PCMU(0x91)        │
│      │  VideoConfig(codec,vps,sps,pps) + MediaFrame(90kHz) + AudioFrame(20ms)│
│      ▼  MediaSink 零拷贝多协议分发接缝 (OnVideoConfig/OnVideoFrame/OnAudioFrame)
│  ┌────────────────────────────────────┬────────────────────────────────────┐ │
│  │ HttpServer :8080 (HTTP-FLV)        │ RtspServer :8554 (RTSP/RTP + RTCP) │ │
│  │  • H.264: 默认纯视频(?audio=1 G711)│  • trackID=0: H.264(6184)/H.265(7798)│
│  │  • H.265: 立即回 415 + RTSP 提示    │  • trackID=1: PCMA(PT=8)/PCMU(PT=0)│ │
│  │  • /api/streams 含 codec 字段       │  • 同源 90kHz 锚定 + 28B RTCP SR   │ │
│  │  • web/index.html 显示 H.265 标签   │  • TCP Interleaved(4MB) / UDP(60s) │ │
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
| **RTSP 服务端** | 监听端口（可配 `554` 或 `0` 禁用）；UDP 会话无保活则超时回收防僵尸流；双轨时发 28B RTCP SR（首包 + 每 5s） | `rtsp_port=8554` / UDP `60s` / SR `5s` |
| **编码与音频策略** | PSM（`0xBC`）为唯一编码来源（无 PSM 视频回退 H.264、音频忽略）；HTTP-FLV 对 H.265 回 `415`、对 H.264 默认纯视频（`?audio=1` 写 G.711 Tag）；G.711 统一 20ms/160B 切帧 | `H.264/H.265` + `PCMA/PCMU`（8kHz mono） |
| **上游静默 / 空闲回收** | 活跃流连续无 RTP 销毁流并发 `BYE`；最后观众（跨 HTTP-FLV 与 RTSP 统一计数）断开后空闲回收发 `BYE` | `10s` / `15s` |

> **云服务器部署与构建提醒**：
> 1. 阿里云安全组需放行 `UDP 5060`、`TCP 8080`、`UDP/TCP 10000–20000` 与 `TCP 8554`（或自定义的 `rtsp_port`）。
> 2. 2 核 2 GiB 无 Swap 机器上远端 CMake 构建**严禁使用无上限 `-j`**，必须显式指定 **`-j1` 或 `-j2`**。

---

## 5. 技术栈与验证契约

- **技术栈**：Linux、C++17（`g++ >= 8`）、CMake、POSIX `epoll` + `timerfd` + `signalfd` + Socket，**零第三方库依赖**；开发全程开启 `-Wall -Wextra -Wpedantic` 与 `-fsanitize=address,undefined`（ASan/UBSan）。
- **协议测试基线（强制）**：
  1. 每个新增协议模块（PSM 识别、H.265 VPS/SPS/PPS/IRAP/单比特首 slice 切帧、G.711 20ms/160B 切帧、RFC 7798 Single NALU/FU `Type=49`、H.265+G.711 双轨 RTSP SDP、28B RTCP SR、FLV `415` 与 `?audio=1` G.711 Tag）必须配有**固定十六进制/文本样本单元测试**；
  2. `scripts/generate_test_ps_v3.sh`（`ffmpeg` + Python 封装标准国标 PS）生成确定性 H.265+G.711A 与 H.264+G.711A 样本，`gb_simulator` 保持纯 PS 透传并修复音频 PES 循环时间戳偏移；
  3. 端到端验收标准（`scripts/e2e_v3_verify.sh`）：**H.265+G.711A 经 TCP Passive 接入并由 RTSP(TCP/UDP) 并发拉流 `ffprobe` 识别 `hevc`+`pcm_alaw`、`ffmpeg -v error` 0 错码且音画时长差 `<= 250ms` + 同流 HTTP-FLV 回 `415` 隔离 + H.264+G.711A 双协议共存 + `tshark` 核验双 `SETUP`/RTCP SR/PT=8 + ASan/UBSan `SIGINT` 0 泄漏 + v1/v2 全量回归全绿**。

---

## 6. 架构决策记录（ADRs）

- [0001-cpp17-zero-third-party-deps-v1.md](./docs/adr/0001-cpp17-zero-third-party-deps-v1.md) — 语言标准定为 C++17，坚持零第三方依赖并延后录像
- [0002-single-thread-epoll-with-stream-isolation.md](./docs/adr/0002-single-thread-epoll-with-stream-isolation.md) — 采用单线程 `epoll + timerfd` Reactor 与每流 `StreamSession` 隔离
- [0003-per-stream-dynamic-udp-port-pool.md](./docs/adr/0003-per-stream-dynamic-udp-port-pool.md) — 每流独占动态偶数媒体端口池（`10000–20000`）
- [0004-v1-http-flv-h264-only-and-on-demand-pull.md](./docs/adr/0004-v1-http-flv-h264-only-and-on-demand-pull.md) — 坚持 H.264 纯视频、按需拉流与 4MB 慢客断连背压
- [0005-rtp-tcp-passive-rfc4571-shared-port-pool.md](./docs/adr/0005-rtp-tcp-passive-rfc4571-shared-port-pool.md) — v2 引入 RTP over TCP Passive（RFC 4571），复用端口池、单连接硬隔离并跳过重排直喂 PS 解封装
- [0006-device-channel-split-with-v1-fallback.md](./docs/adr/0006-device-channel-split-with-v1-fallback.md) — v2 拆分 `Device` 与 `Channel` 领域模型，自动 Catalog 查询并向下兼容 v1 单通道设备
- [0007-rtsp-output-over-shared-media-sink.md](./docs/adr/0007-rtsp-output-over-shared-media-sink.md) — v2 基于共享 `MediaSink` 新增 RTSP 输出（默认 `:8554`，TCP Interleaved + UDP），H.265/G.711 留至 v3
- [0008-h265-psm-detection-rfc7798-and-flv-415.md](./docs/adr/0008-h265-psm-detection-rfc7798-and-flv-415.md) — v3 以 PSM 为唯一编码事实来源引入 H.265 解包与 RFC 7798 RTSP 输出，HTTP-FLV 明确返回 `415` 不做 Enhanced FLV
- [0009-g711-audio-rtsp-dual-track-rtcp-sr-and-flv-opt-in.md](./docs/adr/0009-g711-audio-rtsp-dual-track-rtcp-sr-and-flv-opt-in.md) — v3 引入 G.711A/U 20ms 音频、RTSP 双 Track 与 28B RTCP SR 音画同步，HTTP-FLV 默认纯视频并支持 `?audio=1` 透传
