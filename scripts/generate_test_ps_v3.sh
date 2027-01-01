#!/usr/bin/env bash
set -euo pipefail

# Deterministic GB/T 28181 MPEG-2 PS sample generator (v3): H.265/H.264 + G.711A/U.
#
# Profiles: h265+pcma (default) | h264+pcma | h265+pcmu
#
# Pipeline (fully deterministic, no external media files):
#   1a. Video: ffmpeg lavfi (testsrc + noise seed 42) -> libx265/libx264
#       (B-frames, repeat-headers), muxed to mpegts. mpegts keeps the authoritative
#       per-frame PTS/DTS (90kHz, incl. B-frame reordering delay) which are reused
#       verbatim, so no reordering logic is reimplemented here.
#   1b. Audio: generated independently as a raw G.711 stream (sine 440Hz 8kHz mono
#       -> pcm_alaw/pcm_mulaw) — mpegts muxers cannot carry raw G.711. Its PTS is
#       inherently uniform (20ms = 1800 ticks @ 90kHz), so the python muxer
#       synthesizes audio timestamps directly; no container timestamps needed.
#   2. ffmpeg -c copy extracts the annexb video ES (frame order == demux packet
#       order); the raw G.711 audio file is already the exact byte stream.
#   3. Embedded python3 re-muxes into GB/T 28181 PS:
#        0xBA pack header + 0xBB system header + 0xBC PSM (H.265=0x24/H.264=0x1B,
#        G.711A=0x90/G.711U=0x91) + 0xE0 video PES (PTS+DTS, explicit length)
#        + 0xC0 audio PES (160B / 20ms, PTS-only, PTS steps 1800).
#      One PS pack per video frame, each interleaving exactly 2 x 20ms audio PES
#      (25fps x 40ms); 0xBB + 0xBC are repeated on every keyframe pack, matching
#      real GB28181 cameras so the gateway re-anchors the PSM each GOP.
#
# Self-checks: B-frame count, frame/audio PES counts, PTS monotonicity and
# (best-effort) ffprobe codec identification of the produced .ps file.

PROFILE="${1:-h265+pcma}"
OUT_PATH="${2:-}"

usage() {
    echo "usage: $0 [h265+pcma|h264+pcma|h265+pcmu] [output.ps]" >&2
}

case "${PROFILE}" in
    h265+pcma) V_ENC=libx265; A_ENC=pcm_alaw;  V_FMT=hevc; A_FMT=alaw;  V_ST=0x24; A_ST=0x90 ;;
    h264+pcma) V_ENC=libx264; A_ENC=pcm_alaw;  V_FMT=h264; A_FMT=alaw;  V_ST=0x1B; A_ST=0x90 ;;
    h265+pcmu) V_ENC=libx265; A_ENC=pcm_mulaw; V_FMT=hevc; A_FMT=mulaw; V_ST=0x24; A_ST=0x91 ;;
    *) usage; exit 1 ;;
esac

if [[ -z "${OUT_PATH}" ]]; then
    OUT_PATH="test_v3_$(printf '%s' "${PROFILE}" | tr '+' '_').ps"
fi

for tool in ffmpeg ffprobe python3; do
    if ! command -v "${tool}" >/dev/null 2>&1; then
        echo "ERROR: ${tool} is required to generate ${OUT_PATH}" >&2
        exit 1
    fi
done

if [[ "${V_ENC}" == "libx265" ]]; then
    # Two probe pitfalls: `ffmpeg -encoders | grep -q` SIGPIPEs (141) under pipefail, and some
    # ffmpeg builds exit 0 from `-h encoder=<unknown>` while only printing an error. Match the
    # probe's output content instead (no pipe, no exit-code dependency).
    x265_probe="$(ffmpeg -hide_banner -h encoder=libx265 2>&1 || true)"
    if [[ "${x265_probe}" != *"Encoder libx265 "* ]]; then
        echo "ERROR: ffmpeg build has no libx265 encoder (needed for ${PROFILE})" >&2
        exit 1
    fi
fi

mkdir -p "$(dirname "${OUT_PATH}")"

WORKDIR="$(mktemp -d)"
trap 'rm -rf "${WORKDIR}"' EXIT

TS="${WORKDIR}/src.ts"
V_ES="${WORKDIR}/video.es"
A_ES="${WORKDIR}/audio.g711"
V_PKTS="${WORKDIR}/vpackets.json"

if [[ "${V_ENC}" == "libx265" ]]; then
    # strict-cbr + small VBV keeps every frame (incl. IDR) well below the 65535B
    # PES_packet_length ceiling; repeat-headers inlines VPS/SPS/PPS before every IRAP.
    VCODEC_ARGS=(
        -c:v libx265 -preset medium -pix_fmt yuv420p -b:v 800k
        -x265-params "keyint=25:min-keyint=25:bframes=3:open-gop=0:repeat-headers=1:vbv-maxrate=1000:vbv-bufsize=300:strict-cbr=1"
    )
else
    # Unlike v1 (whose ffmpeg vob muxer PES-fragments oversized frames), the python
    # muxer writes one PES per frame, so every frame must stay below the 65535B
    # PES_packet_length ceiling: small CBR target + tight VBV cap (same guard as
    # the x265 branch; single-frame worst case ~bufsize 300kbit = 37.5KB).
    VCODEC_ARGS=(
        -c:v libx264 -preset medium -profile:v main -pix_fmt yuv420p
        -g 25 -keyint_min 25 -sc_threshold 0 -bf 2
        -b:v 800k -minrate 800k -maxrate 800k -bufsize 300k
        -x264-params "repeat-headers=1:annexb=1:b-pyramid=normal:open-gop=0:nal-hrd=cbr"
    )
fi

ffmpeg -nostdin -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc=duration=10:size=640x360:rate=25" \
    -vf "noise=alls=20:allf=t:all_seed=42" \
    "${VCODEC_ARGS[@]}" \
    -an \
    -threads 1 \
    -f mpegts -muxdelay 0 -muxpreload 0 \
    "${TS}"

if [[ ! -s "${TS}" ]]; then
    echo "ERROR: empty mpegts: ${TS}" >&2
    exit 1
fi

# Audio never touches mpegts (its muxers reject raw pcm_alaw/pcm_mulaw): generate
# the raw G.711 byte stream directly from lavfi sine. Fully deterministic output
# (no timestamps inside), so the python muxer synthesizes the 1800-tick steps.
ffmpeg -nostdin -hide_banner -loglevel error -y \
    -f lavfi -i "sine=frequency=440:duration=10:sample_rate=8000" \
    -c:a "${A_ENC}" -ar 8000 -ac 1 \
    -f "${A_FMT}" \
    "${A_ES}"

# Extract the exact demuxed video payloads: frame order == packet order, so the
# annexb ES bytes align 1:1 with the ffprobe packet list consumed by the muxer.
ffmpeg -nostdin -hide_banner -loglevel error -y -i "${TS}" -map 0:v:0 -c copy -f "${V_FMT}" "${V_ES}"
if [[ ! -s "${V_ES}" ]]; then
    echo "ERROR: empty video ES: ${V_ES}" >&2
    exit 1
fi
if [[ ! -s "${A_ES}" ]]; then
    echo "ERROR: empty audio ES: ${A_ES}" >&2
    exit 1
fi

# Deterministic-source checks (same standard as generate_test_ps.sh).
FRAME_TYPES="$(ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${TS}")"
TOTAL_FRAMES="$(grep -c . <<<"${FRAME_TYPES}" || true)"
B_COUNT="$(grep -c '^B' <<<"${FRAME_TYPES}" || true)"
echo "encoded ${PROFILE}: frames=${TOTAL_FRAMES} b_frames=${B_COUNT}"
if [[ "${B_COUNT}" -lt 10 ]]; then
    echo "ERROR: expected B-frames in ${PROFILE} source, got ${B_COUNT}" >&2
    exit 1
fi

# Per-frame PTS/DTS straight from mpegts (90kHz ticks, demux order == decode order).
ffprobe -v error -select_streams v:0 -show_packets \
    -show_entries packet=pts,dts,size,flags -of json "${TS}" > "${V_PKTS}"

PS_V_ES="${V_ES}" PS_A_ES="${A_ES}" PS_V_PKTS="${V_PKTS}" \
PS_OUT="${OUT_PATH}" PS_V_ST="${V_ST}" PS_A_ST="${A_ST}" \
python3 <<'PYEOF'
import json
import os
import sys

PTS_MOD = 1 << 33
AUDIO_BYTES_PER_PES = 160   # 20ms of G.711 @ 8kHz
AUDIO_PTS_STEP_90K = 1800   # 20ms @ 90kHz


def die(msg):
    sys.stderr.write("ERROR: %s\n" % msg)
    sys.exit(1)


def be16(v):
    return bytes(((v >> 8) & 0xFF, v & 0xFF))


def enc_ts5(prefix, ts):
    # 5-byte 33-bit MPEG-2 timestamp (ISO/IEC 13818-1 2.4.3.7), marker bits set.
    ts &= PTS_MOD - 1
    return bytes((
        ((prefix & 0x0F) << 4) | (((ts >> 30) & 0x07) << 1) | 0x01,
        (ts >> 22) & 0xFF,
        (((ts >> 15) & 0x7F) << 1) | 0x01,
        (ts >> 7) & 0xFF,
        ((ts & 0x7F) << 1) | 0x01,
    ))


def build_pes(stream_id, pts, dts, payload):
    # dts None -> PTS-only PES (flags 0x80, 5B header); else PTS+DTS (flags 0xC0, 10B).
    if dts is None:
        hdr = bytes((0x80, 0x80, 0x05)) + enc_ts5(0x2, pts)
        pkt_len = 8 + len(payload)
    else:
        hdr = bytes((0x80, 0xC0, 0x0A)) + enc_ts5(0x3, pts) + enc_ts5(0x1, dts)
        pkt_len = 13 + len(payload)
    if pkt_len > 0xFFFF:
        die("PES packet_length 0x%04X overflows 16 bits for stream 0x%02X; "
            "tighten encoder VBV caps" % (pkt_len, stream_id))
    return b"\x00\x00\x01" + bytes((stream_id,)) + be16(pkt_len) + hdr + payload


def crc32_mpeg(data):
    # Non-reflected CRC-32 (poly 0x04C11DB7, init 0xFFFFFFFF, no final xor),
    # as required for MPEG-2 PSI sections. Not zlib.crc32 (which is reflected).
    crc = 0xFFFFFFFF
    for b in data:
        crc ^= b << 24
        for _ in range(8):
            crc = ((crc << 1) ^ 0x04C11DB7) if (crc & 0x80000000) else (crc << 1)
            crc &= 0xFFFFFFFF
    return crc


def build_pack_header():
    # 14-byte MPEG-2 pack header: '01' marker bits (0x44), SCR=0, muxrate ~5MB/s,
    # pack_stuffing_length = 0. Structural bytes only: the gateway (ps_demuxer)
    # and ffprobe never derive timing from SCR in a PS stream.
    return bytes((0x00, 0x00, 0x01, 0xBA,
                  0x44, 0x00, 0x04, 0x00, 0x04,
                  0x01, 0x86, 0x66, 0xCF, 0xF8))


def build_system_header():
    # Minimal system header declaring the 0xE0 video and 0xC0 audio stream bounds:
    # rate_bound(3) + audio_bound(1) + video_bound(1) + reserved(1) + 2 entries x 3B.
    entries = bytes((0xE0, 0xE4, 0x00,
                     0xC0, 0xE0, 0x04))
    body = bytes((0x80, 0xAF, 0xC9,
                  0x40, 0xE1, 0x7F)) + entries
    return b"\x00\x00\x01\xBB" + be16(len(body)) + body


def build_psm(v_st, a_st):
    # PSM: flags(2)=0xE0FF, program_stream_info_length=0, es_map_len=8,
    # entries (stream_type, elementary_stream_id, es_info_length=0) x 2, CRC-32.
    # ISO/IEC 13818-1 §2.5.4.2: CRC_32 covers the entire PSM starting from 00 00 01 BC.
    es_map = bytes((v_st, 0xE0, 0x00, 0x00,
                    a_st, 0xC0, 0x00, 0x00))
    body = bytes((0xE0, 0xFF, 0x00, 0x00)) + be16(len(es_map)) + es_map
    header = b"\x00\x00\x01\xBC" + be16(len(body) + 4) + body
    return header + crc32_mpeg(header).to_bytes(4, "big")


v_st = int(os.environ["PS_V_ST"], 16)
a_st = int(os.environ["PS_A_ST"], 16)
out_path = os.environ["PS_OUT"]

with open(os.environ["PS_V_ES"], "rb") as f:
    v_es = f.read()
with open(os.environ["PS_A_ES"], "rb") as f:
    a_es = f.read()
with open(os.environ["PS_V_PKTS"]) as f:
    v_pkts = json.load(f).get("packets") or []

if not v_pkts:
    die("no video packets in mpegts")

frames = []
for idx, p in enumerate(v_pkts):
    if p.get("pts") is None or p.get("dts") is None:
        die("video packet %d carries no pts/dts in mpegts" % idx)
    frames.append((int(p["pts"]), int(p["dts"]), int(p["size"]),
                   "K" in (p.get("flags") or "")))

total = sum(f[2] for f in frames)
if total != len(v_es):
    die("annexb ES size mismatch: packets say %d bytes, file has %d" % (total, len(v_es)))

# Slice frames by demuxed packet sizes (decode order == annexb order).
frame_payloads = []
off = 0
for _, _, size, _ in frames:
    frame_payloads.append(v_es[off:off + size])
    off += size

# Raw G.711 carries no timestamps: audio PTS is synthesized as uniform 20ms
# (1800-tick) steps starting at the shared axis origin (0 before the base shift).
audio_pts0_90k = 0

blocks = [a_es[i:i + AUDIO_BYTES_PER_PES]
          for i in range(0, len(a_es) - AUDIO_BYTES_PER_PES + 1, AUDIO_BYTES_PER_PES)]
if not blocks:
    die("audio too short for a single 20ms block")

# Shift everything onto a non-negative shared 90kHz axis (B-frame delay can push
# the first video DTS of the mpegts below zero; 33-bit PES fields are unsigned).
# Audio origin 0 shares the axis with the pre-shift container clock, so after the
# shift the first audio PES lands on the first video frame's DTS — A/V aligned.
base = min(0, min(dts for _, dts, _, _ in frames))
video = [(pts - base, dts - base, key, es)
         for (pts, dts, _, key), es in zip(frames, frame_payloads)]
audio_pts0 = audio_pts0_90k - base
if video[0][1] < 0 or audio_pts0 < 0:
    die("negative timestamps after base shift")

for i in range(1, len(video)):
    if video[i][1] <= video[i - 1][1]:
        die("video DTS not strictly increasing at frame %d" % i)

pack_hdr = build_pack_header()
sys_hdr = build_system_header()
psm = build_psm(v_st, a_st)

out = bytearray()
a_idx = 0
psm_packs = 0
audio_pes_offsets = []
for pts, dts, key, es in video:
    pack = bytearray(pack_hdr)
    if key:
        pack += sys_hdr + psm
        psm_packs += 1
    pack += build_pes(0xE0, pts, dts, es)
    for _ in range(2):  # 25fps x 40ms == 2 x 20ms audio PES per video frame
        if a_idx >= len(blocks):
            break
        a_pts = audio_pts0 + a_idx * AUDIO_PTS_STEP_90K
        audio_pes_offsets.append(len(out) + len(pack))
        pack += build_pes(0xC0, a_pts, None, blocks[a_idx])
        a_idx += 1
    out += pack

# Leftover audio blocks (if frame/block counts ever drift by one) go into one
# trailing pack so audio duration is never truncated.
trailing_pack = a_idx < len(blocks)
if trailing_pack:
    pack = bytearray(pack_hdr)
    while a_idx < len(blocks):
        a_pts = audio_pts0 + a_idx * AUDIO_PTS_STEP_90K
        audio_pes_offsets.append(len(out) + len(pack))
        pack += build_pes(0xC0, a_pts, None, blocks[a_idx])
        a_idx += 1
    out += pack

with open(out_path, "wb") as f:
    f.write(out)

# Byte-level re-read verification.
with open(out_path, "rb") as f:
    check = f.read()
if len(check) != len(out) or not check.startswith(b"\x00\x00\x01\xBA"):
    die("output file does not start with a pack header")

# Audio timestamps are synthesized (not read from a container), so verify the
# 20ms PTS ladder from the written bytes: each recorded audio PES offset must
# hold 00 00 01 C0 + a PTS exactly 1800 ticks after the previous one.
if len(audio_pes_offsets) != len(blocks):
    die("audio PES count mismatch: wrote %d offsets for %d blocks"
        % (len(audio_pes_offsets), len(blocks)))
prev_ts = None
for off in audio_pes_offsets:
    if check[off:off + 4] != b"\x00\x00\x01\xC0":
        die("audio PES at offset 0x%X does not start with 00 00 01 C0" % off)
    raw = check[off + 9:off + 14]
    ts = ((raw[0] & 0x0E) << 29) | (raw[1] << 22) | ((raw[2] & 0xFE) << 14) \
        | (raw[3] << 7) | ((raw[4] & 0xFE) >> 1)
    if prev_ts is not None and (ts - prev_ts) % PTS_MOD != AUDIO_PTS_STEP_90K:
        die("audio PTS ladder broken at offset 0x%X: %d -> %d (step %d)"
            % (off, prev_ts, ts, (ts - prev_ts) % PTS_MOD))
    prev_ts = ts

v_first_pts = video[0][0]
v_last_pts = video[-1][0]
a_last_pts = audio_pts0 + (len(blocks) - 1) * AUDIO_PTS_STEP_90K
print("PS muxed %s: size=%dB packs=%d video_pes=%d audio_pes=%d psm_packs=%d "
      "video_pts=[%d..%d] audio_pts=[%d..%d] (90k)"
      % (out_path, len(out), len(video) + (1 if trailing_pack else 0),
         len(video), len(blocks), psm_packs,
         v_first_pts, v_last_pts, audio_pts0, a_last_pts))
PYEOF

# Best-effort file-level identification: the authoritative codec check for the
# full chain runs in e2e_v3_verify.sh against the gateway's RTSP output.
EXPECT_V="hevc"
if [[ "${PROFILE}" == h264* ]]; then
    EXPECT_V="h264"
fi
EXPECT_A="pcm_alaw"
if [[ "${PROFILE}" == *pcmu ]]; then
    EXPECT_A="pcm_mulaw"
fi

V_NAME="$(ffprobe -v error -select_streams v:0 -show_entries stream=codec_name -of default=nw=1:nk=1 "${OUT_PATH}")"
if [[ -n "${V_NAME}" ]]; then
    if [[ "${V_NAME}" != "${EXPECT_V}" ]]; then
        echo "ERROR: ffprobe reports video '${V_NAME}', expected '${EXPECT_V}' in ${OUT_PATH}" >&2
        exit 1
    fi
    echo "ffprobe video: ${V_NAME} OK"
else
    echo "WARNING: ffprobe could not identify video codec in PS (verified via e2e RTSP instead)" >&2
fi

A_NAME="$(ffprobe -v error -select_streams a:0 -show_entries stream=codec_name -of default=nw=1:nk=1 "${OUT_PATH}")"
if [[ -n "${A_NAME}" && "${A_NAME}" != "${EXPECT_A}" ]]; then
    # Expected outcome on stock ffmpeg builds: the generic mpegps demuxer guesses
    # 0xC0..0xDF as MPEG audio (mp2) and never consults the PSM for the GB/T 28181
    # G.711 stream_type (0x90/0x91). The PSM bytes are authoritative for the
    # gateway's PsDemuxer; the codec identity is finally asserted on the gateway's
    # RTSP output (ffprobe pcm_alaw/pcm_mulaw) inside e2e_v3_verify.sh.
    echo "NOTE: ffprobe mpegps demuxer reports audio '${A_NAME}' (expected '${EXPECT_A}'): \
ffmpeg does not map PSM 0x90/0x91 to G.711; authoritative codec check runs on the \
gateway RTSP output in e2e_v3_verify.sh (byte-level PTS ladder already verified above)" >&2
elif [[ -n "${A_NAME}" ]]; then
    A_FMT_INFO="$(ffprobe -v error -select_streams a:0 -show_entries stream=sample_rate,channels -of csv=p=0 "${OUT_PATH}")"
    echo "ffprobe audio: ${A_NAME} ${A_FMT_INFO} OK"
else
    echo "WARNING: ffprobe could not identify audio codec in PS (verified via e2e RTSP instead)" >&2
fi

echo "Generated ${OUT_PATH}: profile=${PROFILE} size=$(stat -c%s "${OUT_PATH}")B"
