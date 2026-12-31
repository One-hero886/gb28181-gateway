# 11: v2 模拟器升级（TCP Passive + 多通道 Catalog）与全链路抓包 / ASan 验收

**What to build:** 升级零依赖 `gb_simulator` 支持 TCP Passive 主动连入 RFC 4571 推流（识别 `TCP/RTP/AVP` + `a=setup:passive`，支持粘包/半包边界模式）与 `--channels <N>` 多通道分片 Catalog 应答及多通道按 `call_id` 并发 `INVITE`/`BYE` 推流；编写带 `trap` 兜底清理的一键验收脚本 `scripts/e2e_v2_verify.sh`，完成多通道 Catalog 发现 + TCP Passive 推含 B 帧 `test.ps` + 同通道并发拉 HTTP-FLV / RTSP(TCP) / RTSP(UDP) `ffmpeg -v error` 0 错码 + `tshark`（`sip || rtp || rtsp || http`）逐字段核验 + ASan/UBSan `SIGINT` 0 泄漏验收；同步更新 `README.md` 与阿里云防火墙放行说明（补 TCP `10000–20000` 与 TCP `8554`）。

**Blocked by:** 07: RTP over TCP Passive（RFC 4571）收流与按需接入, 08: Catalog 目录查询、多通道领域模型与通道级点播, 10: RTSP 服务端接入 `MediaSink`（TCP Interleaved + UDP 输出）

**Status:** ready-for-agent

- [ ] `gb_simulator` 支持 `--channels <N>`（默认 `1` 兼容 v1）多包分片 Catalog 应答，并支持多通道并发被独立 `INVITE` / `BYE`（含 UDP 与 TCP Passive 两种收流模式）
- [ ] 一键脚本 `scripts/e2e_v2_verify.sh`（带 `trap` 清理）验证：2 通道 Catalog 自动发现、通道 1 经 TCP Passive 推含 B 帧 `test.ps`、通道 2 经 UDP 并发推流互不干扰
- [ ] 同一通道并发拉取 HTTP-FLV + `ffmpeg -rtsp_transport tcp` + `ffmpeg -rtsp_transport udp`，3 路输出经 `ffmpeg -v error` 全部 **0 错码** 且解码含 B 帧
- [ ] `tshark` 抓包（`sip || rtp || rtsp || http`）核验关键字段：Catalog Query/Response、TCP Passive SDP（`TCP/RTP/AVP` + `a=setup:passive`）、RFC 4571 帧、RTSP `DESCRIBE`/`SETUP`/`PLAY`/`TEARDOWN` 与 HTTP-FLV Chunked
- [ ] 网关与模拟器在 ASan/UBSan 下跑完 v1 + v2 全量 CTest 与 E2E 并 `SIGINT` 优雅退出，0 越界、0 内存泄漏、端口 100% 归还
- [ ] `README.md` 更新 v2 架构、配置项（`rtp_transport`、`rtsp_port=8554`、`catalog_refresh_ms`）、验收命令及阿里云安全组补充放行 `TCP 10000–20000` 与 `TCP 8554` 说明
