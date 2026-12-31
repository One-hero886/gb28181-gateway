# 08: Catalog 目录查询、多通道领域模型与通道级点播

**What to build:** 将 `Device`（SIP 注册/保活父设备）与 `Channel`（20 位可点播通道）拆分为清晰领域模型；`SipServer` 在 `REGISTER 200 OK` 后自动下发 `MESSAGE(Query Catalog)`（带有限重传及可选 `catalog_refresh_ms`）并按 `(device_id, SN)` 合并多包分片 XML（单设备上限 256 通道，忽略非 20 位非法 ID）；`StreamManager`/`StreamSession` 改按 `channel_id` 建流并将 `INVITE`/`BYE`/`CANCEL` 发往父设备 `peer_ip:port`，自动兼容 v1 无 Catalog 单通道设备、拒播 `Status=OFF` 通道（`404`）并在父设备离线或顶替时联动销毁全部子通道流；同步扩展 `GET /api/streams` 与 `web/index.html` 通道播放列表。

**Blocked by:** None (can start immediately; independent of 07)

**Status:** ready-for-agent

- [ ] 固定 XML 样本单测覆盖多包分片 Catalog（`SumNum=3`：`Num=2` + `Num=1`）、`ON`/`OFF` 状态解析、非法非 20 位 `DeviceID` 忽略与单设备 256 通道上限保护
- [ ] `SipServer` 在设备注册成功后自动发送 `Catalog` 查询（UDP 丢包有限重传，收到应答即停），收到分片 `MESSAGE(Catalog)` 回 `200 OK` 并原子更新 `DeviceManager` 通道表
- [ ] 多通道回环测试验证：同一父设备下 2 个通道可并发点播独立分配端口与流会话；`Status=OFF` 通道返回 `404` 不发 `INVITE`；父设备离线/注销/顶替一次性销毁其全部子通道流并归还端口
- [ ] 无 Catalog 响应的 v1 单通道设备按 `/live/<device_id>.flv` 点播 100% 向下兼容
- [ ] `GET /api/streams` 输出 `devices[].channels[]` 与 `streams[].channel_id`，`web/index.html` 展示通道列表并支持一键播放（无 `innerHTML` XSS）
- [ ] 全量 CTest 在 Debug + ASan/UBSan 下 0 告警、0 泄漏通过
