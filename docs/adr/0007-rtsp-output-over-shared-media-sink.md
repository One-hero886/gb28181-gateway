# Add RTSP output (TCP Interleaved + UDP) over the shared MediaSink seam, deferring H.265 and G.711 to v3

In v2 we add a lightweight, zero-dependency **RTSP Server** (default `rtsp_port = 8554`, configurable to `554` or `0` to disable) implementing `MediaSink` alongside `HttpFlvSession` on the single-threaded `EventLoop`. `MediaFrame` carries raw 90kHz `pts_90k`/`dts_90k` from `PsDemuxer`, allowing `RtspSession` to packetize RFC 6184 H.264 Single NALU / FU-A directly from the shared `avcc_payload` with zero extra copies. Both **H.265 (HEVC)** and **G.711 audio** are explicitly deferred to v3.

## Considered Options

- **Include H.265 and/or G.711 audio in v2**: standard FLV and `flv.js 1.6.2` in `web/index.html` cannot play H.265 or G.711A without non-standard FLV extensions or third-party AAC transcoding (violating ADR-0001). Deferring both keeps v2 focused on full browser + `ffplay` parity across HTTP-FLV and RTSP.
- **RTSP TCP Interleaved only (skip UDP)**: simpler, but `ffplay`/`VLC` default to UDP unless `-rtsp_transport tcp` is passed. Supporting both TCP Interleaved (with the same `4MB` slow-client disconnect cap) and UDP unicast (with a `60s` session keepalive timeout to reclaim zombie streams) gives out-of-the-box player compatibility.
- **RTSP default port `554`**: requires root/CAP_NET_BIND_SERVICE on Linux; defaulting to `8554` works everywhere and can be overridden to `554` in `gateway.toml`.

## Consequences

- `DESCRIBE` on a cold channel triggers on-demand `INVITE` and waits in `Pending` (`5s` → `504`) so the returned SDP always contains real `sprop-parameter-sets` (`SPS`/`PPS`).
- One active `StreamSession` fans out zero-copy to concurrent HTTP-FLV, RTSP TCP, and RTSP UDP viewers; `idle_timeout_ms` (`15s`) triggers only when the combined `MediaSink` count drops to zero.
- Cloud deployments exposing RTSP must open **TCP `8554`** (or configured `rtsp_port`) in their firewall/security group.
