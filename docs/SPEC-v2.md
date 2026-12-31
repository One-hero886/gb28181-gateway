# gb28181-gateway v2 规格说明（SPEC-v2）

> 基于 [CONTEXT.md](../CONTEXT.md)、[GLOSSARY.md](../GLOSSARY.md)、[AGENTS.md](../AGENTS.md) 及 [ADR 0001–0007](./adr/) 综合生成。  
> 约束基线：`Ponytail lite` · Linux C++17 · 零第三方依赖 · 单线程 `epoll` Reactor · 每流状态隔离 · 固定十六进制/文本样本与抓包验证。

---

## Problem Statement

v1 已验证“单通道国标设备 → `RTP over UDP` → HTTP-FLV”的完整闭环，但在真实安防与监控部署中仍存在三大核心缺口：
1. **严格防火墙/弱网接入受阻**：大量政企/园区摄像头只允许出向 TCP（无法收发 UDP 媒体流），v1 仅支持 `RTP over UDP`，无法接入此类设备；
2. **NVR 多通道设备不可用**：真实 NVR 以 1 个 `DeviceID` 注册却下挂多路摄像头通道，v1 将 `DeviceID` 直接当作唯一流键，无法发现和分别点播不同通道；
3. **输出协议单一**：桌面播放器、NVR 级联与第三方算法分析节点普遍需要标准 **RTSP** 拉流，v1 虽预留了 `MediaSink` 接缝但仅有 HTTP-FLV 一种实现。

需要一个保持单线程零依赖轻量化优势的 **v2** 演进版本，补齐 **RTP over TCP Passive（RFC 4571）**、**Catalog 多通道目录查询与点播** 和 **RTSP（TCP Interleaved + UDP）输出**，并在同一路流上实现 HTTP-FLV 与 RTSP 零拷贝并发分发。

---

## Solution

在 v1 核心架构上做最小正交扩展：
- **收流层**：在 `StreamSession` 中引入薄接缝 `IRtpReceiver`，新增 `RtpTcpPassiveReceiver` 复用 `PortPool(10000–20000)` 监听单个偶数端口，接通首个设备连接后即关 `listen_fd`，按 RFC 4571 拆帧校验 SSRC 并直接喂入 `PsDemuxer::Feed()`；支持 `gateway.toml` 全局 `rtp_transport` 及冷启动 `?transport=tcp|udp` 覆盖；
- **控制面与领域层**：将 `Device` 与 `Channel` 拆分为独立概念，`SipServer` 在 `REGISTER 200 OK` 后自动下发 `Catalog` 查询并按 `(device_id, SN)` 合并多包分片 XML；`StreamManager` 改为按 `channel_id` 建流并向父 `Device` 路由信令，保留无 Catalog 单通道自动兼容；
- **分发与输出层**：`MediaFrame` 透传 90kHz `pts_90k`/`dts_90k`，新增零依赖 `RtspServer`（默认 `:8554`）与 `RtspSession`（实现 `MediaSink`），零拷贝遍历 `avcc_payload` 封装 RFC 6184 Single NALU / FU-A，同时支持 TCP Interleaved（4MB 慢客断连）与 UDP 单播（60s 会话保活超时）。

---

## User Stories

### RTP over TCP Passive（RFC 4571）
1. 作为处于严格 NAT/防火墙后的国标设备，我希望在网关配置 `rtp_transport = "tcp_passive"` 时收到含 `m=video <port> TCP/RTP/AVP 96`、`a=setup:passive`、`a=connection:new` 的 `INVITE` SDP，以便主动建立 TCP 连接推流。
2. 作为开发者，我希望在全局默认 `udp` 下通过冷启动 query（`?transport=tcp`）按流指定 TCP Passive，以便在同一网关上同时对照验收 UDP 与 TCP 两路流。
3. 作为网关，我希望每条 TCP Passive 流从现有 `PortPool(10000–20000)` 分配独占偶数端口并在 `accept` 首个连接后立即关闭监听 socket，以便阻止第二连接串流并原子回收端口。
4. 作为网关，我希望在 TCP 粘包、半包（包括 2 字节长度头本身被拆跨两次 `recv`）场景下准确按 RFC 4571 还原每一帧 RTP，校验 SSRC（含 200 OK SDP `y=` 覆盖）后跳过重排直喂 `PsDemuxer`。
5. 作为网关，当某路 TCP Passive 流收到非法帧长（`< 12`）、畸形 RTP 或对端 `FIN/RST` 断开时，我希望立即按单流隔离销毁该 `StreamSession`、归还端口并通知其下游，绝不影响其他流。
6. 作为网关，当某路 TCP Passive 流持续高速推流时，我希望限制每 `epoll` tick 最多解析 `256` 帧，以便不饿死单线程 Reactor 上的其他流与定时器。

### Catalog 目录查询与多通道点播
7. 作为多通道 NVR 设备，我希望完成 `REGISTER 200 OK` 后收到网关自动下发的 `MESSAGE (Query Catalog)`（带有限重传防丢包），以便上报我名下的所有摄像头通道。
8. 作为多通道 NVR 设备，当我把目录拆分为多个 `MESSAGE` XML 分片（含相同 `<SN>`、总条数 `<SumNum>` 与多条 `<Item>`）回复时，我希望网关按 `(device_id, SN)` 增量合并而不是后包覆盖前包。
9. 作为网关运维者，我希望每个设备缓存的通道数有上限（默认 `256`）且自动忽略非法 20 位 `DeviceID` 的目录项，以便异常 XML 不会撑爆内存。
10. 作为观众，我希望通过 `/live/<channel_id>.flv` 或 `rtsp://<host>:8554/live/<channel_id>` 直接点播 NVR 下的指定通道，网关自动将 `INVITE`（Request-URI/`To`/`Subject`/`SDP u=` 为 `channel_id`）发往其父设备的 `peer_ip:port`。
11. 作为现有 v1 单通道摄像头，即使我不响应 `Catalog` 查询，我也希望观众访问 `/live/<device_id>.flv` 时继续正常点播，保持 100% 向下兼容。
12. 作为观众，当我点播 Catalog 中 `<Status>OFF</Status>` 的离线通道时，我希望网关直接返回 `404` 而不向 NVR 发无意义的 `INVITE`。
13. 作为网关，当一台 NVR 父设备心跳超时离线、注销或被新地址顶替时，我必须一次性销毁该设备名下全部活跃通道的 `StreamSession` 并归还所有端口。
14. 作为开发者，我希望在 `GET /api/streams` 中看到每个设备下的 `channels[]` 列表以及每条流的 `device_id` 与 `channel_id`，并在 `web/index.html` 中直接点击任意通道播放。

### RTSP 输出（TCP Interleaved + UDP）
15. 作为 `ffplay`/VLC 用户，我希望通过 `rtsp://<host>:8554/live/<channel_id>` 拉流，网关完整支持 `OPTIONS`、`DESCRIBE`、`SETUP`、`PLAY`、`TEARDOWN` 与保活 `GET_PARAMETER`。
16. 作为首位 RTSP 观众，当我对尚未开启的在线通道发起 `DESCRIBE` 时，我希望网关自动触发国标 `INVITE` 并将 `DESCRIBE` 挂起为 `Pending`（最多 `5s`），等首帧 `SPS/PPS+IDR` 就绪后返回含真实 `sprop-parameter-sets` 与 `profile-level-id` 的 `200 OK` SDP；超时返回 `504`，通道离线返回 `404`。
17. 作为 `ffplay -rtsp_transport tcp` 观众，我希望通过 `SETUP Transport: RTP/AVP/TCP;unicast;interleaved=0-1` 在同一 TCP 连接上接收 `$` 交织 RTP 帧，并在我是慢客户端导致队列超过 `4MB` 时仅断开我而不波及同流其他 HTTP-FLV 或 RTSP 观众。
18. 作为默认 UDP 拉流的 `ffplay`/VLC 观众，我希望通过 `SETUP Transport: RTP/AVP;unicast;client_port=A-B` 接收 RFC 6184 单播 RTP 流；若我异常断网且 `60s` 无保活，网关自动超时清理我的会话以便流可正常进入 `15s` 空闲回收。
19. 作为观看含 B 帧视频流或大尺寸 IDR 帧的 RTSP 观众，我希望网关直接从 `MediaFrame::avcc_payload` 零拷贝切分 RFC 6184 Single NALU 与 FU-A 分片、使用原始 90kHz `pts_90k` 作为 RTP 时间戳、在每个 IDR 前内联下发 `SPS`/`PPS`、仅帧末置 `Marker=1`，从而实现中途秒开与零花屏播放。
20. 作为运维者，我希望 `gateway.toml` 默认 `rtsp_port = 8554`（可改为 `554` 或设为 `0` 关闭 RTSP 服务），并支持同一通道同时被 HTTP-FLV、RTSP(TCP)、RTSP(UDP) 观众共享一条国标流。

### 模拟器与验收
21. 作为开发者，我希望 `gb_simulator` 支持 TCP Passive 推流与 `--channels <N>` 多通道分片 Catalog 应答及多通道并发 `INVITE`/`BYE`，以便一条命令跑通全套 v2 端到端解码、抓包与 ASan 零泄漏验收。

---

## Implementation Decisions

### 1. 模块演进与新增边界

| 模块 | v2 变更摘要 | 隔离与约束 |
| :--- | :--- | :--- |
| **`common`** | `GatewayConfig` 新增 `rtp_transport`（默认 `"udp"`）、`catalog_refresh_ms`（默认 `0`）、`rtsp_port`（默认 `8554`）、`rtsp_udp_session_timeout_ms`（默认 `60000`）；提供无依赖 Base64 编码小工具 | 零第三方依赖；未知配置项仍 fail-closed |
| **`rtp`** | 抽出 `IRtpReceiver` 接口（`Start/Stop/SetExpectedSsrc/Stats`），`RtpUdpReceiver` 实现之；新增 `RtpTcpPassiveReceiver`（RFC 4571 增量拆帧 + 单连接 accept 后关 `listen_fd` + 256 帧/tick 预算 + 异常回调销毁单流） | 复用 `PortPool(10000–20000)`，不跨流共享任何状态 |
| **`sip`** | 扩展 `sdp` 支持 `RtpTransportMode`（`Udp` / `TcpPassive`，输出 `TCP/RTP/AVP` + `a=setup:passive` + `a=connection:new`）；新增 `Catalog` XML 构造与多包分片解析；`DeviceManager` 维护 `Device → Channel` 表（单设备上限 `256`）并提供按 `channel_id` 解析父设备与 v1 回退；`SipServer` 在注册成功后自动查 Catalog 并路由通道级 `INVITE` | `INVITE` 发往父设备 `peer_ip:port`，`To`/`Subject`/`u=` 填 `channel_id` |
| **`media`** | `MediaFrame` 增补 `pts_90k`/`dts_90k`；`StreamManager` / `StreamSession` 主键改为 `channel_id`（同时记录 `parent_device_id` 与 `transport_mode`）；父设备离线/顶替一次性销毁其全部子通道流；`MediaSink::OnStreamError(int status_code, const char* reason)` 保持通用 | `StreamSession` 仍是单流隔离唯一单元 |
| **`http_flv`** | `RouteHttpRequest` 支持解析可选 `?transport=tcp\|udp`；`BuildStreamsJson` 扩展 `devices[].channels[]` 与 `streams[].channel_id` / `transport`；`web/index.html` 展示通道列表与一键播放 | 100% 保持 v1 URL 与响应兼容 |
| **`rtsp`（新增 `gw_rtsp`）** | 增量 RTSP/1.0 报文解析与响应构造；SDP 生成（`sprop-parameter-sets`、`profile-level-id`、`control:trackID=0`）；RFC 6184 H.264 打包器（零拷贝遍历 `avcc_payload` → Single NALU / FU-A + 内联 SPS/PPS + `$` 交织帧）；非阻塞 `RtspServer` 与 `RtspSession`（实现 `MediaSink`，TCP 4MB 背压 + UDP 60s 保活超时） | 挂载在同一个单线程 `EventLoop` 上 |
| **`app`** | `GatewayApp` 装配可选 `RtspServer`（`rtsp_port > 0` 启动，端口冲突 fail-fast），停机顺序 `HttpServer → RtspServer → StreamManager → SipServer → PortPool` | 优雅退出 0 泄漏 |
| **`tools/gb_simulator`** | 识别 SDP `TCP/RTP/AVP` + `a=setup:passive` 主动 `connect` 按 RFC 4571 推流；新增 `--channels <N>` 多通道分片 Catalog 应答与多路并发 `MediaSession` 映射（按 `call_id` 隔离） | 零第三方依赖，默认 `--channels 1` 兼容 v1 |

### 2. 关键状态机与接口契约

- **RFC 4571 增量拆帧状态机**（`RtpTcpPassiveReceiver`）：
  - 每次 `EPOLLIN` 读入线性接收缓冲（上限防 OOM）；循环检查 `buf.size() >= 2`，读大端 `uint16_t frame_len`：
    - `frame_len < 12` → 触发帧错回调销毁单流；
    - `buf.size() < 2 + frame_len` → 等待下次可读（支持长度头与载荷任意半包）；
    - 解析 `ParseRtpPacket` 失败 → 销毁单流；SSRC 不匹配 → 计入 `ssrc_mismatches` 丢弃；合法载荷 → 直喂 `PsDemuxer::Feed()`；单次 `OnReadable` 最多处理 `256` 帧，若仍有完整帧剩余则继续保持 `EPOLLIN` 调度下一 tick。
- **RTSP 会话状态机**（`RtspSession` 实现 `MediaSink`）：
  ```text
  [Init] ──(DESCRIBE)──► [PendingDescribe] ──(OnStreamReady + SPS/PPS)──► [Described]
                                │                                              │
                     (5s超时→504 / 离线→404)                             (SETUP: TCP/UDP)
                                ▼                                              ▼
                            [Closed] ◄──(TEARDOWN / EOF / 4MB慢客 / UDP 60s)── [Playing] ◄──(PLAY)── [Ready]
  ```
  - 注意：`DESCRIBE` 若需按需冷启动，订阅后挂起直到 `OnStreamReady`；收到 `200 OK` SDP 后保留订阅（或 `SETUP` 复用该活跃流，若客户端 `DESCRIBE` 后不再发 `SETUP` 则靠连接空闲超时 `10s` 或关闭触发 `Unsubscribe`，防止冷启动流泄漏）。
- **API 演进**：
  - `GET /live/<channel_id>.flv[?transport=tcp|udp]`
  - `rtsp://<host>:<rtsp_port>/live/<channel_id>[?transport=tcp|udp]`
  - `GET /api/streams`：在 `devices[]` 增加 `channels: [{"channel_id", "name", "status"}]`，在 `streams[]` 增加 `channel_id` 与 `transport`（`"udp" | "tcp_passive"`），保留原有 `device_id`、`state`、`rtp_port`、`ssrc`、`sinks`、`rtp_received`、`rtp_reordered`、`rtp_lost`、`frames` 字段确保向下兼容。

---

## Testing Decisions

### 1. 测试接缝（沿用 v1 两层高价值接缝）
1. **接缝 1 — 纯协议字节/文本边界（无 Socket、确定性、ASan/UBSan）**：
   - **E1（RFC 4571 拆帧与 TCP Passive SDP 样本）**：
     - 2 字节长度头被拆跨 1 字节半包 + 多帧粘包 + 真实 RFC 3550 载荷 → 逐帧精确还原；
     - 畸形长度 `0x00 0x00`、`0x00 0x0B`（11B < 12B）→ 立即返回帧错不越界；
     - `BuildGbInviteSdp(..., TcpPassive)` 必须产出 `m=video <port> TCP/RTP/AVP 96`、`a=setup:passive`、`a=connection:new`、`y=<10位SSRC>`，且 `ParseGbSdp` 精确反解。
   - **E2（Catalog 多包分片 XML 样本）**：
     - 2 个分片 `MESSAGE`（`SumNum=3`：`Num=2` + `Num=1`，含 1 条 `Status=OFF` 与 1 条非法非 20 位 ID）→ 正确合并出 3 条合法通道，保留 ON/OFF 状态，忽略非法 ID；超 256 上限截断不膨胀。
   - **E3（RTSP 报文、SDP 与 RFC 6184 十六进制样本）**：
     - Base64(`67 42 C0 1F`) == `"Z0LAHw=="`, Base64(`68 CB 80 CC B2`) == `"aMuAzLI="`；生成 SDP 含 `profile-level-id=42C01F` 与 `sprop-parameter-sets=Z0LAHw==,aMuAzLI=`；
     - 小 NALU（`<= 1400B`）→ Single NALU RTP 包，帧末 `M=1`；
     - 大 NALU（`3000B` 按 `MTU=1400`）→ 3 个 **FU-A** 分片：首片 `FU indicator=(nal_hdr & 0xE0)|28`、`FU header=0x80|nal_type`、`M=0`；中片 `0x00|nal_type`、`M=0`；末片 `0x40|nal_type`、`M=1`，重组后与原始 NALU 逐字节一致；
     - Interleaved 帧头严格为 `0x24 <channel> <len_hi> <len_lo>` + RTP 字节；
     - 含 B 帧码流验证 RTP 时间戳使用 `pts_90k`（允许跨帧展示顺序递增而非 DTS）。
2. **接缝 2 — 进程内回环 & 进程级端到端（真实 Socket + `ffmpeg` + `tshark` + ASan）**：
   - `test_tcp_passive_ingest`：TCP Passive 完整收流、第二连接被拒、对端 `RST/FIN` 或非法帧长单流销毁不波及兄弟流；
   - `test_catalog_multichannel`：单设备 2 通道并发点播、OFF 通道 `404`、v1 无 Catalog 单通道兼容、父设备离线联动销毁 2 路活跃流；
   - `test_rtsp_server`：冷启动 `DESCRIBE` Pending（出图 & 5s `504` & 离线 `404`）、TCP Interleaved 4MB 慢客隔离、UDP 60s（测试缩短）超时回收、同流 HTTP-FLV + RTSP 并发共享与空闲 `BYE`；
   - `scripts/e2e_v2_verify.sh`：`gb_simulator --channels 2` + TCP Passive 推含 B 帧 `test.ps` → 同一通道并发拉 HTTP-FLV + `ffmpeg -rtsp_transport tcp` + `ffmpeg -rtsp_transport udp` 全部 **0 错码**，`tshark`（`sip || rtp || rtsp || http`）逐字段核验，ASan/UBSan `SIGINT` 0 泄漏。

---

## Out of Scope

以下内容明确不在 v2 范围（留 v3+）：
- H.265（HEVC）解封装、Enhanced-FLV 与 RFC 7798 打包；
- G.711A/U 或 AAC 音频解析、透传与转码；
- `RTP over TCP Active`、SIP over TCP、RTCP 统计/NACK/FEC；
- RTSP `PAUSE`、`ANNOUNCE/RECORD` 推流与 RTSP Digest 鉴权；
- RTMP / HLS / WebRTC 输出、FFmpeg 录像、SQLite 持久化、多线程 `EventLoopPool`、HTTP 写管理接口。

---

## Further Notes

- **阿里云防火墙提醒**：v2 部署公网实测前，须在阿里云安全组补充放行 **`TCP 10000–20000`**（供 TCP Passive 设备连入推流）与 **`TCP 8554`**（或自定义的 `rtsp_port`），与 v1 原有的 `UDP 5060`、`TCP 8080`、`UDP 10000–20000` 并存。
- 所有 v1 既有 17 个 CTest 套件与 `scripts/e2e_verify.sh` 必须在 v2 全程保持 100% 绿色不回退。
