# gb28181-gateway (v3)

[![CI](https://github.com/One-hero886/gb28181-gateway/actions/workflows/ci.yml/badge.svg)](https://github.com/One-hero886/gb28181-gateway/actions/workflows/ci.yml)

轻量级 Linux **C++17**、**零第三方库依赖** 的 GB/T 28181 流媒体网关：在 v2 的 SIP 注册鉴权、心跳保活、Catalog 多通道、按需 `INVITE` / 空闲 `BYE`、每流独占动态偶数端口池（UDP / TCP Passive RFC 4571）、16 位回绕乱序重排与流式 PS 解封装基础上，v3 新增 **H.265（HEVC）双编码接入**（PSM 编码识别 + RFC 7798 RTSP 输出）、**G.711A/U 音频解包与 RTSP 双轨**（含 28 字节 RTCP Sender Report 音画同步）；HTTP-FLV 对 H.265 流明确回 `415` 并提示改用 RTSP，对 H.264+G.711 流默认纯视频、支持 `?audio=1` 可选透传 FLV G.711 音频 Tag。媒体仍经零拷贝共享 `MediaSource` + 1-GOP 秒开缓存实时分发到 **HTTP-FLV (Chunked)**（浏览器 `flv.js` / `ffplay`）与 **RTSP** 客户端。

> **v3 验收状态**：远端（阿里云 ECS，ASan/UBSan，显式 `-j2`）全量 CTest（31/31）与 `scripts/e2e_v3_verify.sh --with-regression`（含 v1 `e2e_verify.sh`、v2 `e2e_v2_verify.sh` 与 v3 全链路）已全部通过。

---

## 1. 架构与数据流

```text
[国标摄像头 / 自研 gb_simulator（--channels N 多通道 NVR + UDP/TCP Passive 推流）]
   ├── SIP/UDP :5060 / 15060      (REGISTER / 401 Digest MD5 / Keepalive / Catalog / INVITE / ACK / BYE / CANCEL)
   ├── RTP/UDP :10000-20000       (每流独占 1 个偶数端口，PT=96 MPEG-PS 承载 H.264/H.265 + G.711)
   └── RTP/TCP Passive :10000-20000 (RFC 4571 2B 长度头 + RTP，设备主动连入网关监听端口)
            │
            ▼
┌──────────────────────────────────────────────────────────────────────────────┐
│                单线程 Linux epoll + timerfd Reactor (C++17, 零依赖)            │
│                                                                              │
│  SipServer ──► DeviceManager (MD5 鉴权 / 心跳超时；Catalog 分片合并 → 通道表)  │
│      │        CatalogAssembler（SN/SumNum 分片聚合，支持 NVR 多通道）           │
│      ▼  (按需 INVITE + Timer A 重传 / 空闲 BYE / Pending CANCEL；UDP|tcp_passive)│
│  StreamManager ──► StreamSession (单流故障唯一隔离单元)                         │
│      │  UDP 收流 或 TCP Passive 监听（共用偶数端口池；RFC 4571 拆帧）            │
│      │  + RtpReorderBuffer (64 槽, 65535→0 回绕, 40ms 丢包超时)                 │
│      │  + PsDemuxer (PSM 0x24/0x1B/0x90/0x91 编码识别; H.264/H.265 AU+G.711)   │
│      │  (上游超时静默自动销毁该流，不影响其他通道)                               │
│      ▼                                                                       │
│  MediaSource (零拷贝共享 Frame + VPS/SPS/PPS + 1 GOP 缓存)                      │
│      ├──► HttpServer :8080 (HTTP-FLV Chunked；H.265→415；?audio=1 可选音频)     │
│      │      ├── GET /live/<20位ChannelID>.flv (Pending 超时 504; 4MB 断慢客)     │
│      │      ├── GET /api/streams  (设备/通道/活跃流 JSON)                      │
│      │      └── GET / | /index.html (flv.js 实时预览，按通道点播)               │
│      └──► RtspServer :8554 (RTSP/1.0+SDP; H.264/H.265+G.711 双轨+28B RTCP SR)  │
│             └── RTSP DESCRIBE/SETUP/PLAY/TEARDOWN/GET_PARAMETER               │
└──────────────────────────────────────────────────────────────────────────────┘
```

### 核心模块划分

| 模块 | 目录 | 职责 |
| :--- | :--- | :--- |
| `gw_common` | `src/common/` | RFC 1321 MD5、极简 `.toml/.ini` 配置加载 |
| `gw_reactor` | `src/reactor/` | Linux `epoll + timerfd` 单线程事件循环 |
| `gw_rtp` | `src/rtp/` | 偶数端口池（`10000–20000`，UDP 与 TCP Passive 共享）、RFC 3550 零拷贝解析、64 槽 16 位回绕重排、非阻塞 UDP 收流、TCP Passive 被动监听与 RFC 4571 拆帧 |
| `gw_demux` | `src/demux/` | 流式 MPEG-PS 解封装、PSM（`0xBC`）编码识别（H.264=`0x1B`/H.265=`0x24`/G.711A=`0x90`/G.711U=`0x91`，无 PSM 回退 H.264 并忽略音频）、33 位 PTS/DTS 回绕展开、H.264/H.265 AU 切帧（`h265_utils`：VPS/SPS/PPS 提取、IRAP 判定、`first_slice_segment_in_pic_flag`）、G.711A/U 音频 PES（`0xC0..0xDF`）20ms/160B 切帧、Annex-B ↔ AVCC/HVCC |
| `gw_sip` | `src/sip/` | SIP 编解码（多 `Via`/紧凑头）、Digest MD5 鉴权、GB SDP（`y=` SSRC、`TCP/RTP/AVP` + `a=setup`）、`DeviceManager` 多通道目录、`CatalogAssembler` 分片合并、`SipServer` |
| `gw_media` | `src/media/` | `MediaFrame`/`VideoConfig`/`AudioFrame`、`MediaSource`（H.265 需 VPS+SPS+PPS+IRAP 才就绪；1-GOP 缓存 + 中途参数集变更；音频实时转发不占 GOP 缓存）、`StreamSession`（UDP / TCP Passive 收流、`?transport=tcp\|udp` 覆盖、`video_codec`/`audio_codec` 上报）、`StreamManager` |
| `gw_http_flv` | `src/http_flv/` | `FlvMuxer`（含 `TimestampExtended` 与 SI24 CTS；G.711 音频 Tag `0x72`/`0x82`）、增量 HTTP 解析与安全路由（`?audio=1\|0`）、`HttpServer`（4MB 慢客断连、写预算、Slowloris 超时；H.265 流回 `415` 附 `rtsp://` 提示并退订） |
| `gw_rtsp` | `src/rtsp/` | RTSP/1.0 报文编解码与路由、SDP（H.265 `sprop-vps/sps/pps` + 可选 `trackID=1` PCMA/PCMU 双轨）、RFC 6184 H.264 与 RFC 7798 H.265（FU `Type=49` + IRAP 前内联参数集）RTP 打包、`G711RtpPacketizer`（PT=8/0）与 28 字节 RTCP Sender Report、TCP `$` 交织（`0-1`/`2-3`）/ UDP 双端口、非阻塞 `RtspServer` 与 `RtspSession`（实现 `MediaSink`） |
| `gw_app` | `src/app/`, `src/main.cpp` | 主程序装配（HTTP + RTSP + SIP + 媒体）、CLI 参数解析、端口冲突快速退出、`signalfd` `SIGINT`/`SIGTERM` 优雅停机 |
| `gw_sim_core` | `tools/gb_simulator/` | 模拟器核心静态库：`sim_catalog` 纯函数（通道 ID/分片 Catalog XML）、多会话（按 `call_id` 隔离）、TCP Passive 推流状态机、`--tcp-framing normal\|coalesce\|split` 与背压、`OffsetPsPackPesTimestamps` 循环推流音画时间戳同步偏移（视频 `0xE0..0xEF` + 音频 `0xC0..0xDF`，mod 2^33） |
| `gb_simulator` | `tools/gb_simulator/` | 零依赖 GB28181 模拟推流器（Digest MD5、Keepalive、Catalog 多通道、INVITE/ACK/BYE、固定种子乱序/丢包/回绕注入） |

---

## 2. 环境要求与构建运行

### 2.1 编译依赖（零第三方 C/C++ 库）
- Linux（内核支持 `epoll`、`timerfd`、`signalfd`）
- `g++ >= 8`（C++17）与 `cmake >= 3.16`
- 端到端验收脚本额外需要：`ffmpeg`、`ffprobe`、`curl`、`tcpdump`、`tshark`、`python3`、`ss`；v3 样本生成（`generate_test_ps_v3.sh`）另需 ffmpeg 构建含 `libx265` 与 `libx264` 编码器

### 2.2 编译

```bash
# 默认 Debug 构建开启 -Wall -Wextra -Wpedantic 与 ASan/UBSan
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j2

# 生产 Release 构建（关闭 Sanitizer）
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DENABLE_ASAN=OFF
cmake --build build-release -j2
```

> **并行度硬约束**：所有 `cmake --build` 一律显式 `-j1` 或 `-j2`，**禁止无数字的 `-j`**。低内存环境（如 2 核 1.6 GiB、0 Swap 的阿里云 ECS）无上限并行会触发 OOM；验收脚本内置的自动构建同样使用 `--parallel 2`。

编译产出：
- 网关主程序：`./build/gb28181_gateway`
- GB28181 模拟推流器：`./build/gb_simulator`

### 2.3 运行网关

```bash
# 默认加载当前目录 gateway.toml，也可用 -c / --config 指定路径
./build/gb28181_gateway -c gateway.toml
```

运行特性：
- 配置文件缺失、含未知键、缺 `password` 项，或 SIP/HTTP 端口绑定冲突时，均打印 `level=error` 并**立即非零退出**。
- 收到 `SIGINT`（Ctrl+C）或 `SIGTERM` 时经 `signalfd` 按 `HttpServer → StreamManager(发 BYE 回收端口) → SipServer → EventLoop` 顺序优雅停机，ASan/LSan 下零泄漏退出。
- 打开浏览器访问 `http://<server_ip>:8080/` 即可查看在线设备并用 `flv.js` 实时播放；也可使用 `ffplay http://<server_ip>:8080/live/<20位DeviceID>.flv`。

### 2.4 公网实播效果预览

阿里云 ECS 公网实播（`gb_simulator --start-seq 65520 --reorder 15 --seed 42` 经 `SIP 5060` + 公网 EIP 动态偶数 RTP 端口回环，`flv.js` 实时解码含 B 帧 H.264 Main 码流，`rtp_lost=0`）：

![HTTP-FLV 实时预览](docs/assets/playback.png)

### 2.5 `gb_simulator` 常用参数

```bash
# v2 多通道 NVR（Catalog 2 通道）+ TCP Passive 推流（默认 normal 帧模式）
./build/gb_simulator --server-ip 127.0.0.1 --server-port 15060 \
  --device-id 34020000001320000001 --password 12345678 \
  --ps-file /tmp/test.ps --fps 25 --channels 2 --keepalive-ms 2000 \
  --tcp-framing normal
```

| 参数 | 说明 |
| :--- | :--- |
| `--channels <1..256>` | 通道数量，默认 `1`（保持 v1 单通道行为，不响应 Catalog 查询）；`>=2` 时以 NVR 模式应答分片 Catalog，通道 ID 从 `34020000001310000001` 递增 |
| `--tcp-framing <normal\|coalesce\|split>` | TCP Passive 推流的 RFC 4571 分帧模式，默认 `normal`；`coalesce` 同 tick 拼批（≤16 帧/64KB），`split` 单帧三段（1B/1B/剩余，段间 1ms，用于半包边界验证，发得较慢属预期） |
| `--start-seq <n>` / `--reorder <0..100>` / `--loss <0..100>` / `--seed <n>` | 确定性 RTP 序号起点、重排/丢包注入比例与固定种子 |
| `--no-rtp` | INVITE 回 200 OK 但不推 RTP（用于 504 故障验证） |
| `--stop-after-ms <ms>` | 到点停止推流（用于上游静默超时验证） |

---

## 3. 配置说明（`gateway.toml`）

| 配置项 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `sip_ip` | `"0.0.0.0"` | SIP UDP 与 HTTP TCP 监听地址 |
| `sip_port` | `5060` | SIP UDP 监听端口 |
| `sip_domain` | `"3402000000"` | SIP Digest `realm` / 国标域编码 |
| `sip_id` | `"34020000002000000001"` | 网关 20 位国标编码 |
| `public_ip` | `"127.0.0.1"` | 写入 `INVITE` SDP `c=IN IP4` 的公网/可达 IP |
| `password` | `"12345678"` | **必填**；显式设为 `""` 可免鉴权本地联调 |
| `keepalive_timeout_ms` | `90000` | 心跳离线判定超时（同时受注册 `Expires` 上限约束） |
| `nonce_ttl_ms` | `30000` | Digest 一次性 `nonce` 有效期 |
| `catalog_refresh_ms` | `0` | 定时 Catalog 刷新间隔（0 禁用；注册 `200 OK` 后仍会自动查询一次 Catalog） |
| `rtp_transport` | `"udp"` | 默认收流模式：`"udp"` 或 `"tcp_passive"`（RFC 4571 被动监听，需防火墙放行 TCP 端口池）；HTTP/RTSP 可用 `?transport=tcp\|udp` 在冷启动时覆盖 |
| `rtp_port_min` / `rtp_port_max` | `10000` / `20000` | 每流独占动态偶数端口池范围，**UDP 与 TCP Passive 共享** |
| `rtp_reorder_window` | `64` | 16 位序列号环形重排窗口槽位数 |
| `rtp_reorder_timeout_ms` | `40` | 缺包最大等待超时（超时跳号防队头阻塞） |
| `invite_timeout_ms` | `5000` | 冷启动点播挂起 `Pending` 超时（超时回 `504` 并回收端口） |
| `upstream_timeout_ms` | `10000` | 活跃流连续无 RTP 静默超时自动销毁 |
| `idle_timeout_ms` | `15000` | 最后观众断开后的空闲回收超时（到期发 `BYE`） |
| `http_port` | `8080` | HTTP-FLV 与 `/api/streams` 监听端口 |
| `slow_client_max_bytes` | `4194304` | 单 HTTP 连接待发缓冲上限（4MB，超限仅断开该慢客） |
| `rtsp_port` | `8554` | RTSP 输出监听端口；设为 `0` 禁用 RTSP 服务 |
| `rtsp_udp_session_timeout_ms` | `60000` | RTSP UDP 客户端会话保活超时（无活动后断开并回收资源） |

---

## 4. 协议链路概览

1. **SIP 注册与保活**：摄像头发送 `REGISTER` → 网关回 `401 Unauthorized`（随机一次性 `nonce`）→ 摄像头按 RFC 2617 计算 Digest MD5（支持无 `qop` 与 `qop=auth`）重发 `REGISTER` → 网关校验通过回 `200 OK`；后续按 `MESSAGE(Keepalive)` 续租，超时离线自动清理其全部活跃流。
2. **按需点播与停流**：首位观众请求 `GET /live/<device_id>.flv` → 网关从 `10000–20000` 取偶数端口并发送国标 `INVITE`（带 `Subject`、`Contact`、SDP `public_ip` 及 10 位十进制 `y=` SSRC，配 Timer A 指数退避重传）→ 收到 `200 OK` 后同步对端 `y=` SSRC 并回复携带 `To tag` 的 `ACK` → 媒体就绪后下发流；所有观众断开 `idle_timeout_ms` 后发送 `BYE`（Pending 期间取消发送 `CANCEL`）并回收端口。
3. **RTP → PS → H.264 → HTTP-FLV**：
   - `RtpUdpReceiver` 过滤 SSRC 并经 `RtpReorderBuffer` 处理 `65535→0` 回绕与乱序；
   - `PsDemuxer` 解析 Pack(`0xBA`)/System(`0xBB`)/PSM(`0xBC`)/Video PES(`0xE0`，含 `PES_packet_length=0`)、展开 33 位 PTS/DTS，按 PSM 声明解包音频 PES（`0xC0..0xDF`；无 PSM 时忽略音频，保持 v1/v2 兼容），并在连续 ES 缓冲上按 `first_mb_in_slice == 0`（H.264）或 `first_slice_segment_in_pic_flag`（H.265）切分完整 Access Unit；
   - `FlvMuxer` 将 Annex-B 转为 AVCC 封装为 FLV Video Tag（写入 `TimestampExtended` 高 8 位与有符号 24 位 `CompositionTime = PTS - DTS`，完整支持含 B 帧码流），以 HTTP/1.1 Chunked 推送。
4. **v2 Catalog 多通道发现**：设备注册成功后网关发送 `MESSAGE(Query Catalog)`，设备可回复多个 `MESSAGE(Response Catalog)` 分片（同 `SN`/`SumNum`、`<DeviceList Num>` 分片）；`CatalogAssembler` 按期聚合后写入 `DeviceManager` 通道表（`/api/streams` 的 `devices[].channels[]`），`/live/<ChannelID>.flv` 与 `rtsp://.../live/<ChannelID>` 均可按通道点播，`BYE/CANCEL` 按通道独立回收。
5. **v2 RTP over TCP Passive（RFC 4571）**：`rtp_transport = "tcp_passive"` 或 URL `?transport=tcp` 时，`INVITE` SDP 携带 `m=video <port> TCP/RTP/AVP 96`、`a=setup:passive`、`a=connection:new`，设备回 `a=setup:active` 并主动连接网关端口；网关按 2 字节大端长度头 + RTP 拆帧后进入同一 `RtpReorderBuffer → PsDemuxer → MediaSource` 管线，端口池与回收逻辑与 UDP 共享。
6. **v2 RTSP 输出**：`DESCRIBE` 返回真实 `SDP`（`sprop-parameter-sets`、`profile-level-id`、`a=control:trackID=0`），`SETUP` 支持 TCP `interleaved=0-1`（`$` 交织）与 UDP `client_port`，`PLAY/TEARDOWN/GET_PARAMETER` 与 `MediaSink` 对接；首个 RTSP 观众同样可按需触发 `INVITE`。
7. **v3 PSM 编码识别与 H.265 解封装**：PSM（`0xBC`）是编码唯一事实来源（H.264=`0x1B`、H.265=`0x24`、G.711A=`0x90`、G.711U=`0x91`）；H.265 流收齐 VPS(32)/SPS(33)/PPS(34) 且到达首个 IRAP 关键帧（16..21）后才对观众就绪，多 slice 帧按 `first_slice_segment_in_pic_flag` 精确切帧；`GET /api/streams` 的 `streams[]` 新增 `video_codec`（`"h264"|"h265"`）与 `audio_codec`（`"none"|"pcma"|"pcmu"`）。
8. **v3 G.711 音频与 RTSP 双轨 + RTCP SR**：任意尺寸音频 PES 规范化为 20ms（160 字节）8kHz 单声道帧（90kHz PTS 展开、33 位回绕单调递增）；流含音频时 `DESCRIBE` 返回双轨 SDP（`trackID=0` 视频 + `trackID=1` `PCMA/8000` 或 `PCMU/8000`），`SETUP` 支持单/双轨（TCP 交织 `0-1`/`2-3` 或 UDP 双独立端口），在每轨首包 RTP 之前发送初始 28 字节 RTCP Sender Report（RFC 3550）并每 5 秒按单次线性单调时钟锚点周期推进，避免 B 帧重排导致时间轴回跳；纯视频流保持单轨 v2 兼容。
9. **v3 HTTP-FLV H.265 拒绝与可选音频**：对 H.265 流请求 `GET /live/<id>.flv` 立即返回 `415 Unsupported Media Type`（正文含 `rtsp://<ip>:<port>/live/<id>` 提示）并退订，不影响同流的 RTSP 观众；H.264+G.711 流默认纯视频（FLV 头 `hasAudio=0`，保护浏览器 `flv.js`），URL 带 `?audio=1` 时返回 `hasAudio=1` 的 FLV 头并透传 PCMA（`0x72`）/PCMU（`0x82`）音频 Tag。

---

## 5. 测试与端到端验收

### 5.1 单元测试与固定十六进制样本（31 个 CTest 套件）

```bash
ctest --test-dir build --output-on-failure
```

覆盖范围：RFC 3550 复杂包头与畸形防御（B1–B2）、16 位回绕重排与端口池（B3–B4）、MPEG-PS/PSM/33 位 PTS 回绕/跨 PES 撕裂/Annex-B→AVCC（C1–C4）、MD5/Digest/多 Via/紧凑头/设备状态机（A1–A3）、INVITE/ACK/BYE/CANCEL/GOP 缓存、FLV/CTS/TimestampExtended/Chunked/HTTP 安全路由/慢客隔离（D1–D4）、模拟器分包与 `GatewayApp` 回环集成；v2 新增 Catalog 编解码与多通道组装、`RFC 4571` 拆帧与 TCP Passive SDP、TCP Passive 回环、RTSP 报文/SDP Base64/H.264 RTP 打包/`RtspServer` 及模拟器 `sim_catalog` 与 `--tcp-framing` CLI 固定样本用例；v3 新增 PSM 编码识别与 H.265 解包（`h265_utils` VPS/SPS/PPS/IRAP/多 slice）、RFC 7798 FU 分片重组与 H.265 SDP、G.711 粘包/拆包/回绕切帧、`G711RtpPacketizer` 与 28 字节 RTCP SR 布局、HTTP-FLV `415`/`?audio=1`（`0x72`/`0x82` Tag）以及模拟器音频 PES 循环偏移（音画 lock-step 回绕）固定样本用例。

### 5.2 生成确定性含 B 帧 MPEG-PS 样本

```bash
bash scripts/generate_test_ps.sh /tmp/test.ps
```

该脚本使用 `ffmpeg -f lavfi -i testsrc=duration=10:size=640x360:rate=25` 与 `libx264`（`profile=main`、`bf=2`、`GOP=25`、`repeat-headers=1`）封装为标准 MPEG-PS，不依赖任何外部视频文件，并可端到端验证 B 帧的 `PTS/DTS` 与 FLV `CompositionTime`。

### 5.3 一键端到端自动化验收（含 `ffmpeg` 解码、`tshark` 抓包与 ASan 退场）

```bash
bash scripts/e2e_verify.sh
# 如需保留临时日志与 .pcap 供 Wireshark 图形界面查看：
bash scripts/e2e_verify.sh --keep-artifacts
```

脚本内置 `trap` 兜底清理，异常中断不留残留进程，自动完成：
- 端口冲突快速退出与 `SIGTERM`/`SIGINT` 优雅停机验收；
- `gb_simulator --start-seq 65520 --reorder 15 --seed 42` 确定性弱网推流 + 双路 `curl`（冷启动 + 中途 1-GOP 秒开）+ `ffmpeg -v error` 0 错码与 B 帧/CTS 统计 + `/api/streams` 核对 + 空闲 `BYE` 后 `ss` 验证 UDP 端口归零；
- 全故障矩阵：离线 `404`、`--no-rtp` `504`、真实 `4MB` 慢客户端隔离、`--stop-after-ms` 上游静默超时；
- `tcpdump` + `tshark -Y "sip || rtp || http"` 逐字段核对 Digest MD5、`public_ip`、`y=` SSRC、`ACK To tag`、`BYE`、RTP `65535→0` 回绕与 HTTP-FLV Chunked；
- 全程 ASan/UBSan 零越界、零泄漏核验。

### 5.4 v2 一键环回验收（`scripts/e2e_v2_verify.sh`，仅 E2E，不内置 CTest）

```bash
bash scripts/e2e_v2_verify.sh                                  # 默认 --tcp-framing normal
bash scripts/e2e_v2_verify.sh --keep-artifacts                 # 保留日志、FLV 与 pcap
bash scripts/e2e_v2_verify.sh --tcp-framing coalesce           # TCP Passive 粘包边界冒烟
bash scripts/e2e_v2_verify.sh --tcp-framing split              # 半包边界 + 源头背压（发得慢属预期）
BUILD_DIR=/path/to/build bash scripts/e2e_v2_verify.sh         # 覆盖构建目录
```

脚本使用隔离端口（SIP `15060`、HTTP `18080`、RTSP `18554`、RTP/TCP 端口池 `19100–19140`，不占用公网演示端口），内置 `trap` 清理，自动完成：
- `gb_simulator --channels 2` 注册 + Catalog Query/Response 分片合并 → `/api/streams` 出现 2 个通道；
- 通道 1 先以 HTTP-FLV `?transport=tcp` 建立 TCP Passive 流，再并发加入 `ffmpeg -rtsp_transport tcp` 与 `-rtsp_transport udp` 两路 RTSP 观众（URL 不带 query），断言 `sinks=3`；
- 通道 2 以默认 UDP 并发拉取 HTTP-FLV，断言双通道独立 `rtp_port` 与各自 `transport`；
- 两路 HTTP-FLV 产物（ch1/ch2）经 `ffmpeg -v error` 0 错码、解码含 B 帧且含非零 CTS；两路 RTSP（TCP/UDP）完整解码到 null（`ffmpeg -v error` 0 错码、退出码 0），并用 `showinfo` 统计总帧数 ≥20、B 帧 ≥1；
- 空闲 `BYE` 后 `/api/streams` 清空、模拟器两通道均收到 `bye_received`、`ss` 验证 `19100–19140` 的 UDP 与 TCP 绑定归零；
- `SIGINT` 优雅退出（网关/模拟器退出码 0、日志无 sanitizer 报错/泄漏），模拟器 `tcp_frames_dropped=0`；
- `tshark` 抓包逐字段审计：SIP Catalog XML、TCP Passive/UDP INVITE SDP、`ACK`/`BYE`、RTSP 方法/Transport/SDP、HTTP-FLV `?transport=tcp`/`video/x-flv`/`chunked`、RFC 4571 帧（十六进制自检 `2B` 长度 + RTP V=2 PT=96 同 SSRC）。

说明：全量 CTest 与 E2E 分离，验收时单独执行 `ctest --test-dir build --output-on-failure`；`split` 模式受源头背压影响，3 秒内帧数可少于 `normal`，但要求 `tcp_frames_dropped=0` 且 0 错码。

### 5.5 v3 多编码样本生成与一键环回验收（`scripts/e2e_v3_verify.sh`）

#### v3 确定性多编码国标 PS 样本

```bash
bash scripts/generate_test_ps_v3.sh                          # 默认 h265+pcma → test_v3_h265_pcma.ps
bash scripts/generate_test_ps_v3.sh h265+pcma /tmp/a.ps      # H.265 + G.711A
bash scripts/generate_test_ps_v3.sh h264+pcma /tmp/b.ps      # H.264 + G.711A
bash scripts/generate_test_ps_v3.sh h265+pcmu /tmp/c.ps      # H.265 + G.711U（可选组合）
```

生成器先用 `ffmpeg`（`testsrc` + 固定噪声 seed 的 `libx265`/`libx264` 含 B 帧裸流 + 440Hz 8kHz 单声道 `pcm_alaw`/`pcm_mulaw`）产出确定性源，再由内嵌 Python 封装为标准国标 MPEG-2 PS：`0xBA` Pack Header + `0xBB` System Header + `0xBC` PSM（`0x24`/`0x1B`/`0x90`/`0x91` 映射，含 MPEG-2 非反射 CRC-32）+ `0xE0` 视频 PES（PTS+DTS，时间戳取自容器权威值）+ `0xC0` 音频 PES（160B/20ms）；每个关键帧 Pack 重发 `0xBB`+`0xBC`（贴近真实国标摄像头）。脚本内置 B 帧数、ES 尺寸对齐、PES/Pack 计数与 `ffprobe` 编码识别自检。

#### v3 一键环回验收

```bash
bash scripts/e2e_v3_verify.sh                     # 缺二进制时自动 ASan/UBSan 构建（--parallel 2）
bash scripts/e2e_v3_verify.sh --keep-artifacts    # 保留日志、PS/FLV/MKV 与 pcap
bash scripts/e2e_v3_verify.sh --no-build          # 跳过自动构建，直接用 BUILD_DIR 既有二进制
bash scripts/e2e_v3_verify.sh --with-regression   # 一并执行全量 CTest + v1 + v2 回归
BUILD_DIR=/path/to/build bash scripts/e2e_v3_verify.sh
```

脚本使用隔离端口（SIP `15160`、HTTP `18180`、RTSP `18654`、RTP 池 `19300–19340`），全局 `rtp_transport="tcp_passive"` 接入，两幕编排（同网关顺序接入 H.265 与 H.264 模拟器），内置 `trap` 兜底清理与 30 分钟看门狗（超时报告卡住的步骤名），自动完成：

- **场景 1（H.265+G.711A 主链路）**：TCP Passive 接入，RTSP(TCP) 8s 双轨录制（Matroska `.mkv`）+ RTSP(UDP) 8s 并发拉流——`ffprobe` 识别 `hevc` + `pcm_alaw`（8000Hz mono）、`ffmpeg -v error` 0 错码、音画双轨 `last-pts` 差与时间跨度 `span` 差均 ≤ 250ms；
- **415 隔离**：同流并发请求 HTTP-FLV 断言 `415` + `rtsp://` 提示，同期两路 RTSP 观众 0 中断 0 错码；
- **场景 2（H.264+G.711A 三路共存）**：同流并发 HTTP-FLV 默认（纯视频 `0x01` 头、0 音频 Tag）、HTTP-FLV `?audio=1`（`0x05` 头 + `0x72` PCMA Tag + `ffprobe` `pcm_alaw`）与 RTSP 双轨，`/api/streams` 断言 `sinks=3`；
- **tshark 协议核验**：RTSP 双 `SETUP`（`trackID=0`/`trackID=1`）、H.265 SDP（`sprop-vps/sps/pps`）、PCMA `rtp.p_type==8`、RTCP SR `rtcp.pt==200`、HTTP `415`；
- **收尾**：模拟器与网关 `SIGINT` 退出码 0、ASan/UBSan 0 报告 0 泄漏、端口 100% 归还（RTP 池 UDP+TCP 与 SIP/HTTP/RTSP）。

> **实测结果**：远端（阿里云 ECS，ASan/UBSan，`cmake --build build -j2` 0 告警）全量 31/31 CTest、`e2e_verify.sh`（v1）、`e2e_v2_verify.sh`（v2）与 `e2e_v3_verify.sh --with-regression`（v3，22/22 项）均已全绿通过。

### 5.6 阿里云安全组放行说明

| 用途 | 协议/端口 | 说明 |
| :--- | :--- | :--- |
| SIP 信令 | `UDP 5060` | 国标设备 REGISTER / Keepalive / INVITE / BYE |
| HTTP-FLV 与 API | `TCP 8080` | 浏览器/ffplay 拉流与 `/api/streams` |
| RTP（UDP 与 TCP Passive 共享端口池） | `UDP 10000–20000` 与 **`TCP 10000–20000`** | v2 新增放行 `TCP 10000–20000`，供 TCP Passive 设备主动连入；与 `rtp_port_min/max` 保持一致 |
| RTSP 输出 | **`TCP 8554`**（或自定义 `rtsp_port`） | v2 新增；TCP 交织 RTSP 控制与媒体，UDP 客户端另需放行其协商端口 |
| 环回验收 | 无需放行公网 | `e2e_v2_verify.sh` 仅使用 `127.0.0.1` 隔离端口；公网 TCP Passive/RTSP 实测待安全组放行后单独执行 |

> **安全提示**：`gb_simulator` 通过 `--password` 命令行参数传入密码**仅限本地测试与验收使用**。在生产环境中，切勿通过命令行参数传递明文密码（可能被同机用户通过 `ps` 或 `/proc/<pid>/cmdline` 读取）；网关配置应写入配置文件并限制文件权限（例如 `chmod 600 gateway.toml`）。

---

## 6. 性能实测（2 核 2 GiB Release）

基于阿里云 2 核 2 GiB ECS（Ubuntu 24.04、`build-release` `-DENABLE_ASAN=OFF`、样本 `640×360@25fps` 含 B 帧约 `4.5 Mbps`、`scripts/bench.sh` 每档持续 60s）实测结果（完整数据与分析见 [docs/BENCHMARK.md](docs/BENCHMARK.md)）：

- **并发吞吐（1 / 4 / 8 / 16 / 32 路）**：
  - `1 路`：CPU `1.0%`，RSS 均值 `6.3 MiB`，RTP 丢包 `0`，聚合吞吐 `4.68 Mbps`
  - `16 路`：CPU `11.0%`，RSS 均值 `20.7 MiB`，RTP 丢包 `0`，聚合吞吐 `74.87 Mbps`
  - `32 路`：CPU `19.4%`，RSS 均值 `34.3 MiB`（峰值 `36.1 MiB`），RTP 丢包 `18 / 835,655`（`0.0022%`），总帧数 `47,377`，聚合吞吐 **`149.12 Mbps`**
- **首帧延迟（10 次采样中位数）**：
  - 冷启动（含 `INVITE/200/ACK` + 首帧出图）：**`44.14 ms`**（范围 `43.97–44.34 ms`）
  - 中途 1-GOP 秒开：**`1.70 ms`**（范围 `1.12–2.63 ms`）

---

## 7. 生产部署与内核调优

- **systemd 服务单元**：
  - 网关服务：[deploy/gb28181-gateway.service](deploy/gb28181-gateway.service)（`Restart=on-failure`、`KillSignal=SIGINT` 优雅停机、`LimitNOFILE=65536`）
  - 演示模拟器（仅演示用）：[deploy/gb-simulator.service](deploy/gb-simulator.service)（通过 `chmod 600` 的 `EnvironmentFile` 传参）
- **内核网络调优**：[deploy/sysctl-tuning.md](deploy/sysctl-tuning.md)（`rmem_max`/`wmem_max` 从默认 `208 KiB` 调至 `16 MiB` 的依据、UDP GOP 突发丢包教训与生效/回滚命令）

### systemd 安装步骤

```bash
# 1. 部署 Release 二进制、前端播放页（web/index.html）与受保护配置文件（chmod 600）
sudo mkdir -p /opt/gb28181-gateway /etc/gb28181-gateway
sudo cp -r build-release web /opt/gb28181-gateway/
sudo cp gateway.toml /etc/gb28181-gateway/gateway.toml
sudo chmod 600 /etc/gb28181-gateway/gateway.toml

# 2. 安装并启用网关服务
sudo cp deploy/gb28181-gateway.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now gb28181-gateway
sudo systemctl status gb28181-gateway
journalctl -u gb28181-gateway -f

# 3.（可选，仅演示环境）配置并启用模拟推流器
sudo tee /etc/gb28181-gateway/simulator.env >/dev/null <<'EOF'
SIM_DEVICE_ID=34020000001320000001
SIM_PASSWORD=change-me
SIM_PS_FILE=/opt/gb28181-gateway/test_v3_h264_pcma.ps
SIM_CHANNELS=2
EOF
sudo chmod 600 /etc/gb28181-gateway/simulator.env
sudo cp deploy/gb-simulator.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now gb-simulator
```
