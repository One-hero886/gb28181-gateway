# Use MPEG-PS PSM as the sole codec source of truth, add H.265 RFC 7798 RTSP output, and return HTTP 415 for H.265 on HTTP-FLV

In v3 we add **H.265 (HEVC)** video support across `PsDemuxer`, `MediaSource`, and `RtspServer` while keeping C++17 zero third-party dependencies and v1/v2 H.264 parity. Because GB/T 28181 SIP SDP only negotiates `a=rtpmap:96 PS/90000`, the MPEG-2 **PSM (`0x000001BC`)** is the sole source of truth (`0x1B`=H.264, `0x24`=H.265, `0x90`=G.711A, `0x91`=G.711U); streams without a PSM fall back to H.264 for video (preserving v1/FFmpeg `-f vob` compatibility) and ignore audio. On HTTP-FLV, H.265 streams return **`415 Unsupported Media Type`** with an RTSP playback hint rather than implementing Enhanced FLV.

## Considered Options

- **Heuristic NAL sniffing when PSM is absent**: adds false-positive risk between H.264 1-byte and H.265 2-byte NAL headers for negligible real-world benefit, since GB/T 28181 HEVC cameras always emit a `0xBC` PSM with `stream_type = 0x24`.
- **Emit `profile-id`/`tier-flag`/`level-id` in H.265 RTSP SDP**: requires RBSP emulation-prevention-byte removal and `profile_tier_level` bitstream parsing. Standard RFC 7798 `a=fmtp:96 sprop-vps=<b64>; sprop-sps=<b64>; sprop-pps=<b64>` plus in-band `VPS`/`SPS`/`PPS` before every IRAP (`16..21`) is natively understood by `ffmpeg`/`ffplay` and VLC.
- **Enhanced FLV (`hvc1` + `HEVCDecoderConfigurationRecord`) over HTTP-FLV**: requires full HEVC SPS Exp-Golomb parsing to synthesize the 23-byte `hvcC` record, yet browser `flv.js` still cannot decode H.265. Returning `415` immediately is cleaner, safer, and directs users straight to `rtsp://`.

## Consequences

- `h265_utils.h` extracts `VPS(32)`/`SPS(33)`/`PPS(34)`, treats `nal_unit_type` `16..21` (including `IDR_W_RADL=19`, `IDR_N_LP=20`, `CRA_NUT=21`) as IRAP keyframes, and detects AU boundaries via non-VCL openers (`AUD=35`/`VPS`/`SPS`/`PPS`/`PREFIX_SEI=39`) or VCL `first_slice_segment_in_pic_flag` (`(nalu[2] & 0x80) != 0`).
- `MediaSource` transitions to `ready_` for H.265 only once `VPS`, `SPS`, `PPS`, and an IRAP keyframe have all arrived.
- `H265RtpPacketizer` emits RFC 7798 Single NALU (`<= 1400B`) or 3-byte-header FU (`Type=49`, preserving `F/LayerId/TID`, `FU Header = S|E|FuType`), inlining `VPS`/`SPS`/`PPS` before every IRAP.
- An HTTP-FLV client in `Pending` state that discovers H.265 on `OnVideoConfig` immediately receives `415 Unsupported Media Type` and unsubscribes cleanly (without disturbing concurrent RTSP viewers, and triggering port reclamation if it was the last sink). `web/index.html` reads `/api/streams` `video_codec` and shows an `H.265` badge with the RTSP URL.
