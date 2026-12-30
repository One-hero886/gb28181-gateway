# gb28181-gateway v1 规格说明（SPEC-v1）

> 基于 [CONTEXT.md](../CONTEXT.md)、[AGENTS.md](../AGENTS.md) 及 [ADR 0001–0004](./adr/) 综合生成。  
> 约束基线：`Ponytail lite` · Linux C++17 · 零第三方依赖 · 每流状态隔离 · 协议代码十六进制样本与抓包验证。

---

## Problem Statement

安防与工业监控场景下，GB/T 28181 摄像头通过 **SIP（UDP 5060）+ RTP（MPEG-PS）** 推送视频流，但现代 Web 浏览器（`flv.js`）和常见桌面播放器（`ffplay`）无法直接解析国标信令与 PS 封装流；同时在公网/弱网 UDP 环境下，摄像头流存在序列号 16 位回绕、乱序、跨 PES 帧边界撕裂、慢观众阻塞全局与单设备故障污染其他通道等工程问题。

需要一个轻量、零外部库依赖、字节级透明可控的 Linux C++17 流媒体网关第一版（v1），稳定完成“国标设备接入 → 按需点播收流 → PS 解封装出 H.264 → HTTP-FLV 实时分发”的端到端闭环。

---

## Solution

构建单线程 Linux `epoll + timerfd` 驱动的 **gb28181-gateway v1**：
- 设备通过 SIP/UDP 5060 完成注册（Digest MD5 鉴权）与 `Keepalive` 保活；
- 观众通过 `GET /live/<device_id>.flv` 访问时，网关按需从 `10000–20000` 偶数端口池为该流分配独占 UDP 端口并向设备发起 `INVITE → 200 OK → ACK`；
- 独立的 `StreamSession` 收取 RTP（64 槽位 16 位回绕重排）并经流式 `PsDemuxer` 提取完整 H.264 Access Unit，送入零拷贝 `MediaSource`（缓存最新 `SPS/PPS` 与最近 1 个 GOP）；
- `HttpFlvSession`（实现 `MediaSink`）以 HTTP Chunked 将 AVCC FLV Tag 实时推送给浏览器 `flv.js` 与 `ffplay`，并在慢客户端超 `4MB`、上游静默 `10s` 或无观众空闲 `15s` 时自动隔离与回收资源。

---

## User Stories

### 设备接入与 SIP 控制面
1. 作为一台国标摄像头，我希望向网关 UDP `5060` 发送 `REGISTER` 并完成 `401 Unauthorized` Digest MD5 鉴权，以便安全注册上线。
2. 作为开发者，我希望在配置 `password = ""` 时跳过 Digest 鉴权直接回复 `200 OK`，以便本地快速联调模拟器。
3. 作为一台在线国标摄像头，我希望周期性发送 `MESSAGE(Keepalive)` 刷新在线租约，以便网关持续识别我在线。
4. 作为网关运维者，我希望设备超过 `90s` 未发 `Keepalive` 时自动标记离线并销毁该设备所有活跃流，以便不残留僵尸会话与端口。
5. 作为一台国标摄像头，当我向网关发送非 `Keepalive` 的 `MESSAGE`（如 `Catalog` 上报）时，我希望网关返回 `200 OK` 而不报错断连，以便兼容常规设备行为。
6. 作为云服务器部署者，我希望网关在 `INVITE` 的 SDP `c=IN IP4` 中写入配置的 `public_ip`，以便公网摄像头能把 RTP 推回网关。
7. 作为网关，当我向摄像头发起 `INVITE` 并收到 `200 OK` 后，我必须立即回复携带设备 `To tag` 的 `ACK`，以便摄像头持续推流而不触发 32 秒超时停流。

### 媒体收流与解封装
8. 作为网关，我希望每条活跃流从 `10000–20000` 分配独占的偶数 UDP 端口并设置 `SO_RCVBUF = 4MB`，以便匹配云服务器已放行防火墙段且实现 fd 级物理隔离。
9. 作为网关，我希望按 SDP `y=` 十进制 10 位 SSRC 转换为 32 位无符号整数校验 RTP 包头，以便过滤误发到该端口的串流包。
10. 作为网关，我希望在收到含 `CSRC`、`Extension` 或 `Padding` 的合法 RFC 3550 包时准确剥离载荷，并在遇到畸形/截断包时安全丢弃而不越界。
11. 作为网关，我希望在 UDP 乱序与 16 位 `seq` 从 `65535 → 0` 回绕时通过 64 槽位环形窗口摆正顺序，以便下游 PS 流不损坏。
12. 作为网关，我希望在真实丢包时最多等待 `40ms` 后主动跳过缺失序号并统计丢包数，以便不发生队头永久卡死。
13. 作为网关，我希望流式解封装 MPEG-PS（`0xBA/0xBB/0xBC/0xBE/0xE0~EF`）并解析 33 位 90kHz PTS/DTS，忽略音频 PES（`0xC0–0xDF`）与 H.265，以便输出干净的 H.264 视频帧。
14. 作为网关，我希望在 H.264 起始码 `00 00 00 01` 被拆跨两个 PES 包时仍能通过连续 ES 缓冲与 `first_mb_in_slice == 0` 准确切分每一帧，以便杜绝宏块花屏与丢帧。

### 按需拉流、分发与故障隔离
15. 作为首位 HTTP-FLV 观众，我希望请求 `GET /live/<device_id>.flv` 时网关自动触发 `INVITE` 并将我的连接保持在 `Pending` 状态直到首帧 `SPS/PPS + IDR` 就绪，以便打开页面一次就能出图。
16. 作为首位观众，当设备离线时我希望立即收到 `404 Not Found`，当 `INVITE` 超过 `5s` 仍未出流时我希望收到 `504 Gateway Timeout` 且网关回收半开流与 UDP 端口。
17. 作为中途加入的观众，我希望连上活跃流后立刻收到 `FLV Header(0x01) + AVC Sequence Header + 最近 1 个 GOP 缓存`，以便实现首帧秒开。
18. 作为连续播放超过 4.66 小时的观众，我希望 FLV Tag 正确写入高 8 位 `TimestampExtended`，以便时间戳不回绕卡死播放器。
19. 作为正常观看的观众，当同流中其他弱网观众发送队列积压超过 `4MB` 时，我希望网关主动断开该慢观众而不影响我的画面流畅度。
20. 作为网关，当某台摄像头连续 `10s` 无 RTP 数据时，我希望仅销毁该 `StreamSession`、关闭其下游连接、尽力发 `BYE` 并归还端口，绝不影响其他摄像头流。
21. 作为网关，当某条流的最后一个观众断开并持续 `15s` 无新观众接入时，我希望自动发送 `BYE` 停流并回收 UDP 端口与内存状态；若 `15s` 内有新观众接入则取消定时器直接复用该流。

### 观测与验证
22. 作为开发者，我希望通过 `GET /api/streams` 获取在线设备、活跃流及 RTP 丢包/重排/帧数统计 JSON，并通过 `web/index.html` 在浏览器中直接用 `flv.js` 预览画面。
23. 作为开发者，我希望运行零依赖单元测试验证每个协议模块的固定十六进制样本，并运行自研 GB28181 模拟器配合 Wireshark 抓包与 ASan/UBSan 完成端到端零泄漏验收。

---

## Implementation Decisions

### 1. 模块划分（7 个核心模块 + 1 个验证工具）

| 模块 | 职责边界 | 状态所有权与隔离要求 |
| :--- | :--- | :--- |
| **`common`** | 配置解析（极简 `.toml/.ini`）、`stderr` logfmt 日志、单调毫秒时钟、RFC 1321 MD5 | 无全局可变业务状态 |
| **`reactor`** | 单线程 Linux `epoll + timerfd` 事件循环（`AddFd/ModFd/DelFd`、`RunAfter/RunEvery/CancelTimer`、`Quit`） | 仅管理 fd 回调与定时器，不感知协议语义 |
| **`sip`** | SIP/UDP 5060 报文解析与构造、Digest MD5 鉴权、GB28181 SDP 生成与解析、`DeviceManager`（90s 保活） | 持有 `DeviceSession` 表；按回调与 `StreamManager` 解耦 |
| **`rtp`** | `PortPool`（`10000–20000` 偶数端口池）、`RtpPacket` 零拷贝解析、`RtpReorderBuffer`（64 槽 / 40ms） | 每个 `StreamSession` 独占实例，绝不跨流共享 |
| **`demux`** | 流式 `PsDemuxer`（PS 剥壳 + 连续 ES H.264 AU 切帧）+ `H264Utils`（Annex-B ↔ AVCC） | 每个 `StreamSession` 独占实例 |
| **`media`** | 不可变 `MediaFrame`、`MediaSource`（引用计数零拷贝分发 + 最新 `SPS/PPS` + 1 GOP 缓存）、`MediaSink` 抽象、`StreamSession` 与 `StreamManager` 生命周期编排 | **`StreamSession` 是单流故障隔离唯一单元** |
| **`http_flv`** | 轻量 HTTP/1.1 服务端（`:8080`）、`FlvMuxer`（内存缓冲生成 FLV 字节块 + Chunked 帧）、`HttpFlvSession`（实现 `MediaSink`，4MB 背压）、`GET /api/streams`、静态 `web/index.html` | 单连接独立发送缓冲，超 4MB 立即自毁并从 `MediaSource` 摘除 |
| **`tools/gb_simulator`** | 零依赖 GB28181 模拟推流器（SIP 注册/401 MD5/心跳/INVITE→200 OK/收 BYE 停流 + 读取 `.ps` 发 RTP，支持 `--start-seq`、`--reorder`、`--loss`） | 独立可执行程序，专用于端到端自动化与 Wireshark 抓包验收 |

### 2. 核心接口与状态机定义（部分来源于 P0 原型验证）

#### (1) Reactor 接口（`ADR-0002`）
```cpp
using TimerId = uint64_t;
using IoCallback = std::function<void(uint32_t events)>;

class EventLoop {
public:
    bool AddFd(int fd, uint32_t events, IoCallback cb);
    bool ModFd(int fd, uint32_t events);
    void DelFd(int fd); // 必须在 close(fd) 前调用，防止 fd 复用误触发

    TimerId RunAfter(uint64_t delay_ms, std::function<void()> cb);
    TimerId RunEvery(uint64_t interval_ms, std::function<void()> cb);
    void CancelTimer(TimerId id);

    void Run();
    void Quit();
};
```

#### (2) SIP 与设备管理接口
```cpp
struct SipMessage {
    bool is_request{true};
    std::string method;       // REGISTER / MESSAGE / INVITE / ACK / BYE
    std::string request_uri;
    int status_code{0};       // 100 / 200 / 401 / 404 / 486 ...
    std::string reason;
    std::unordered_map<std::string, std::string> headers; // key 统一转小写
    std::string body;
};

struct DeviceSession {
    std::string device_id;    // 20 位国标 ID
    std::string peer_ip;
    uint16_t peer_port{0};
    std::string auth_nonce;
    bool registered{false};
    uint64_t last_seen_ms{0};
};

// SipServer 对外仅暴露两类动作 + 两类回调：
// 动作：SendInvite(device_id, rtp_port, ssrc, call_id) / SendBye(dialog)
// 回调：OnInviteOk(call_id, dialog) / OnInviteFailed(call_id, status_code) / OnDeviceOffline(device_id)
```

#### (3) RTP / PS / H.264 接口（沿用 P0 零错码原型形状）
```cpp
struct RtpPacketView {
    uint8_t version, csrc_count, payload_type;
    bool padding, extension, marker;
    uint16_t seq;
    uint32_t timestamp, ssrc;
    const uint8_t* payload;
    size_t payload_len;
};
bool ParseRtpPacket(const uint8_t* data, size_t len, RtpPacketView& out);
int16_t SeqDiff(uint16_t a, uint16_t b); // (int16_t)(uint16_t)(a - b)

// RtpReorderBuffer: Push(pkt, now_ms), CheckTimeout(now_ms), Flush()
// PsDemuxer: Feed(data, len), Flush() -> VideoFrameCallback(pts_ms, dts_ms, annexb_data)
// PortPool(10000, 20000): std::optional<uint16_t> AcquireEvenPort(); void Release(uint16_t port);
```

#### (4) 媒体源、订阅缝与 `StreamSession` 状态机（`ADR-0004`）
```cpp
struct MediaFrame {
    bool is_keyframe{false};
    int64_t pts_ms{0};
    int64_t dts_ms{0};
    std::vector<uint8_t> avcc_payload; // 已剥离 SPS/PPS/AUD，转为 4B 大端长度前缀的只读 AVCC
};
using MediaFramePtr = std::shared_ptr<const MediaFrame>;

class MediaSink {
public:
    virtual ~MediaSink() = default;
    virtual void OnSequenceHeader(const std::vector<uint8_t>& sps,
                                  const std::vector<uint8_t>& pps) = 0;
    virtual void OnVideoFrame(const MediaFramePtr& frame) = 0;
    virtual void OnStreamReady() = 0;   // 冷启动 Pending -> 发送 HTTP 200 + FLV Header
    virtual void OnStreamError(int http_status, const char* reason) = 0; // 404 / 504 / 断流关闭
};
```

**`StreamSession` 生命周期状态机（单流隔离核心）**：
```text
  [Init] ──(首个观众订阅, 分配偶数端口+发INVITE, 启5s定时器)──► [Inviting]
                                                                 │
           ┌──(5s超时 / 设备拒接 / 设备离线)──────────────────────┤
           ▼                                                     │(收到200 OK → 回ACK → 收到首帧SPS/PPS+IDR)
      [Closing] ◄──(10s无RTP / 设备离线)──── [Streaming] ◄───────┘
           ▲                                  │       ▲
           │                                  │       │(15s内新观众加入, 取消定时器)
           │                                  ▼       │
           └──(15s到期仍无观众, 发BYE)─── [IdleWait] ─┘

  [Closing] 原子清理动作：取消本流全部 timer → DelFd+close(udp_fd) → PortPool::Release(port)
            → 通知全部 Sink 关闭 → 从 StreamManager map 移除释放。
```

### 3. API 与协议契约
- `GET /live/<device_id>.flv`：
  - 设备不在线 → `404 Not Found`；
  - 冷启动超时（5s 无关键帧）→ `504 Gateway Timeout`；
  - 正常响应头：`HTTP/1.1 200 OK`、`Content-Type: video/x-flv`、`Transfer-Encoding: chunked`、`Cache-Control: no-cache`、`Access-Control-Allow-Origin: *`。
- `GET /api/streams`：返回 `200 OK` + `application/json`，手拼 JSON 包含 `devices[]`（`device_id`, `peer`, `last_seen_ms`）与 `streams[]`（`device_id`, `state`, `rtp_port`, `ssrc`, `sinks`, `rtp_received`, `rtp_reordered`, `rtp_lost`, `frames`）。
- `GET /` 或 `GET /index.html`：返回内置或磁盘读取的极简 `flv.js` 预览页。
- 配置文件（`gateway.toml`）：支持覆盖所有阈值（端口池 `10000–20000`、`public_ip`、`password`、`90s/5s/10s/15s/4MB/64/40ms`）。

---

## Testing Decisions

### 1. 测试原则与测试接缝（Testing Seams）
遵循**只测外部可观测行为、不测私有内部实现**原则，设置 **两层高价值接缝**（而非碎片化 mock）：
1. **接缝 1 — 纯函数/纯状态机字节边界（无 Socket、确定性）**：直接向协议解析器/封装器喂入**固定十六进制字节样本**并断言输出结构或字节流，全程开启 `-fsanitize=address,undefined`；
2. **接缝 2 — 进程级回环端到端接缝（真实 UDP/TCP Socket）**：用自研 `gb_simulator` 向真实的 `gb28181_gateway` 进程走完 `SIP 5060 → RTP 10000–20000 → HTTP-FLV 8080` 完整网络栈，用 `ffmpeg -v error -f flv` 校验零错码、用 `Wireshark` 核对真实抓包、用缩短后的超时配置（如 `invite=500ms, upstream=500ms, idle=300ms`）自动化验证全部异常与回收分支。

*(先例：P0 原型中已跑通 4 项 RTP 单测与 125 帧 `test.ps` 全帧零错码解码校验，v1 沿用同等严格度。)*

### 2. 各模块十六进制样本验收标准（全部强制落入单元测试）

#### 模块 A：`common`（MD5）与 `sip`（SIP 解析 + Digest 鉴权 + GB28181 SDP）
- **A1（MD5 基准向量）**：
  - 输入 `""` → 输出 `"d41d8cd98f00b204e9800998ecf8427e"`；
  - 输入 `"abc"` → 输出 `"900150983cd24fb0d6963f7d28e17f72"`。
- **A2（Digest MD5 鉴权验收）**：
  - 给定 `user="34020000001320000001"`, `realm="3402000000"`, `pass="12345678"`, `method="REGISTER"`, `uri="sip:34020000002000000001@3402000000"`, `nonce="a1b2c3d4e5f6"`，按 RFC 2617 算出的 `response` 必须与校验函数精确匹配；篡改密码任意 1 字符必须返回 `401`；配置 `password=""` 时无 `Authorization` 头也必须返回 `200 OK`。
- **A3（SIP/XML/SDP 样本解析）**：
  - 固定原始 `REGISTER`、`MESSAGE(Keepalive)` XML（含 `<CmdType>Keepalive</CmdType><DeviceID>34020000001320000001</DeviceID>`）和设备回传 `200 OK` SDP 文本样本：必须准确提取 `Call-ID`、`From tag`、`To tag`、`CSeq`、`Via branch`、`DeviceID`；
  - 构造的 `INVITE` SDP 必须包含 `c=IN IP4 <public_ip>`、`m=video <even_port> RTP/AVP 96`、`a=rtpmap:96 PS/90000` 及 10 位十进制 `y=0100000001`，且解析回 `uint32_t` 必须严格等于 `100000001`（`0x05F5E101`）。

#### 模块 B：`rtp`（`RtpPacket` + `RtpReorderBuffer` + `PortPool`）
- **B1（复杂 RFC 3550 十六进制样本 — 30 字节）**：
  ```text
  B1 E0 FF FE 00 00 AF C8 05 F5 E1 01 11 22 33 44 BE DE 00 01 AA BB CC DD DE AD BE EF 00 02
  ```
  - 验收：`ParseRtpPacket` 返回 `true`，且 `version=2, padding=true, extension=true, csrc_count=1, marker=true, pt=96, seq=65534, timestamp=45000, ssrc=0x05F5E101, payload_len=4, payload={DE, AD, BE, EF}`。
- **B2（畸形/截断防御样本，ASan 0 越界）**：
  - `len=11`、`version=1 (0x40...)`、`CC=2` 但总长仅 `16B`、`X=1` 但缺扩展长度、`P=1` 且末尾字节为 `0x00` 或 `0xFF` → 全部必须返回 `false`。
- **B3（16 位回绕乱序 + 超时样本）**：
  - 依次喂入 `seq = {65534, 1, 0, 1(重复), 65535, 2, 65534(过旧)}` → 输出严格为 `{65534, 65535, 0, 1, 2}`，`wrap_arounds=1, reordered_recovered=2, stale_or_duplicate=2, lost_packets=0`；
  - 丢包超时样本：`seq = {100, 102, 103}` 在 `t=35ms` 不跳过，在 `t=55ms`（≥ 40ms）跳过 `101` 输出 `{100, 102, 103}` 且 `lost_packets=1`；
  - 窗口溢出样本：`seq = 100` 后突跳 `seq = 180`（`diff=80 >= 64`），必须推进窗口不越界、不死循环。
- **B4（端口池 `10000–20000`）**：
  - 仅分配偶数端口、不重复分配、归还后可复用、耗尽返回 `std::nullopt`。

#### 模块 C：`demux`（`PsDemuxer` + `H264Utils`）
- **C1（MPEG-2 Pack + System Header + PSM 十六进制样本）**：
  - Pack Header（14B）：`00 00 01 BA 44 00 04 00 04 01 86 66 CF F8` → `pack_headers=1`（`stuffing=0`）；
  - System Header（15B）：`00 00 01 BB 00 09 C3 33 67 00 21 FF E2 E0 E6` → `system_headers=1`；
  - PSM（24B）：`00 00 01 BC 00 12 E1 FF 00 00 00 08 1B E0 00 00 90 C0 00 00 00 00 00 00` → 必须准确映射 `0xE0 → H.264(0x1B)`、`0xC0 → G.711A(0x90)`。
- **C2（Video PES + 33 位 PTS 十六进制样本 — 20 字节）**：
  ```text
  00 00 01 E0 00 0E 80 80 05 21 00 03 5F 91 00 00 00 01 65 88
  ```
  - 验收：解析出 33 位 `pts_90k = 45000`（`pts_ms = 500`），提取出 H.264 载荷 `00 00 00 01 65 88`；遇到 `0x000001C0`（音频 PES）必须安全跳过不污染视频流。
- **C3（跨 PES 起始码撕裂样本）**：
  - 将两帧 H.264 的第 2 帧起始码 `00 00 00 01` 拆为 PES #1 末尾 `00 00` 与 PES #2 开头 `00 01 41 9A ...`，且按 7 字节任意小块调用 `Feed()` → 验收必须完整吐出 2 帧、零字节截断。
- **C4（Annex-B → AVCC 样本）**：
  - 输入：`00 00 00 01 67 42 C0 1F 00 00 00 01 68 CB 80 CC B2 00 00 01 06 05 AA 00 00 00 01 65 88 84`
  - 验收：切出 4 个纯 NALU（无幽灵尾 `0x00`）：`type=7 (4B)`、`type=8 (5B)`、`type=6 (3B)`、`type=5 (3B)`；IDR 转 AVCC 严格等于 `00 00 00 03 65 88 84`。

#### 模块 D：`http_flv`（`FlvMuxer` + HTTP Chunked）
- **D1（FLV 文件头 13 字节）**：
  - 必须严格等于 `46 4C 56 01 01 00 00 00 09 00 00 00 00`（`flags=0x01` 纯视频）。
- **D2（AVC Sequence Header 40 字节样本）**：
  - 给定 `SPS = 67 42 C0 1F`（4B）、`PPS = 68 CB 80 CC B2`（5B），`dts=0ms`：
  - 必须输出：
    - 11B Header：`09 00 00 19 00 00 00 00 00 00 00`
    - 25B Data：`17 00 00 00 00 01 42 C0 1F FF E1 00 04 67 42 C0 1F 01 00 05 68 CB 80 CC B2`
    - 4B PrevTagSize：`00 00 00 24`（`11 + 25 = 36`）。
- **D3（超 4.66 小时 `TimestampExtended` 样本）**：
  - 输入 `dts_ms = 0x01020304` → 输出 Tag Header 字节 `[4..7]` 必须严格等于 `02 03 04 01`。
- **D4（HTTP Chunked 帧格式样本）**：
  - 封装 13 字节 FLV Header 后的 Chunk 字节必须严格等于 `64 0D 0A`（`"d\r\n"`）+ 13 字节 Header + `0D 0A`（`"\r\n"`）。

#### 模块 E：端到端回环 & Wireshark 抓包验收（最高接缝）
1. **正常全链路 + 乱序回绕**：`gb_simulator`（`start_seq=65520`, `reorder=15%`）注册并心跳 → 两个 HTTP 客户端一先一后拉取 `/live/<device_id>.flv`（验证冷启动出图 + 中途 1-GOP 秒开）→ 录下 HTTP-FLV 响应体经 `ffmpeg -v error -f flv -i - -f null -` **0 错码**；
2. **故障与回收全分支**：
   - 离线设备拉流 → `404`；
   - 模拟器拒发 RTP → `5s`（测试配 `500ms`）后回 `504` 且端口归还；
   - 慢客户端停止 `recv()` 导致缓冲超 `4MB` → 仅断开该客户端，另一正常客户端零丢帧；
   - 模拟器中途停推 RTP → `10s`（测试配 `500ms`）后网关自动清理流与端口；
   - 全部观众断开 → `15s`（测试配 `300ms`）后模拟器收到 `BYE`，端口池空闲数恢复 100%；
3. **抓包与内存门槛**：Wireshark 过滤 `sip || rtp || http` 人工核对完整信令与流交互；全程开启 `ASan/UBSan` 优雅退出零泄漏。

---

## Out of Scope

以下能力明确排除在 v1 之外（仅在架构上保留必要接缝，不写实现代码）：
- **收流**：`RTP over TCP Passive/Active (RFC 4571)`、SIP over TCP、RTCP 统计/NACK/FEC；
- **编码与媒体**：H.265（HEVC）、音频 PES（G.711A / AAC）解析与转码；
- **输出协议**：RTMP 服务端/推流客户端、RTSP Server、HLS、WebRTC（由 `MediaSink` 预留至 v2）；
- **录像与存储**：FFmpeg 免转码 fMP4 录像、SQLite 索引、历史回放（`Playback`）、下载（`Download`）、数据库持久化；
- **控制面与并发**：多级 `Catalog` 目录树解析、云台控制（PTZ）、管理写接口与鉴权登录、多线程 `EventLoopPool`；
- **第三方库**：不引入 `eXosip2`、`pugixml`、`spdlog`、`toml++`、`nlohmann/json`、`FFmpeg`、`SQLite3`、`GoogleTest`。

---

## Further Notes

- 现有参考原型位于相邻目录 `../p0_lab_ps_to_flv/`，其中的 `RtpPacket`、`RtpReorderBuffer`、`PsDemuxer`、`H264Utils` 与 `FlvMuxer` 已通过真实 125 帧 720p PS 流零错码验证，可直接迁移并按 C++17 与 `MediaSink` 契约精简整理进正式工程。
- 推荐按 **依赖从底到顶、每步可独立单测** 的顺序推进编码：`common + reactor` → `rtp + demux`（迁入并跑通全部十六进制单测）→ `sip + DeviceManager` → `media (StreamSession + MediaSource)` → `http_flv + web` → `tools/gb_simulator` 全链路联调与 Wireshark/ASan 验收。
