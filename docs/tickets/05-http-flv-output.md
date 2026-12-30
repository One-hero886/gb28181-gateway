# 05: HTTP-FLV Chunked 输出、4MB 背压隔离与观测页

**What to build:** 实现运行在同一单线程 `epoll` 上的非阻塞 HTTP/1.1 服务端（`:8080`）、内存级 `FlvMuxer` 与 `HttpFlvSession`（实现 `MediaSink`）：支持 `GET /live/<device_id>.flv` 冷启动挂起等待（5s→`504`）、离线回 `404`、中途 1-GOP 秒开、HTTP Chunked 流式推流（含 CORS 头）与单连接 `4MB` 发送缓冲高水位主动断开背压；提供只读 `GET /api/streams` 手拼 JSON 观测接口及极简 `web/index.html`（`flv.js` 实时预览页）。

**Blocked by:** 04: 按需 INVITE 点播、StreamSession 状态隔离与 MediaSource 分发

**Status:** ready-for-agent

- [ ] `FlvMuxer` 输出的 13B 文件头严格等于 `46 4C 56 01 01 00 00 00 09 00 00 00 00`（样本 D1）
- [ ] 给定 `SPS(4B) + PPS(5B)` 输出 40B `AVC Sequence Header` Tag 字节与 `PrevTagSize = 0x24` 精确匹配（样本 D2）
- [ ] `dts_ms = 0x01020304` 时 Tag Header 字节 `[4..7]` 严格等于 `02 03 04 01`，防 4.66 小时回绕（样本 D3）
- [ ] HTTP Chunked 封装 13B Header 严格等于 `"d\r\n" + <13B> + "\r\n"`（样本 D4），且响应含 `Content-Type: video/x-flv`、`Transfer-Encoding: chunked`、`Access-Control-Allow-Origin: *`
- [ ] 单连接待发缓冲超过 `4MB`（测试可配小阈值）时立即断开该慢客户端，同流另一正常客户端继续零丢帧收流
- [ ] `GET /api/streams` 返回合法 JSON（含在线设备、活跃流、RTP 丢包/重排/帧数统计），`GET /` 返回可加载 `flv.js` 的预览页
