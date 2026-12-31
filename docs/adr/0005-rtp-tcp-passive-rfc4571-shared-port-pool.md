# Support RTP over TCP Passive (RFC 4571) sharing the 10000-20000 port pool

In v2 we add **RTP over TCP Passive** (`TCP/RTP/AVP`, `a=setup:passive`, RFC 4571 2-byte big-endian length framing) behind a thin `IRtpReceiver` seam inside `StreamSession`, reusing the existing `PortPool(10000–20000)` even ports. Each TCP Passive session binds a single port, accepts at most one inbound camera connection, closes its listening socket immediately upon accept, skips `RtpReorderBuffer` (TCP guarantees in-order delivery), and feeds RTP payloads directly into `PsDemuxer::Feed()`.

## Considered Options

- **Single shared TCP media listener port demuxed by SSRC**: avoids per-stream listen sockets, but breaks when non-compliant cameras send an unexpected SSRC before the first valid frame, and weakens per-stream fd/firewall isolation established in ADR-0003.
- **Dedicated separate TCP port pool**: forces users to open and configure a second firewall port range; reusing `10000–20000` (with TCP added alongside UDP in cloud security groups) keeps port accounting atomic in one `PortPool`.
- **Resync on framing errors (`len < 12`)**: on a TCP byte stream, an invalid RFC 4571 length means stream boundaries are already lost; attempting heuristic resync risks feeding garbage to `PsDemuxer`. Failing fast and tearing down only that `StreamSession` is simpler and safer.

## Consequences

- Global default stays `rtp_transport = "udp"` for 100% v1 compatibility, with optional cold-start override via `?transport=tcp` / `?transport=udp`.
- Cloud deployments using TCP Passive must open **TCP `10000–20000`** in addition to UDP `10000–20000`.
- `RtpTcpPassiveReceiver` enforces a per-tick read frame budget (`256` frames/tick) and reuses `invite_timeout_ms` (`5s`) for accept/first-frame timeout and `upstream_timeout_ms` (`10s`) for TCP silence timeout.
