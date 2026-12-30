# Allocate a dedicated even UDP port per stream from 10000-20000

For v1 `RTP over UDP` ingest, each active `StreamSession` claims its own even UDP port from `10000–20000` (with its own `SO_RCVBUF = 4MB` and SSRC validation) and returns the port on `BYE` or timeout, rather than multiplexing all cameras onto a single shared UDP port. The `10000–20000` range matches the cloud server's already-opened firewall port range and gives hard fd-level isolation per stream.

## Considered Options

- **Single shared UDP port demuxed purely by SSRC**: requires only one firewall rule, but forces all streams to share one kernel receive buffer (risking cross-stream burst drops) and breaks with non-compliant cameras that misreport SSRC.
- **UDP + TCP Passive (RFC 4571) in v1**: adds a second transport state machine up front; deferred to v2 since TCP Passive plugs cleanly into the same `PsDemuxer::Feed()` boundary later.

## Consequences

- Up to ~5,000 concurrent even-numbered media ports are available without firewall changes.
- Destroying a faulty `StreamSession` cleanly detaches and closes its dedicated UDP fd with zero cross-stream impact.
- RFC 4571 TCP Passive ingest and SIP over TCP remain explicit v2 extensions.
