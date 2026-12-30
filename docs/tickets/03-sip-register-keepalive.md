# 03: SIP UDP 5060 设备注册、Digest MD5 鉴权与心跳保活

**What to build:** 实现极简 `.toml/.ini` 配置加载、标准 RFC 1321 MD5、SIP/UDP `5060` 报文解析与构造，以及 `DeviceManager` 设备在线管理：支持国标摄像头完成 `REGISTER → 401 (realm/nonce) → Digest MD5 → 200 OK` 鉴权上线（配置 `password=""` 时免鉴权直通），支持 `MESSAGE(Keepalive)` 续租与 `90s` 超时自动判离线并触发离线回调，对其他 `MESSAGE`（如 `Catalog`）统一回复 `200 OK`。

**Blocked by:** 01: RTP 接收、端口池与 16 位回绕重排

**Status:** ready-for-agent

- [ ] 自研 RFC 1321 MD5 通过标准基准向量（`""` → `d41d8cd98f00b204e9800998ecf8427e`，`"abc"` → `900150983cd24fb0d6963f7d28e17f72`）（样本 A1）
- [ ] Digest MD5 鉴权通过 RFC 2617 校验，密码任意差 1 字符返回 `401`；`password=""` 时无 `Authorization` 头返回 `200 OK`（样本 A2）
- [ ] SIP 报文与 `Keepalive` XML 样本准确提取 `Call-ID`、`From/To tag`、`CSeq`、`Via branch`、`DeviceID`；响应原样保留必要头字段（样本 A3）
- [ ] `DeviceManager` 收到 `Keepalive` 刷新租约，超过配置超时时间（测试配短超时）后自动标记离线并触发 `OnDeviceOffline(device_id)` 回调
- [ ] 收到非 `Keepalive` 的 `MESSAGE` 返回 `200 OK` 且不破坏设备在线状态
