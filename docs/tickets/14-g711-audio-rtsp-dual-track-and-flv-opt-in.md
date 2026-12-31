# 14: G.711A/U 音频解包、RTSP 双轨 + 28B RTCP SR 同步与 HTTP-FLV `?audio=1`

**What to build:** 扩展 `PsDemuxer` 解析音频 PES（`0xC0..0xDF`，按 PSM `0x90`=PCMA / `0x91`=PCMU）并统一按 20ms（160 字节）切帧输出 90kHz 展开时间戳的 `AudioFrame`（含 33 位 PTS 回绕处理），接入 `StreamSession` → `MediaSource::PushAudioFrame` → `MediaSink::OnAudioFrame`（实时转发不占视频 GOP 缓存）；新增 `G711RtpPacketizer`（PT=8/0，8kHz 时钟 `pts_90k * 8000 / 90000`）与 `BuildRtcpSr`（28 字节 RFC 3550 Sender Report）；升级 `BuildRtspSdp` 与 `RtspSession` 支持可选双 Track（`trackID=0` 视频、`trackID=1` 音频；纯视频流保持单轨兼容 v2），支持单/双轨 `SETUP`（TCP Interleaved `0-1`/`2-3` 与 UDP 双独立 socket）、双轨 `RTP-Info` 及每轨首包 + 每 5s 发送 RTCP SR；扩展 `FlvMuxer` 与 `HttpServer`：HTTP-FLV 默认保持纯视频（`hasAudio=0` 保护 `flv.js`），请求 `?audio=1` 且流含音频时发送 `hasAudio=1` FLV 头并透传 `SoundFormat=7`（`0x72`）/ `SoundFormat=8`（`0x82`）音频 Tag。

**Blocked by:** 12: PSM 编码识别、H.265 解包与 `MediaSource`/`MediaSink` 多编码接缝, 13: H.265 RTSP 封包（RFC 7798）与 HTTP-FLV 415 拒绝策略

**Status:** ready-for-agent

- [ ] 固定样本单测覆盖 `PsDemuxer` 音频 PES：PCMA（`0x90`）与 PCMU（`0x91`）粘包（480B → 3×160B，PTS `+1800`）与拆包（100B+220B → 2×160B）、33 位 PTS 回绕单调递增、无 PSM 时忽略音频
- [ ] 固定十六进制单测覆盖 `G711RtpPacketizer`（PT=8/0、160B/包、90kHz→8kHz 时钟换算）与 `BuildRtcpSr`（28 字节 `0x80 0xC8 0x00 0x06` + SSRC + NTP + RTP ts + 包/字节计数）
- [ ] `BuildRtspSdp` 单测覆盖双轨 SDP（H.264/H.265 + `PCMA/8000` / `PCMU/8000` `trackID=1`）以及纯视频流保持单轨 `trackID=0` 不回退
- [ ] `RtspServer` 进程内测试覆盖双轨 `SETUP`/`PLAY`/`TEARDOWN`（TCP Interleaved 双通道与 UDP 双独立端口）、客户端仅 `SETUP` 单视频轨兼容、首包与周期 RTCP SR 发送及 4MB 慢客/UDP 超时清理无残留
- [ ] `FlvMuxer` 与 `HttpServer` 测试覆盖：H.264+G.711 流默认输出 `0x01` 纯视频 FLV（不写音频 Tag）；带 `?audio=1` 输出 `0x05` FLV 头并含正确 `TagType=8` + `0x72`/`0x82` 音频 Tag 与同源时间戳
- [ ] 远端（`-j1`/`-j2`）全量 CTest 在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
