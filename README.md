# gb28181-gateway (v1)

轻量级 Linux **C++17**、**零第三方库依赖** 的 GB/T 28181 流媒体网关：完成国标设备 SIP 注册鉴权、心跳保活、按需 `INVITE` 点播与空闲 `BYE` 停流，经每流独占动态偶数 UDP 端口池接收 `RTP (MPEG-PS)` 媒体流、16 位回绕乱序重排与流式 PS/H.264 解封装，最终以零拷贝共享 `MediaSource` + 1-GOP 秒开缓存通过 **HTTP-FLV (Chunked)** 实时分发给浏览器（`flv.js`）与 `ffplay`。

---

## 1. 架构与数据流

```text
[国标摄像头 / 自研 gb_simulator]
   ├── SIP/UDP :5060           (REGISTER / 401 Digest MD5 / Keepalive / INVITE / ACK / BYE / CANCEL)
   └── RTP/UDP :10000-20000    (每流独占 1 个偶数端口，PT=96 MPEG-PS 承载 H.264)
            │
            ▼
┌────────────────────────────────────────────────────────────────────────────┐
│               单线程 Linux epoll + timerfd Reactor (C++17, 零依赖)          │
│                                                                            │
│  SipServer ──► DeviceManager (RFC 2617 MD5 鉴权, 90s 心跳超时/注册过期)     │
│      │                                                                     │
│      ▼  (按需 INVITE + Timer A 重传 / 15s 空闲 BYE / Pending 取消 CANCEL)   │
│  StreamManager ──► StreamSession (单流故障唯一隔离单元)                     │
│      │  独占 UDP fd (SO_RCVBUF=4MB) + SSRC 过滤                             │
│      │  + RtpReorderBuffer (64 槽, 65535→0 回绕, 40ms 丢包超时)             │
│      │  + PsDemuxer (0xBA/BB/BC/E0, 33 位 PTS/DTS 展开, 连续 ES AU 切帧)    │
│      │  (10s 无 RTP 静默自动销毁该流，不影响其他通道)                        │
│      ▼                                                                     │
│  MediaSource (shared_ptr<const MediaFrame> 零拷贝 + 最新 SPS/PPS + 1 GOP)   │
│      │  MediaSink 抽象接缝 (v2 可平滑扩展 RTMP / RTSP)                      │
│      ▼                                                                     │
│  HttpServer :8080                                                          │
│   ├── GET /live/<20位DeviceID>.flv  (冷启动 Pending 5s→504; 4MB 断慢客)     │
│   ├── GET /api/streams              (只读设备、活跃流与丢包/重排 JSON)       │
│   └── GET / | /index.html           (flv.js 实时预览页)                     │
└────────────────────────────────────────────────────────────────────────────┘
```

### 核心模块划分

| 模块 | 目录 | 职责 |
| :--- | :--- | :--- |
| `gw_common` | `src/common/` | RFC 1321 MD5、极简 `.toml/.ini` 配置加载 |
| `gw_reactor` | `src/reactor/` | Linux `epoll + timerfd` 单线程事件循环 |
| `gw_rtp` | `src/rtp/` | 偶数端口池（`10000–20000`）、RFC 3550 零拷贝解析、64 槽 16 位回绕重排、非阻塞 UDP 收流 |
| `gw_demux` | `src/demux/` | 流式 MPEG-PS 解封装、33 位 PTS/DTS 回绕展开、连续 ES H.264 AU 切帧、Annex-B ↔ AVCC |
| `gw_sip` | `src/sip/` | SIP 编解码（支持多 `Via` 与紧凑头）、Digest MD5 鉴权、GB SDP (`y=` SSRC)、`DeviceManager`、`SipServer` |
| `gw_media` | `src/media/` | `MediaFrame`、`MediaSource`（1-GOP 缓存 + 中途 SPS/PPS 变更）、`StreamSession`、`StreamManager` |
| `gw_http_flv` | `src/http_flv/` | `FlvMuxer`（含 `TimestampExtended` 与 SI24 CTS）、增量 HTTP 解析与安全路由、`HttpServer`（4MB 慢客断连、写预算、Slowloris 超时） |
| `gw_app` | `src/app/`, `src/main.cpp` | 主程序装配、CLI 参数解析、端口冲突快速退出、`signalfd` `SIGINT`/`SIGTERM` 优雅停机 |
| `gb_simulator` | `tools/gb_simulator/` | 零依赖 GB28181 模拟推流器（Digest MD5、Keepalive、INVITE/ACK/BYE、固定种子乱序/丢包/回绕注入） |

---

## 2. 环境要求与构建运行

### 2.1 编译依赖（零第三方 C/C++ 库）
- Linux（内核支持 `epoll`、`timerfd`、`signalfd`）
- `g++ >= 8`（C++17）与 `cmake >= 3.16`
- 端到端验收脚本额外需要：`ffmpeg`、`ffprobe`、`curl`、`tcpdump`、`tshark`、`python3`、`ss`

### 2.2 编译

```bash
# 默认 Debug 构建开启 -Wall -Wextra -Wpedantic 与 ASan/UBSan
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j

# 生产 Release 构建（关闭 Sanitizer）
cmake -S . -B build-release -DCMAKE_BUILD_TYPE=Release -DENABLE_ASAN=OFF
cmake --build build-release -j
```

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
| `rtp_port_min` / `rtp_port_max` | `10000` / `20000` | 每流独占动态偶数 UDP 端口池范围 |
| `rtp_reorder_window` | `64` | 16 位序列号环形重排窗口槽位数 |
| `rtp_reorder_timeout_ms` | `40` | 缺包最大等待超时（超时跳号防队头阻塞） |
| `invite_timeout_ms` | `5000` | 冷启动点播挂起 `Pending` 超时（超时回 `504` 并回收端口） |
| `upstream_timeout_ms` | `10000` | 活跃流连续无 RTP 静默超时自动销毁 |
| `idle_timeout_ms` | `15000` | 最后观众断开后的空闲回收超时（到期发 `BYE`） |
| `http_port` | `8080` | HTTP-FLV 与 `/api/streams` 监听端口 |
| `slow_client_max_bytes` | `4194304` | 单 HTTP 连接待发缓冲上限（4MB，超限仅断开该慢客） |

---

## 4. 协议链路概览

1. **SIP 注册与保活**：摄像头发送 `REGISTER` → 网关回 `401 Unauthorized`（随机一次性 `nonce`）→ 摄像头按 RFC 2617 计算 Digest MD5（支持无 `qop` 与 `qop=auth`）重发 `REGISTER` → 网关校验通过回 `200 OK`；后续按 `MESSAGE(Keepalive)` 续租，超时离线自动清理其全部活跃流。
2. **按需点播与停流**：首位观众请求 `GET /live/<device_id>.flv` → 网关从 `10000–20000` 取偶数端口并发送国标 `INVITE`（带 `Subject`、`Contact`、SDP `public_ip` 及 10 位十进制 `y=` SSRC，配 Timer A 指数退避重传）→ 收到 `200 OK` 后同步对端 `y=` SSRC 并回复携带 `To tag` 的 `ACK` → 媒体就绪后下发流；所有观众断开 `idle_timeout_ms` 后发送 `BYE`（Pending 期间取消发送 `CANCEL`）并回收端口。
3. **RTP → PS → H.264 → HTTP-FLV**：
   - `RtpUdpReceiver` 过滤 SSRC 并经 `RtpReorderBuffer` 处理 `65535→0` 回绕与乱序；
   - `PsDemuxer` 解析 Pack(`0xBA`)/System(`0xBB`)/PSM(`0xBC`)/Video PES(`0xE0`，含 `PES_packet_length=0`)、展开 33 位 PTS/DTS，并在连续 ES 缓冲上按 `first_mb_in_slice == 0` 切分完整 H.264 Access Unit（忽略音频 PES）；
   - `FlvMuxer` 将 Annex-B 转为 AVCC 封装为 FLV Video Tag（写入 `TimestampExtended` 高 8 位与有符号 24 位 `CompositionTime = PTS - DTS`，完整支持含 B 帧码流），以 HTTP/1.1 Chunked 推送。

---

## 5. 测试与端到端验收

### 5.1 单元测试与固定十六进制样本（17 个 CTest 套件）

```bash
ctest --test-dir build --output-on-failure
```

覆盖范围：RFC 3550 复杂包头与畸形防御（B1–B2）、16 位回绕重排与端口池（B3–B4）、MPEG-PS/PSM/33 位 PTS 回绕/跨 PES 撕裂/Annex-B→AVCC（C1–C4）、MD5/Digest/多 Via/紧凑头/设备状态机（A1–A3）、INVITE/ACK/BYE/CANCEL/GOP 缓存、FLV/CTS/TimestampExtended/Chunked/HTTP 安全路由/慢客隔离（D1–D4）、模拟器分包与 `GatewayApp` 回环集成。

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
