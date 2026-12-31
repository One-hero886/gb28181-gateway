# 13: H.265 RTSP 封包（RFC 7798）与 HTTP-FLV 415 拒绝策略

**What to build:** 新增 `H265RtpPacketizer`（RFC 7798 Single NALU 与 3 字节头 FU `Type=49`，保留 `F/LayerId/TID`，每个 IRAP 前内联 `VPS`/`SPS`/`PPS`，仅 AU 末包 `Marker=1`，90kHz `pts_90k`）；扩展 `BuildRtspSdp` 支持 H.265（`PT=96`、`a=rtpmap:96 H265/90000`、`a=fmtp:96 sprop-vps=...; sprop-sps=...; sprop-pps=...`，不手写 `profile_tier_level` 解析）并在 `RtspSession` 中按 `VideoConfig::video_codec` 分派 H.264/H.265 封包；更新 `HttpServer` 使 H.265 流请求 HTTP-FLV 时（含热流直连与冷启动 `Pending` 识别后）立即返回 `415 Unsupported Media Type` 附 `rtsp://` 播放提示并干净退订（不干扰同流 RTSP 观众）；更新 `web/index.html` 展示 `H.265` 标签与 RTSP 地址提示。

**Blocked by:** 12: PSM 编码识别、H.265 解包与 `MediaSource`/`MediaSink` 多编码接缝

**Status:** ready-for-agent

- [ ] 固定十六进制单测覆盖 `H265RtpPacketizer`：Single NALU（`<=1400B`）、`3000B` 大 NALU 3 片 FU（`fu_hdr[0]=(h0&0x81)|(49<<1)`、`fu_hdr[1]=h1`、`fu_hdr[2]=S|E|FuType`）重组逐字节一致、IRAP 前内联 `VPS`/`SPS`/`PPS`、仅 AU 末包 `Marker=1`、seq 回绕与截断载荷不越界
- [ ] 固定样本单测覆盖 `BuildRtspSdp` H.265：`a=rtpmap:96 H265/90000`、`a=fmtp:96 sprop-vps=<b64>; sprop-sps=<b64>; sprop-pps=<b64>`、`a=control:trackID=0`（H.264 SDP 保持不变）
- [ ] `RtspServer` 进程内回环测试覆盖 H.265 流的 `DESCRIBE`/`SETUP`/`PLAY`/`TEARDOWN`（TCP Interleaved + UDP），验证中途秒开与 4MB 慢客隔离
- [ ] `HttpServer` 测试覆盖 H.265 HTTP-FLV 拒绝：热流与冷启动 `Pending` 识别到 H.265 均立即回 `415 Unsupported Media Type`（带 CORS 与 `rtsp://` 提示）并退订，同流 RTSP 观众零受影响，唯一观众退订后正常进入空闲回收
- [ ] `web/index.html` 读取 `/api/streams` 的 `video_codec`，对 H.265 通道显示 `H.265` 标识与 RTSP 播放地址
- [ ] 远端（`-j1`/`-j2`）全量 CTest 在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
