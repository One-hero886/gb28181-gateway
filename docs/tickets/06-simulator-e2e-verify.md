# 06: GB28181 模拟推流器与端到端抓包 / ASan 验收

**What to build:** 实现独立零第三方依赖的 GB/T 28181 模拟推流器（`gb_simulator`），完整模拟真实国标设备执行 SIP `REGISTER → 401 MD5 → 200 OK`、周期 `Keepalive`、响应 `INVITE → 200 OK`、收 `ACK` 后读取 `.ps` 推送 `PT=96` RTP 流（支持 `--start-seq 65520`、`--reorder 15`、`--loss`、模拟断流）并在收到 `BYE` 后优雅停流；编写端到端自动化验收脚本并完成 Wireshark（`sip || rtp || http`）逐包核验与 ASan/UBSan 零泄漏退场验收。

**Blocked by:** 05: HTTP-FLV Chunked 输出、4MB 背压隔离与观测页

**Status:** ready-for-agent

- [ ] `gb_simulator` 成功完成带 Digest MD5 鉴权的注册、保活、按需 `INVITE` 推流与 `BYE` 停流闭环
- [ ] 端到端正常与弱网乱序验收：`start_seq=65520` + `15%` 乱序推流，双 HTTP 客户端一先一后拉取 `/live/<device_id>.flv`（验证冷启动出图与中途 1-GOP 秒开），录得 FLV 经 `ffmpeg -v error -f flv -i - -f null -` **0 错码**
- [ ] 端到端故障矩阵全部通过：离线设备 `404`；模拟器拒发 RTP `504` 且端口归还；慢客户端超 `4MB` 断连不波及正常客户端；模拟器停推 RTP `10s`（测试缩短）自动清理流；全部观众断开 `15s`（测试缩短）收到 `BYE` 且端口池空闲数恢复 100%
- [ ] Wireshark 过滤 `sip || rtp || http` 抓包核对关键字段（MD5 鉴权、SDP `public_ip` 与 `y=` SSRC、ACK `To tag`、RTP 65535→0 回绕、HTTP-FLV Chunked）全部符合规范
- [ ] 网关与模拟器在 `-fsanitize=address,undefined` 构建下跑完全部场景并 `SIGINT` 优雅退出，0 越界、0 内存泄漏
