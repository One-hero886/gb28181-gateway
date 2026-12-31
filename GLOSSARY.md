# gb28181-gateway Domain Glossary

Canonical terms for the GB/T 28181 streaming gateway bounded context (v1 + v2 + v3).

## Language

### Control Plane

**Device**:
A physical GB/T 28181 endpoint (IPC or NVR) that registers over SIP `REGISTER` and maintains liveness via `Keepalive` under a 20-digit `device_id` and `peer_ip:peer_port`.
_Avoid_: Camera, client, node

**Channel**:
A playable video source identified by a globally unique 20-digit `channel_id` owned by a parent **Device**, discovered via **Catalog** (or implicitly equal to `device_id` for v1 single-channel endpoints).
_Avoid_: Sub-device, stream_id, track

**Catalog**:
The GB/T 28181 XML directory response (`CmdType=Catalog`, potentially split across multiple SIP `MESSAGE` fragments by `SN` and `SumNum`) listing a **Device**'s **Channels** and their `ON`/`OFF` status.
_Avoid_: Device list, directory tree

### Media Plane

**Ingest Transport**:
The media transport negotiated in SIP `INVITE` SDP between a **Device** and a **StreamSession**: either `RTP over UDP` (`RTP/AVP`) or `RTP over TCP Passive` (`TCP/RTP/AVP`, RFC 4571 2-byte length framing).
_Avoid_: Pull mode, link type

**StreamSession**:
The sole per-stream fault-isolation unit keyed by **Channel** (`channel_id`), owning one dedicated media port from **PortPool**, one **Ingest Transport** receiver, one `PsDemuxer`, one **MediaSource**, and one SIP `INVITE` dialog.
_Avoid_: Stream worker, pipeline

**PortPool**:
The bounded pool of even port numbers (`10000–20000`) shared by UDP and TCP Passive **StreamSessions**, allocating one exclusive port per active stream and reclaiming it atomically on teardown.
_Avoid_: Port range, socket pool

**PSM (Program Stream Map)**:
The MPEG-2 PS packet (`0x000001BC`) acting as the sole source of truth for media codec identification: `0x1B` (H.264), `0x24` (H.265), `0x90` (G.711A / PCMA), `0x91` (G.711U / PCMU). Without a PSM, video (`0xE0..0xEF`) falls back to H.264 and audio is ignored.
_Avoid_: Stream header, codec table

**VideoConfig**:
The active stream's immutable codec metadata (`VideoCodec` + `vps`/`sps`/`pps` parameter sets, plus detected `AudioCodec`) delivered via `MediaSink::OnVideoConfig` before frames flow (and re-emitted on mid-stream parameter-set changes).
_Avoid_: Extra data, sequence header only

**IRAP**:
An H.265 Intra Random Access Point keyframe (`nal_unit_type` in `16..21`, notably `IDR_W_RADL=19`, `IDR_N_LP=20`, `CRA_NUT=21`) that starts a GOP and triggers inline `VPS`/`SPS`/`PPS` emission in RTSP.
_Avoid_: I-frame (ambiguous in HEVC)

**AudioFrame**:
An immutable 20ms (160-byte) 8kHz mono G.711 (`PCMA`/`PCMU`) audio unit carrying 90kHz-anchored `pts_90k` and `pts_ms`, fanned out via `MediaSink::OnAudioFrame`.
_Avoid_: Audio chunk, PCM sample

**RTCP SR**:
The 28-byte RFC 3550 Sender Report (`PT=200`) emitted per RTSP track on stream start and every 5s over the odd RTCP channel to map video (90kHz) and audio (8kHz) RTP clocks to a shared NTP timeline for A/V sync.
_Avoid_: Sync packet, keepalive report

**MediaSource**:
The per-stream fan-out hub holding immutable 90kHz-timestamped length-prefixed video frames (`MediaFrame`, H.264 or H.265), the latest **VideoConfig** (`VPS`/`SPS`/`PPS` + `AudioCodec`), a bounded 1-GOP video fast-start cache, and live **AudioFrame** forwarding.
_Avoid_: Frame queue, broadcaster

**MediaSink**:
The protocol-agnostic downstream subscriber seam implemented by both HTTP-FLV (`HttpFlvSession`) and RTSP (`RtspSession`) to consume **VideoConfig**, shared `MediaFrame`s, and optional **AudioFrame**s from a **MediaSource** with zero payload copies.
_Avoid_: Output client, viewer
