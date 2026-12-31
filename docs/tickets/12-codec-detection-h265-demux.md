# 12: PSM 编码识别、H.265 解包与 `MediaSource`/`MediaSink` 多编码接缝

**What to build:** 以 MPEG-PS PSM（`0xBC`）为唯一编码事实来源补齐 `PsCodecType`（`0x1B`=H.264、`0x24`=H.265、`0x90`=G.711A、`0x91`=G.711U；无 PSM 时视频默认回退 H.264、音频忽略）；新增 `src/demux/h265_utils.h` 实现 H.265 2 字节 NAL 头解析、VPS(`32`)/SPS(`33`)/PPS(`34`) 提取、IRAP（`16..21`，含 `IDR_W_RADL=19`/`IDR_N_LP=20`/`CRA_NUT=21`）关键帧判定与 `first_slice_segment_in_pic_flag`（`(nalu[2] & 0x80) != 0`）AU 切帧；扩展 `PsDemuxer` 按活跃视频流编码分派 H.264/H.265 切帧；升级 `MediaFrame`/`MediaSource`/`MediaSink` 引入 `VideoCodec`、`AudioCodec`、`VideoConfig{video_codec, audio_codec, vps, sps, pps}` 与默认空实现 `OnAudioFrame`，并在 `/api/streams` 暴露 `video_codec` 与 `audio_codec` 字段。

**Blocked by:** None (can start immediately; builds on v2 tickets 07–11)

**Status:** ready-for-agent

- [ ] `PsDemuxer` 正确解析 PSM `0x1B`/`0x24`/`0x90`/`0x91` 并暴露检测到的视频/音频编码；无 PSM 时视频回退 H.264（兼容 v1/FFmpeg `-f vob`），音频忽略不猜测
- [ ] 固定十六进制单测覆盖 `h265_utils.h`：2 字节 NAL 头解析、VPS/SPS/PPS 提取、AUD(`35`) 剥离、IRAP（`16..21`）关键帧判定、4 字节大端长度前缀输出及多 slice（首片 `b2&0x80!=0`、续片 `b2&0x80==0`）不误切
- [ ] `PsDemuxer` H.265 流式解封装覆盖：PES 粘包/跨 PES 分片、`PES_packet_length=0`、33 位 PTS/DTS 展开与回绕、16MB 缓冲上限重同步
- [ ] `MediaSource` 支持 `VideoConfig`：H.265 必须收齐 `VPS`+`SPS`+`PPS` 且到达首个 IRAP 才 `ready_`（缺 `VPS` 不就绪）；中途参数集变更重新下发 `OnVideoConfig` 并刷新有界 1-GOP 缓存；`MediaSink::OnAudioFrame` 提供默认空实现不破坏现有单测
- [ ] `GET /api/streams` 的 `streams[]` 新增 `video_codec` 与 `audio_codec` 字段，保留全部 v1/v2 字段与兼容行为
- [ ] 远端（`-j1`/`-j2`）全量 CTest（含既有 28 套及新增 H.265/PSM 单测）在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
