# Scope v1 output to H.264-only HTTP-FLV with on-demand pull and 4MB backpressure

We limit v1 media output to **H.264 video-only HTTP-FLV (Chunked)** behind a `MediaSink` interface, driven by **pull-on-demand** (`INVITE` on first viewer with a `5s` pending wait → `504`, 1-GOP cache for mid-stream instant start, `15s` idle `BYE` teardown) and a hard **`4MB` disconnect backpressure** cap per client. This validates the full end-to-end GB/T 28181 gateway lifecycle with `flv.js` and `ffplay` without dragging in audio transcoding (G.711A→AAC) or multiple output protocol state machines in v1.

## Considered Options

- **HTTP-FLV + RTMP or RTSP in v1**: increases first-milestone protocol surface before SIP/RTP/PS/MediaSource stability is verified; keeping `MediaSink` decoupled makes RTMP/RTSP straightforward v2 plugins.
- **Include audio (G.711A / AAC) in v1**: most GB/T 28181 cameras emit G.711A, which browser `flv.js` cannot play without transcoding—violating our zero-dependency rule.
- **Drop-to-next-IDR backpressure instead of disconnecting slow clients**: adds per-sink frame-boundary state; disconnecting at `4MB` is simpler and safer for a single-threaded loop.

## Consequences

- Audio PES packets (`0xC0–0xDF`) and H.265 streams are ignored in v1; FLV headers set flags to `0x01` (video-only).
- Cold-start viewers block up to `5s` waiting for `SPS/PPS + IDR` before receiving `200 OK` (or `504` on timeout), avoiding failed first-load retries in browsers.
- `MediaSource` memory per active stream is bounded to the latest `SPS/PPS` plus one GOP.
