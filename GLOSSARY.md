# gb28181-gateway Domain Glossary

Canonical terms for the GB/T 28181 streaming gateway bounded context (v1 + v2).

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

**MediaSource**:
The per-stream fan-out hub holding immutable 90kHz-timestamped H.264 AVCC frames (`MediaFrame`), the latest `SPS`/`PPS`, and a bounded 1-GOP fast-start cache.
_Avoid_: Frame queue, broadcaster

**MediaSink**:
The protocol-agnostic downstream subscriber seam implemented by both HTTP-FLV (`HttpFlvSession`) and RTSP (`RtspSession`) to consume shared frames from a **MediaSource** with zero payload copies.
_Avoid_: Output client, viewer
