# 09: RTSP 协议栈与 RFC 6184 H.264 零拷贝封包

**What to build:** 将 `PsDemuxer` 已解析的原始 90kHz `pts_90k`/`dts_90k` 透传进 `MediaFrame`；构建零第三方依赖的 `gw_rtsp` 核心协议编解码层，包括增量 RTSP/1.0 请求解析与响应构建（含 `CSeq`/`Session`/`Transport` 解析）、无依赖 Base64 编码与含 `sprop-parameter-sets`/`profile-level-id`/`control:trackID=0` 的 RTSP SDP 生成、直接遍历 `MediaFrame::avcc_payload` 的 RFC 6184 H.264 零拷贝打包器（Single NALU / FU-A 分片、IDR 前内联 SPS/PPS、帧末 `Marker=1`、90kHz `pts_90k`）及 RFC 2326 TCP Interleaved `$` 帧封装。

**Blocked by:** None (can start immediately; pure codec/packetizer library)

**Status:** ready-for-agent

- [ ] `MediaFrame` 透传 90kHz `pts_90k` / `dts_90k`，不破坏任何 v1 HTTP-FLV 与单测行为
- [ ] 固定样本单测覆盖 Base64（`67 42 C0 1F` → `Z0LAHw==`、`68 CB 80 CC B2` → `aMuAzLI=`）与 RTSP SDP（`profile-level-id=42C01F`、`sprop-parameter-sets=Z0LAHw==,aMuAzLI=`）
- [ ] 固定样本单测覆盖增量 RTSP 请求解析（半包、超长头、路径穿越防御、合法 `OPTIONS/DESCRIBE/SETUP/PLAY/TEARDOWN/GET_PARAMETER` 与 `Transport` TCP/UDP 解析）
- [ ] 固定十六进制单测覆盖 RFC 6184 Single NALU、3000B 大 NALU FU-A 首/中/末三片分片重组一致、IDR 前内联 SPS/PPS、帧末 `Marker=1`、含 B 帧 `pts_90k` 时间戳与 `$` Interleaved 4 字节帧头
- [ ] 全量 CTest 在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
