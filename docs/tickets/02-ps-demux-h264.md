# 02: MPEG-PS 流式解封装与 H.264 AU/AVCC 输出

**What to build:** 实现流式 MPEG-PS 解封装器与 H.264 字节流工具，能够接收任意分片大小（如 1200B RTP 载荷）的 PS 字节流，跳过 `0xBA/0xBB/0xBE` 与音频 PES（`0xC0–0xDF`），解析 `0xBC` PSM 编码映射表与 33 位 90kHz PTS/DTS，通过连续 ES 缓冲与 `first_mb_in_slice == 0` 准确切出完整 H.264 Access Unit（即使起始码 `00 00 00 01` 被拆跨两个 PES），并支持提取纯 SPS/PPS 与转换为 4 字节大端长度前缀的 AVCC 载荷。

**Blocked by:** 01: RTP 接收、端口池与 16 位回绕重排

**Status:** ready-for-agent

- [ ] 通过 MPEG-2 Pack Header（14B）、System Header（15B）及 24B PSM（`0xE0→H.264`, `0xC0→G.711A`）十六进制样本验收（样本 C1）
- [ ] 通过 20B Video PES 样本验收，正确拼出 33 位 `pts_90k = 45000`（`500ms`）并安全忽略音频 PES（`0xC0`）与 H.265 流（样本 C2）
- [ ] 通过跨 PES 起始码撕裂样本验收：前 PES 尾 `00 00` + 后 PES 头 `00 01 41 9A ...` 按任意 7B 小块喂入，完整吐出 2 帧、零截断（样本 C3）
- [ ] `H264Utils` 优先匹配 4B 起始码再匹配 3B 起始码，通过 4-NALU（SPS/PPS/SEI/IDR）样本验收，无幽灵尾 `0x00`，IDR 转 AVCC 字节精确（样本 C4）
- [ ] 可串联工单 01 的 `RtpReorderBuffer` 接收真实乱序 PS 流并输出完整 H.264 帧序列，ASan/UBSan 零错误
