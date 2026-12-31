# 15: v3 样本生成器、模拟器音频循环偏移与全链路 E2E 验收

**What to build:** 新增 `scripts/generate_test_ps_v3.sh`（调用 `ffmpeg` 生成确定性含 B 帧 `libx265`/`libx264` 裸流与 `440Hz` `pcm_alaw`/`pcm_mulaw` 8kHz 单声道音频，再用内嵌 Python 按 GB/T 28181 封装标准 MPEG-2 PS：`0xBA`/`0xBB`/`0xBC(PSM)`/`0xE0`/`0xC0`）；补修 `tools/gb_simulator/ps_rtp_packetizer.cpp` 中的 `OffsetPsPackPesTimestamps()` 使其在循环推流时同步偏移音频 PES（`0xC0..0xDF`）时间戳（保持模拟器纯 PS 透传不感知编码）并补单测；编写带 `trap` 兜底清理的一键验收脚本 `scripts/e2e_v3_verify.sh`，在阿里云（显式 `-j1`/`-j2` 构建、ASan/UBSan）完成 H.265+G.711A 主链路、HTTP-FLV `415` 隔离、H.264+G.711A（默认纯视频 + `?audio=1` + RTSP 双轨）共存、`tshark` 协议核验与 v1/v2 全量回归，并同步更新 `README.md` v3 说明。

**Blocked by:** 13: H.265 RTSP 封包（RFC 7798）与 HTTP-FLV 415 拒绝策略, 14: G.711A/U 音频解包、RTSP 双轨 + 28B RTCP SR 同步与 HTTP-FLV `?audio=1`

**Status:** ready-for-agent

- [ ] `scripts/generate_test_ps_v3.sh` 可复现生成 `h265+pcma`、`h264+pcma`（及可选 `h265+pcmu`）标准国标 PS 文件，含完整 `0xBC` PSM、含 B 帧视频 PES 与 20ms 音频 PES
- [ ] `OffsetPsPackPesTimestamps()` 同步偏移 `0xC0..0xDF` 音频 PES 33 位 PTS/DTS，配固定样本单测验证循环回绕时音画时间戳同步递增
- [ ] `scripts/e2e_v3_verify.sh` 验证 H.265+G.711A 经 TCP Passive 接入并由 RTSP(TCP) 与 RTSP(UDP) 并发拉流：`ffprobe` 识别 `hevc` + `pcm_alaw`（8000Hz mono）、`ffmpeg -v error` 0 错码、音画均解出有效帧且时长差 `<= 250ms`
- [ ] `scripts/e2e_v3_verify.sh` 验证同 H.265 流请求 HTTP-FLV 返回 `415` 且不影响并发 RTSP 拉流；验证 H.264+G.711A 流并发 HTTP-FLV 默认纯视频、HTTP-FLV `?audio=1`（含 `pcm_alaw` 0 错码）与 RTSP 双轨 0 错码
- [ ] `tshark` 核验 RTSP 双 `SETUP`（`trackID=0`/`trackID=1`）、H.265 SDP（`sprop-vps/sps/pps`）、PCMA `PT=8` 与 RTCP SR（`PT=200`）；网关与模拟器 `SIGINT` 退出码 0、ASan/UBSan 0 泄漏、端口 100% 归还
- [ ] 远端（显式 `-j1`/`-j2`）全量 CTest + `e2e_verify.sh`（v1）+ `e2e_v2_verify.sh`（v2）+ `e2e_v3_verify.sh`（v3）全部全绿；`README.md` 更新 v3 能力、HTTP-FLV `415`/`?audio=1` 行为与验收命令
