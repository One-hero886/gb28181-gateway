# Add G.711A/U 20ms audio on RTSP dual-track with 28-byte RTCP SR sync, keeping HTTP-FLV video-only by default with `?audio=1` opt-in

In v3 we support both **G.711 A-law (`PCMA`, PSM `0x90`, RTP `PT=8`)** and **G.711 mu-law (`PCMU`, PSM `0x91`, RTP `PT=0`)** at 8000 Hz mono with zero third-party dependencies (no AAC transcoding). `PsDemuxer` normalizes arbitrary audio PES (`0xC0..0xDF`) chunks into fixed **20ms (160-byte)** `AudioFrame`s anchored to the shared 90kHz PS timeline. RTSP exposes `trackID=1` whenever PSM declares audio and emits 28-byte **RTCP SR (`PT=200`)** packets for A/V sync. HTTP-FLV stays video-only by default so browser `flv.js` never breaks, and opts into FLV `SoundFormat=7/8` audio tags when `?audio=1` is requested.

## Considered Options

- **G.711A (PCMA) only**: saving ~10 lines by excluding G.711U (PCMU) is false economy; both are byte-identical 8kHz mono 20ms/160B framing differing only in PSM type (`0x90`/`0x91`), RTP PT (`8`/`0`), SDP name (`PCMA`/`PCMU`), and FLV SoundFormat (`7`/`8`).
- **Skip RTCP SR and rely solely on `RTP-Info`**: works only when video and audio start at the exact same instant; mid-stream joins, UDP clients, and VLC require RTCP SR to map independent 90kHz video and 8kHz audio clocks onto a common NTP timeline. An RFC 3550 SR is 28 fixed bytes with negligible cost.
- **Always emit FLV G.711 audio tags on HTTP-FLV**: breaks `flv.js` in browsers (which rejects `SoundFormat=7/8` in MSE), regressing the live public web player. Defaulting to video-only (`hasAudio=0`) while allowing `?audio=1` preserves browser playback and lets `ffplay`/`ffmpeg` verify FLV G.711 passthrough.

## Consequences

- Pure-video streams (no `0x90`/`0x91` in PSM) keep single-track RTSP SDP (`trackID=0` only), preserving 100% compatibility with v1/v2 clients and tests.
- `RtspSession` supports both video-only `SETUP` and dual-track `SETUP` (TCP Interleaved e.g. `0-1` + `2-3`, and independent UDP `client_port` pairs), sending a 28-byte RTCP SR on each track's odd RTCP channel at stream start and every 5s.
- Audio frames are forwarded live (`MediaSink::OnAudioFrame`, default no-op) without inflating the bounded 2MB video 1-GOP fast-start cache.
- `gb_simulator` remains codec-agnostic; `OffsetPsPackPesTimestamps()` is extended to shift audio PES (`0xC0..0xDF`) alongside video PES (`0xE0..0xEF`) so looped PS playback stays A/V synced.
