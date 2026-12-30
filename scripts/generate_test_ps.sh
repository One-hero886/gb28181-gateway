#!/usr/bin/env bash
set -euo pipefail

# Deterministic MPEG-2 PS (H.264 Main profile with B-frames) sample generator.
# Produces 640x360 @ 25fps, 10s, GOP=25, bf=2, repeat-headers=1 without external files.
# Uses FFmpeg "-f vob -muxrate 10080000" (ISO/IEC 13818-1 MPEG-2 PS, 00 00 01 BA 44 ...)
# with CBR so every frame (> 2KB) starts in its own PES packet carrying exact 33-bit PTS & DTS.

OUT_PATH="${1:-test.ps}"

if ! command -v ffmpeg >/dev/null 2>&1; then
    echo "ERROR: ffmpeg is required to generate ${OUT_PATH}" >&2
    exit 1
fi

mkdir -p "$(dirname "${OUT_PATH}")"

ffmpeg -hide_banner -loglevel error -y \
    -f lavfi -i "testsrc=duration=10:size=640x360:rate=25" \
    -vf "noise=alls=20:allf=t:all_seed=42" \
    -an \
    -c:v libx264 \
    -profile:v main \
    -pix_fmt yuv420p \
    -g 25 -keyint_min 25 -sc_threshold 0 \
    -bf 2 \
    -b:v 4500k -minrate 4500k -maxrate 4500k -bufsize 4500k \
    -threads 1 \
    -x264-params "repeat-headers=1:annexb=1:b-pyramid=normal:open-gop=0:nal-hrd=cbr" \
    -muxrate 10080000 \
    -f vob \
    "${OUT_PATH}"

if [[ ! -s "${OUT_PATH}" ]]; then
    echo "ERROR: generated PS file is empty: ${OUT_PATH}" >&2
    exit 1
fi

if command -v ffprobe >/dev/null 2>&1; then
    B_COUNT="$(ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${OUT_PATH}" | grep -c '^B' || true)"
    TOTAL_FRAMES="$(ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${OUT_PATH}" | wc -l | tr -d ' ')"
    echo "Generated ${OUT_PATH}: size=$(stat -c%s "${OUT_PATH}")B frames=${TOTAL_FRAMES} b_frames=${B_COUNT}"
    if [[ "${B_COUNT}" -lt 10 ]]; then
        echo "ERROR: expected B-frames in ${OUT_PATH}, got ${B_COUNT}" >&2
        exit 1
    fi
fi
