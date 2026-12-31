# Split Device and Channel domain concepts with automatic Catalog discovery and v1 fallback

In v2 we separate **Device** (the SIP `REGISTER`/`Keepalive` endpoint holding `peer_ip:peer_port`) from **Channel** (the playable 20-digit `channel_id` stream key). Upon `REGISTER 200 OK`, `SipServer` automatically sends a GB/T 28181 `MESSAGE (Query Catalog)` (with bounded retries), reassembles multi-packet XML responses keyed by `(device_id, SN)`, and stores up to 256 channels per device in `DeviceManager`. `StreamManager` keys `StreamSession`s by `channel_id` while routing `INVITE`/`BYE`/`CANCEL` datagrams to the parent `Device`'s `peer_ip:peer_port`.

## Considered Options

- **Composite stream URL `/live/<device_id>/<channel_id>.flv`**: avoids any theoretical cross-NVR `channel_id` collision, but breaks all existing v1 URLs and player links; in GB/T 28181, 20-digit `ChannelID`s are globally unique by standard.
- **Explicit write API (`POST /api/devices/<id>/catalog`)**: adds mutable control-plane endpoints and auth concerns that contradict our read-only HTTP observability design; automatic query on registration (plus optional `catalog_refresh_ms`) requires zero write APIs.

## Consequences

- Backward compatibility: if an online `Device` reports no Catalog channels (v1 single-channel IPC), requesting `channel_id == device_id` falls back seamlessly to that device.
- Channels explicitly marked `<Status>OFF</Status>` reject pull requests with `404` before issuing `INVITE`.
- When a parent `Device` times out, unregisters, or is superseded, **all** active `StreamSession`s for every `Channel` owned by that `Device` are atomically torn down and their ports reclaimed.
