# gb28181-gateway v3 规格说明（SPEC-v3）

> 基于 [CONTEXT.md](../CONTEXT.md)、[GLOSSARY.md](../GLOSSARY.md)、[AGENTS.md](../AGENTS.md) 及 [ADR 0001–0009](./adr/) 综合生成。  
> 约束基线：`Ponytail lite` · Linux C++17 · 零第三方依赖 · 单线程 `epoll` Reactor · 每流状态隔离 · 固定十六进制/文本样本与抓包验证 · 远端构建严禁无上限 `-j`（显式 `-j1`/`-j2`）。

---

## Problem Statement

v2 已交付 RTP over TCP Passive、Catalog 多通道与 RTSP 输出，但仍局限在 **H.264 纯视频**，在对接真实国标安防摄像头时存在两类核心缺口：
1. **H.265（HEVC）摄像头无法接入**：当前主流 1080p/4K 国标摄像头默认开启 H.265 省带宽，v2 的 `PsDemuxer` 会丢弃 `0x24`（H.265）视频流，`RtspServer` 也只支持 RFC 6184 H.264；
2. **现场拾音/对讲通道无声**：大量国标摄像头在 PS 流中复用 G.711A（`0x90`）或 G.711U（`0x91`）音频 PES，v2 直接忽略 `0xC0..0xDF` 音频包，无法向 RTSP 客户端输出音画同步的双轨流。

需要一个保持单线程零依赖轻量化优势的 **v3** 演进版本，补齐 **PSM 编码识别 + H.265 解包与 RFC 7798 RTSP 输出 + G.711A/U 双轨 RTSP（含 RTCP SR 音画同步）**，同时明确 HTTP-FLV 对 H.265 的拒绝策略（`415`）与对 H.264+G.711 的浏览器兼容策略（默认纯视频，`?audio=1` 透传 FLV G.711 Tag）。

---

## Solution

在 v2 核心接缝上做最小正交扩展，不引入任何第三方库、不破坏既有 v1/v2 行为：
- **编码识别与解封装层（`demux` + `media`）**：
  - 以 MPEG-PS **PSM（`0xBC`）** 为唯一编码事实来源（`0x1B`=H.264、`0x24`=H.265、`0x90`=G.711A、`0x91`=G.711U）；无 PSM 时视频 `0xE0..0xEF` 默认回退 H.264，音频忽略；
  - 新增 `h265_utils.h` 实现 2 字节 NAL 头解析、VPS(`32`)/SPS(`33`)/PPS(`34`) 提取、IRAP(`16..21`) 关键帧判定与 `first_slice_segment_in_pic_flag`（`(nalu[2] & 0x80) != 0`）AU 切帧；
  - 扩展 `PsDemuxer` 解析音频 PES（`0xC0..0xDF`）并统一按 **20ms（160 字节）** 切帧输出 `AudioFrame`（90kHz 展开 PTS）；
  - 扩展 `MediaFrame`/`MediaSource`/`MediaSink` 引入 `VideoCodec`、`AudioCodec`、`VideoConfig{video_codec, audio_codec, vps, sps, pps}` 与默认空实现的 `OnAudioFrame`；`/api/streams` 新增 `video_codec` 与 `audio_codec`。
- **RTSP 输出层（`rtsp`）**：
  - 新增 `H265RtpPacketizer`（RFC 7798 Single NALU + 3 字节头 FU `Type=49` + IRAP 前内联 VPS/SPS/PPS，PT=96，`a=rtpmap:96 H265/90000` + `sprop-vps/sprop-sps/sprop-pps`）；
  - 新增 `G711RtpPacketizer`（PCMA PT=8 / PCMU PT=0，8000 Hz 时钟 `pts_90k * 8000 / 90000`）与 `BuildRtcpSr`（28 字节 RFC 3550 Sender Report）；
  - 升级 `RtspSdp` 与 `RtspSession` 支持可选双 Track（`trackID=0` 视频、`trackID=1` 音频；纯视频流保持单轨兼容 v2），TCP Interleaved（如 `0-1`/`2-3`）与 UDP 双独立 socket 均支持，开播首包及每 5s 发 RTCP SR 对齐音画。
- **HTTP-FLV 输出层（`http_flv` + `web`）**：
  - 对 H.265 流明确返回 **`415 Unsupported Media Type`** 并附 `rtsp://` 提示（不做 Enhanced FLV），冷启动 `Pending` 一旦识别为 H.265 立即回 `415` 并退订；`web/index.html` 展示 `H.265` 标签与 RTSP 播放地址；
  - 对 H.264+G.711 流默认保持纯视频（`hasAudio=0`，保护浏览器 `flv.js`），当 URL 带 `?audio=1` 且流含音频时发 `hasAudio=1` FLV 头并透传 `SoundFormat=7`（PCMA，`0x72`）/ `SoundFormat=8`（PCMU，`0x82`）音频 Tag。
- **样本与验收工具（`scripts` + `tools/gb_simulator`）**：
  - 新增 `scripts/generate_test_ps_v3.sh`（`ffmpeg` + 内嵌 Python 封装标准国标 PS `0xBA/0xBB/0xBC/0xE0/0xC0`），支持生成 H.265+G.711A、H.264+G.711A、H.265+G.711U 确定性样本；
  - `gb_simulator` 保持纯 PS 透传，仅补修 `OffsetPsPackPesTimestamps()` 同步偏移音频 PES (`0xC0..0xDF`) 时间戳防止循环播放音频时间回跳；
  - 新增 `scripts/e2e_v3_verify.sh` 完成全链路解码、音画时长对齐、HTTP-FLV `415`/`?audio=1`、`tshark` 协议核验与 ASan 零泄漏验收。

---

## User Stories

### 编码识别与 H.265 解封装
1. 作为国标 H.265 摄像头，我希望网关从 MPEG-PS PSM（`0xBC`）读取 `stream_type = 0x24` 自动识别 H.265，无需任何额外配置即可完成解封装。
2. 作为现有 v1/v2 H.264 摄像头（含不发 PSM 的 FFmpeg `-f vob` 样本），我希望继续默认按 H.264 正常解封装与播放，不产生任何回归。
3. 作为网关，我希望在 H.265 流收齐 `VPS(32)`、`SPS(33)`、`PPS(34)` 且到达首个 IRAP 关键帧（`16..21`，含 `IDR_W_RADL=19`、`IDR_N_LP=20`、`CRA_NUT=21`）后才将流置为 `ready_`，且多 slice 帧依靠 `first_slice_segment_in_pic_flag` 准确切帧不花屏。
4. 作为运维/开发者，我希望在 `GET /api/streams` 的 `streams[]` 中直接看到每条流的 `video_codec`（`"h264" | "h265"`）与 `audio_codec`（`"none" | "pcma" | "pcmu"`）。

### H.265 RTSP 输出与 HTTP-FLV 415 策略
5. 作为 `ffplay`/VLC 用户，我希望通过 `rtsp://<host>:8554/live/<channel_id>` 拉取 H.265 国标流，网关在 `DESCRIBE` 返回 `a=rtpmap:96 H265/90000` 与 `a=fmtp:96 sprop-vps=...; sprop-sps=...; sprop-pps=...`，按 RFC 7798 Single NALU / 3 字节头 FU（`Type=49`）分片并在 IRAP 前内联 `VPS`/`SPS`/`PPS`，实现 TCP 与 UDP 双模式 0 错码播放。
6. 作为 HTTP-FLV 客户端或浏览器用户，当我误对 H.265 通道发起 `GET /live/<channel_id>.flv` 时，我希望网关明确返回 `415 Unsupported Media Type` 并提示改用 `rtsp://...`，而不是卡死、黑屏或破坏同流正在观看的 RTSP 观众；若我是冷启动唯一观众，退订后端口能正常回收。
7. 作为 Web 播放页用户，我希望在 `web/index.html` 上看到 H.265 通道的 `H.265` 标识与 RTSP 播放地址，避免盲目点击 `flv.js` 播放失败。

### G.711 音频、RTSP 双 Track 与 HTTP-FLV `?audio=1`
8. 作为带音频的国标摄像头（PCMA `0x90` 或 PCMU `0x91`），我希望网关把任意尺寸的音频 PES（`0xC0..0xDF`）规范化为标准 20ms（160 字节）8kHz 单声道帧，并在 33 位 PTS 回绕时保持单调递增。
9. 作为 RTSP 观众，当流含音频时，我希望 `DESCRIBE` 返回双轨 SDP（`trackID=0` 视频 + `trackID=1` `PCMA/8000` 或 `PCMU/8000`），允许我 `SETUP` 单轨或双轨（TCP Interleaved `0-1`/`2-3` 或 UDP 双端口），并通过同源 90kHz 锚定时间戳与 28 字节 RTCP SR 实现稳定音画同步（`ffprobe` 音画时长差 `<= 250ms`）。
10. 作为纯视频流观众，我希望 `DESCRIBE` 保持单轨 `trackID=0` SDP，完全兼容 v2。
11. 作为浏览器的 `flv.js` 用户，当我播放 H.264 + G.711 摄像头时，我希望默认 HTTP-FLV 保持纯视频（`hasAudio=0`）不因 G.711 导致 `flv.js` 报错；作为 `ffplay` 调试者，我希望加上 `?audio=1` 即可拉到含 FLV `SoundFormat=7/8` 音频 Tag 的音视频 FLV 流。

---

## Implementation Decisions

### 1. 模块演进与接口定义

| 模块 | v3 变更摘要 | 隔离与约束 |
| :--- | :--- | :--- |
| **`demux`** | `PsCodecType` 补齐 `G711U = 0x91`；新增 `src/demux/h265_utils.h`（2B NAL 头、VPS/SPS/PPS、IRAP `16..21`、`AnnexBToHvcc`、`IsH265FirstSlice`）；`PsDemuxer` 支持 H.265 AU 切帧（按 `stream_map_` 分派）及音频 PES (`0xC0..0xDF`) 20ms/160B 切帧回调 `AudioFrameCallback`（独立 33 位 PTS 展开、16MB 缓冲上限） | 无 PSM 时视频回退 H.264、音频忽略；单流状态全在 `PsDemuxer` 实例内 |
| **`media`** | `media_frame.h` 新增 `VideoCodec`、`AudioCodec`、`VideoConfig`、`AudioFrame`/`AudioFramePtr`；`MediaFrame` 新增 `VideoCodec codec{VideoCodec::H264}`；`MediaSink` 新增 `OnVideoConfig(const VideoConfig&)` 与默认空实现 `OnAudioFrame(const AudioFramePtr&) {}`（保留向后兼容过渡或统一升级两处生产 Sink）；`MediaSource` 支持 H.265（需 VPS+SPS+PPS+IRAP 才 `ready_`）与实时转发 `PushAudioFrame`（音频不占 2MB 视频 GOP 缓存）；`StreamSession`/`StreamManager` 在 `StreamInfo` 暴露 `video_codec` / `audio_codec` | 零拷贝共享 `MediaFramePtr` / `AudioFramePtr` |
| **`rtsp`** | 新增 `H265RtpPacketizer`（RFC 7798 Single NALU / FU `Type=49` / 内联 VPS+SPS+PPS）；新增 `G711RtpPacketizer`（PT=8/0, 8kHz, `pts_90k * 8 / 90`）与 `BuildRtcpSr`（28 字节 RFC 3550 SR）；扩展 `BuildRtspSdp` 支持 `VideoConfig`（H.264/H.265 + 可选 `trackID=1` PCMA/PCMU）；升级 `RtspSession` 支持双轨 `SETUP`（TCP Interleaved + UDP 双独立 socket）、`RTP-Info` 双轨及首包+每 5s 发送 RTCP SR | 纯视频流保持单轨 `trackID=0`；TCP 4MB 背压涵盖音视频+RTCP 总缓冲 |
| **`http_flv` + `web`** | `RouteHttpRequest` 解析可选 `?audio=1`；`FlvMuxer` 新增 `BuildFlvHeader(bool has_audio)` 与 `BuildG711AudioTag(AudioCodec, uint32_t dts_ms, payload)`（SoundFormat `7`→`0x72` / `8`→`0x82`）；`HttpFlvSession` 在 `OnVideoConfig` 收到 `VideoCodec::H265` 时立即回 `415 Unsupported Media Type`（正文含 `rtsp://` 地址提示）并退订；`BuildStreamsJson` 输出 `video_codec`/`audio_codec`；`web/index.html` 显示 `H.265` 标识与 RTSP 地址 | H.264 默认 `has_audio=false` 不破坏 `flv.js` |
| **`tools/gb_simulator` + `scripts`** | `OffsetPsPackPesTimestamps()` 扩展覆盖 `0xC0..0xDF` 音频 PES；新增 `scripts/generate_test_ps_v3.sh`（ffmpeg + Python 封装标准国标 PS）与 `scripts/e2e_v3_verify.sh` | 模拟器保持纯 PS 透传，不感知编码 |

### 2. 关键协议字节格式契约

- **H.265 NAL 头与 AU 切帧（ISO/IEC 23008-2）**：
  - 2 字节 NAL 头：`nal_unit_type = (b0 >> 1) & 0x3F`（跳过 `< 2` 字节畸形 NALU）。
  - 参数集：`VPS = 32`、`SPS = 33`、`PPS = 34`；`AUD = 35`（剥离）；`PREFIX_SEI = 39`、`SUFFIX_SEI = 40`。
  - IRAP 关键帧：`16 <= nal_unit_type <= 21`（含 `BLA 16..18`、`IDR_W_RADL = 19`、`IDR_N_LP = 20`、`CRA_NUT = 21`）。
  - AU 边界：在已见 VCL（`0..31`）后，遇 `AUD(35)/VPS(32)/SPS(33)/PPS(34)/PREFIX_SEI(39)` 或 VCL 且 `nalu_len >= 3 && (nalu[2] & 0x80) != 0`（`first_slice_segment_in_pic_flag == 1`）时切出前一个 AU。
- **RFC 7798 H.265 RTP FU 分片（`> max_rtp_payload_size`）**：
  - 原 2 字节 NALU 头 `(h0, h1)`，`orig_type = (h0 >> 1) & 0x3F`，载荷从 `nalu + 2` 起切分；
  - 3 字节 FU 封装头：
    - `fu_hdr[0] = (h0 & 0x81) | (49 << 1)`（保留 `F` 位与 `LayerId` 高位，Type 置 `49`）
    - `fu_hdr[1] = h1`（保留 `LayerId` 低位与 `TID`）
    - `fu_hdr[2] = (is_first ? 0x80 : 0) | (is_last ? 0x40 : 0) | orig_type`
  - 仅整个 AU 的最后一个 RTP 包置 `Marker = 1`；每个 IRAP 前依次内联发送 `VPS`、`SPS`、`PPS` 单 NALU 包（`Marker = 0`）。
- **H.265 + G.711 RTSP SDP**：
  ```sdp
  m=video 0 RTP/AVP 96
  a=rtpmap:96 H265/90000
  a=fmtp:96 sprop-vps=<b64>; sprop-sps=<b64>; sprop-pps=<b64>
  a=control:trackID=0
  m=audio 0 RTP/AVP 8
  a=rtpmap:8 PCMA/8000
  a=control:trackID=1
  ```
  （G.711U 为 `m=audio 0 RTP/AVP 0` + `a=rtpmap:0 PCMU/8000`；纯视频流不输出 `m=audio` 段。）
- **RTCP Sender Report（RFC 3550 §6.4.1，固定 28 字节）**：
  - Byte 0: `0x80`（V=2, P=0, RC=0）；Byte 1: `0xC8`（PT=200）；Bytes 2–3: `0x0006`（长度 6 words = 28B）；
  - Bytes 4–7: `SSRC`；Bytes 8–15: 64-bit NTP timestamp（Unix 秒 + `2208988800`，低 32 位为微秒换算的小数部分）；
  - Bytes 16–19: 对应当前时刻的 32-bit `RTP timestamp`（视频 90kHz / 音频 8kHz，使用同源 90kHz 锚点计算）；
  - Bytes 20–23: `sender's packet count`；Bytes 24–27: `sender's octet count`。
  - 发送时机：每轨首帧发出后立即发 1 个 SR，此后每 `5s` 发 1 个 SR（经各自奇号 RTCP 通道：TCP Interleaved `$1`/`$3` 或 UDP `client_port + 1`）。
- **HTTP-FLV G.711 Audio Tag（仅 `?audio=1` 启用）**：
  - FLV Header Byte 4：`0x05`（`hasVideo=1, hasAudio=1`）；默认仍为 `0x01`（纯视频）。
  - Audio Tag Header（11B Tag Header，`TagType=8`）+ 1B Sound Header：`0x72`（PCMA：`SoundFormat=7, Rate=0, Size=1(16-bit), Type=0(mono)`）或 `0x82`（PCMU：`SoundFormat=8`）+ 160B G.711 载荷 + 4B `PrevTagSize`；时间戳与视频共用 `FlvTimestampNormalizer` 基准 `base_dts_ms_`。

### 3. API 演进
- `GET /live/<channel_id>.flv[?transport=tcp|udp][&audio=1]`
  - H.265 流：返回 `HTTP/1.1 415 Unsupported Media Type`，`Content-Type: text/plain`，含 CORS 头与 `rtsp://<public_ip>:<rtsp_port>/live/<channel_id>` 提示。
- `GET /api/streams`：在 `streams[]` 每条记录新增 `"video_codec":"h264"|"h265"|"unknown"` 与 `"audio_codec":"none"|"pcma"|"pcmu"`，保留全部 v1/v2 既有字段。

---

## Testing Decisions

### 1. 接缝 1 — 纯协议固定十六进制/文本样本单测（Debug + ASan/UBSan）
- **F1（PSM 编码识别 & H.265 解包）**：
  - 含 `0xBC` PSM（`0x24`+`0x90` / `0x1B`+`0x91`）与无 PSM（默认 H.264、忽略音频）样本；
  - 固定 H.265 Annex-B 样本：`VPS(0x40 0x01...)`、`SPS(0x42 0x01...)`、`PPS(0x44 0x01...)`、`IDR_W_RADL(0x26 0x01 0x80...)`、`CRA_NUT(0x2A 0x01 0x80...)`、多 slice（首片 `b2=0x80` + 续片 `b2=0x00` 不误切）→ 精确提取参数集、识别 IRAP 并输出长度前缀载荷；
  - 缺 `VPS` 时即使到 `IDR` 也不置 `ready_`；中途 `VPS/SPS/PPS` 变更触发新 `OnVideoConfig` 并刷新 GOP 缓存。
- **F2（RFC 7798 H.265 RTP & SDP）**：
  - 小 NALU（`<=1400B`）→ Single NALU；
  - `3000B` H.265 `IDR_W_RADL` NALU（`h0=0x26, h1=0x01`）按 `MTU=1400` → 3 片 FU：`fu_hdr[0]=(0x26&0x81)|(49<<1)=0x62`、`fu_hdr[1]=0x01`、首片 `fu_hdr[2]=0x93`（`S=1,E=0,Type=19`）`M=0`、中片 `0x13` `M=0`、末片 `0x53`（`E=1`）`M=1`，重组后与原 NALU 逐字节一致；
  - `BuildRtspSdp` 验证 `H265/90000` 与 `sprop-vps`/`sprop-sps`/`sprop-pps`；双轨验证 `m=audio 0 RTP/AVP 8` / `PCMA/8000` 与 `0` / `PCMU/8000`；纯视频无 `m=audio`。
- **F3（G.711 20ms 切帧、RTP & 28B RTCP SR）**：
  - 音频 PES 粘包（480B → 3×160B，PTS 递增 `+1800`）与拆包（100B+220B → 2×160B）及 33 位 PTS 跨 `2^33` 回绕单调递增；
  - `G711RtpPacketizer` 验证 PT=8/0、8kHz 时间戳映射（`pts_90k=90000` → `rtp_ts=8000`）、每包 160B；
  - `BuildRtcpSr` 验证固定 28 字节十六进制布局（`0x80 0xC8 0x00 0x06` + SSRC + NTP + RTP ts + counts）。
- **F4（HTTP-FLV `415` 与 `?audio=1` G.711 Tag）**：
  - H.265 流请求 HTTP-FLV（含冷启动 Pending 与热流直连）→ 立即回 `415` 且退订，不干扰同流 RTSP Sink；
  - H.264+G.711A 流默认请求返回 `0x01` 纯视频 FLV 头（不发音频 Tag）；带 `?audio=1` 返回 `0x05` FLV 头并含 `TagType=8` + `0x72` 音频 Tag（PCMU 为 `0x82`）。

### 2. 接缝 2 — 端到端集成与全量回归（`scripts/e2e_v3_verify.sh`，ASan/UBSan）
- **场景 1（H.265 + G.711A 主链路）**：`generate_test_ps_v3.sh` 生成 H.265（含 B 帧）+ G.711A 样本 → `gb_simulator` 经 TCP Passive 接入 → RTSP(TCP) 与 RTSP(UDP) 并发拉流：
  - `ffprobe` 识别 `codec_name=hevc` 与 `codec_name=pcm_alaw`（`sample_rate=8000`, `channels=1`）；
  - `ffmpeg -v error` 完整解码到 `null` **0 错码**；视频与音频均解出有效帧且音画时长差 `<= 250ms`；
  - 同流请求 HTTP-FLV → 验证 `HTTP 415` 且正在运行的 RTSP 拉流 0 中断。
- **场景 2（H.264 + G.711A 共存链路）**：同流并发 HTTP-FLV 默认（纯视频 0 错码）、HTTP-FLV `?audio=1`（`ffprobe` 见 `h264`+`pcm_alaw` 0 错码）、RTSP 双轨（0 错码）。
- **抓包与零泄漏**：`tshark` 核验 RTSP 双 `SETUP`（`trackID=0`/`trackID=1`）、RTCP SR（`rtcp.pt == 200`）、H.265 SDP 与 PCMA `PT=8`；网关与模拟器 `SIGINT` 退出码 0、ASan/UBSan 0 泄漏、端口池 0 残留。
- **回归门槛**：全部 v1/v2 28 套 CTest + `scripts/e2e_verify.sh` + `scripts/e2e_v2_verify.sh` 100% 全绿。

---

## Out of Scope

以下内容明确不在 v3 范围（留 v4+）：
- Enhanced FLV（`hvc1`/`hvcC`）与浏览器软解 WASM 播放器；
- AAC 音频解封装或 G.711 → AAC 转码（坚持零第三方依赖）；
- H.265 SDP 可选的 `profile-space`/`profile-id`/`tier-flag`/`level-id` 比特流解析；
- 多音轨切换、双向语音对讲（GB/T 28181 Broadcast/Invite Talk）；
- SIP over TCP、RTP over TCP Active、RTMP/HLS/WebRTC、历史回放 `Playback`、录像存储。

---

## Further Notes

- **远端构建硬约束**：阿里云 ECS（2 核 1.6 GiB RAM，0 Swap）执行所有 `cmake --build` 命令**必须显式指定 `-j1` 或 `-j2`**，严禁使用无数字的 `-j`。
- 若将 v3 部署至公网演示，建议保留 1 路 H.264 通道供 Web `flv.js` 直接播放，另 1 路 H.265+G.711A 通道供 RTSP 演示与 Web 页面 `H.265` 提示验证。
