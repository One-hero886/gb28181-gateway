#!/usr/bin/env bash
set -euo pipefail

# One-click v3 loopback E2E verification for gb28181-gateway + gb_simulator (H.265/H.264 + G.711A).
#
# Act 1 (H.265 + G.711A, ingest = TCP Passive via global rtp_transport="tcp_passive"):
#   1. Deterministic PS generation (generate_test_ps_v3.sh: h265+pcma and h264+pcma)
#   2. RTSP(TCP) 8s copy -> matroska (.mkv; the mpegts muxer rejects raw pcm_alaw):
#      ffprobe hevc + pcm_alaw(8000Hz,1ch), A/V last-pts delta <= 250ms,
#      re-decode 0 errors; RTSP(UDP) 8s dual-track decode-to-null 0 errors
#      (every ffmpeg is wrapped in `timeout -k 5 N` so a hung pull can never stall
#      the whole run — the 30-min watchdog stays a last resort)
#   3. HTTP-FLV on the same live H.265 stream -> 415 + rtsp:// hint, RTSP viewers keep 0 errors
# Act 2 (H.264 + G.711A, same gateway, second simulator):
#   4. Three concurrent consumers: HTTP-FLV default (video-only 0x01, 0 audio tags),
#      HTTP-FLV ?audio=1 (0x05 header + 0x72 PCMA tags + ffprobe pcm_alaw), RTSP(TCP) dual track
#   5. All three: ffmpeg -v error 0 decode errors
# Audit & teardown:
#   6. tshark: dual SETUP (trackID=0/trackID=1), H.265 SDP sprop-vps/sps/pps, rtp.p_type==8, rtcp.pt==200,
#      HTTP 415 responses
#   7. SIGINT graceful exit (gateway + both simulators rc=0), ASan/UBSan 0 reports, ports 100% reclaimed
#   8. Optional --with-regression: full CTest + e2e_verify.sh (v1) + e2e_v2_verify.sh (v2)
#
# h265+pcmu stays optional (generator supports it; the mandatory E2E path is h265+pcma / h264+pcma).
# A single run must finish within E2E_TIMEOUT_SECONDS (default 1800 = 30 min); on timeout the watchdog
# reports the current step name and aborts with cleanup.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_ROOT}/build}"
GATEWAY_BIN="${BUILD_DIR}/gb28181_gateway"
SIM_BIN="${BUILD_DIR}/gb_simulator"

usage() {
    cat <<'EOF'
Usage: bash scripts/e2e_v3_verify.sh [--keep-artifacts] [--no-build] [--with-regression]

Options:
  --keep-artifacts      Keep logs, PS/FLV/MKV files and pcap under the temporary work dir
  --no-build            Skip the automatic cmake build (require existing binaries in BUILD_DIR)
  --with-regression     Also run full CTest + scripts/e2e_verify.sh (v1) + scripts/e2e_v2_verify.sh (v2)
Environment:
  BUILD_DIR             Build directory containing gb28181_gateway and gb_simulator
                       (default: <repo>/build; auto-built with -DENABLE_ASAN=ON, --parallel 2 if missing)
  E2E_TIMEOUT_SECONDS  Hard per-run timeout, default 1800 (30 min); watchdog reports the stuck step
EOF
}

KEEP_ARTIFACTS=0
NO_BUILD=0
WITH_REGRESSION=0
while [[ $# -gt 0 ]]; do
    case "$1" in
        --keep-artifacts) KEEP_ARTIFACTS=1; shift ;;
        --no-build) NO_BUILD=1; shift ;;
        --with-regression) WITH_REGRESSION=1; shift ;;
        -h|--help) usage; exit 0 ;;
        *)
            echo "[FAIL] unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

# Isolated port block (v1 uses 15060/18080/8554-ish defaults, v2 uses 15060/18080/18554/19100-19140).
SIP_PORT=15160
HTTP_PORT=18180
RTSP_PORT=18654
RTP_MIN=19300
RTP_MAX=19340
PASSWORD="12345678"
DEV_NVR="34020000001320000001"
CH1="34020000001310000001"
CH2="34020000001310000002"
PULL_SECONDS=8
FLV_SECONDS=8
HTTP_FLV_MAX_SECONDS=60
E2E_TIMEOUT_SECONDS="${E2E_TIMEOUT_SECONDS:-1800}"
# Per-ffmpeg hard timeouts (seconds) so a hung RTSP pull / decode can never stall
# the script: live pulls get 20s (PULL_SECONDS=8 + slow-machine headroom), file
# re-decodes get 30s. `timeout -k 5 N`: TERM at N, KILL 5s later; rc=124 on timeout.
FFMPEG_NET_TIMEOUT=20
FFMPEG_FILE_TIMEOUT=30

WORK_DIR="$(mktemp -d /tmp/gb28181_e2e_v3.XXXXXX)"
TRACKED_PIDS=()
PASS_ITEMS=()
FAIL_ITEMS=()
STEP_FILE="${WORK_DIR}/step.txt"
WATCHDOG_PID=""

register_pid() {
    TRACKED_PIDS+=("$1")
}

kill_pid_safe() {
    local pid="${1:-}"
    local sig="${2:-TERM}"
    if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
        kill "-${sig}" "${pid}" 2>/dev/null || true
    fi
}

wait_pid_graceful() {
    local pid="$1"
    local timeout_tenths="${2:-40}"
    local i=0
    while kill -0 "${pid}" 2>/dev/null && [[ "${i}" -lt "${timeout_tenths}" ]]; do
        sleep 0.1
        i=$((i + 1))
    done
    if kill -0 "${pid}" 2>/dev/null; then
        kill -9 "${pid}" 2>/dev/null || true
        wait "${pid}" 2>/dev/null || true
        return 1
    fi
    wait "${pid}"
    return $?
}

pass_item() {
    PASS_ITEMS+=("$1")
    echo "[PASS] $1"
}

fail() {
    FAIL_ITEMS+=("$*")
    echo "[FAIL] $*" >&2
    exit 1
}

mark_step() {
    printf '%s' "$1" > "${STEP_FILE}"
    echo "--- step: $1 (${SECONDS}s elapsed)"
}

print_summary() {
    echo ""
    echo "=============== GB28181-GATEWAY V3 E2E ACCEPTANCE REPORT ==============="
    echo "Ports       : SIP=${SIP_PORT} HTTP=${HTTP_PORT} RTSP=${RTSP_PORT} RTP=${RTP_MIN}-${RTP_MAX}"
    echo "Ingest      : tcp_passive (global rtp_transport) | Act1=H.265+G.711A, Act2=H.264+G.711A"
    local item
    for item in "${PASS_ITEMS[@]:-}"; do
        [[ -n "${item}" ]] && echo "[PASS] ${item}"
    done
    for item in "${FAIL_ITEMS[@]:-}"; do
        [[ -n "${item}" ]] && echo "[FAIL] ${item}"
    done
    echo "========================================================================="
}

cleanup() {
    local rc=$?
    trap - EXIT INT TERM
    set +e
    for pid in "${TRACKED_PIDS[@]:-}"; do
        kill_pid_safe "${pid}" TERM
    done
    sleep 0.2
    for pid in "${TRACKED_PIDS[@]:-}"; do
        if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
            kill -9 "${pid}" 2>/dev/null || true
        fi
        if [[ -n "${pid}" ]]; then
            wait "${pid}" 2>/dev/null || true
        fi
    done
    if [[ "${rc}" -ne 0 && "${#FAIL_ITEMS[@]}" -eq 0 ]]; then
        FAIL_ITEMS+=("aborted with exit code ${rc} (last step: $(cat "${STEP_FILE}" 2>/dev/null || echo '?'))")
    fi
    print_summary
    if [[ "${KEEP_ARTIFACTS}" -eq 0 && "${rc}" -eq 0 ]]; then
        echo "[e2e_v3] Work dir removed (use --keep-artifacts to retain: ${WORK_DIR})" >&2
        rm -rf "${WORK_DIR}"
    else
        echo "[e2e_v3] Artifacts preserved in: ${WORK_DIR}" >&2
    fi
    exit "${rc}"
}
trap 'exit 130' INT
trap 'exit 143' TERM
trap cleanup EXIT

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || fail "Missing required tool: $1"
}

# ---------------------------------------------------------------------------
# Python assertion helpers (json / TS / FLV / simulator log)
# ---------------------------------------------------------------------------

json_catalog_ok() {
    python3 - "$@" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
dev_id, ch1, ch2 = sys.argv[2], sys.argv[3], sys.argv[4]
devs = [d for d in data.get("devices", []) if d.get("device_id") == dev_id]
assert len(devs) == 1, f"parent device {dev_id} not uniquely present: {devs}"
chans = sorted(c.get("channel_id") for c in devs[0].get("channels", []))
assert chans == sorted([ch1, ch2]), f"unexpected Catalog channels: {chans}"
assert data.get("streams") == [], f"expected no active streams yet, got {data.get('streams')}"
PY
}

json_ch1_h265_ok() {
    python3 - "$@" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
ch1 = sys.argv[2]
streams = [s for s in data.get("streams", []) if s.get("channel_id") == ch1]
assert len(streams) == 1, f"expected exactly 1 ch1 stream, got {streams}"
s = streams[0]
assert s.get("transport") == "tcp_passive", s
assert s.get("state") == "Streaming", s
assert s.get("video_codec") == "h265", s
assert s.get("audio_codec") == "pcma", s
PY
}

json_ch1_h264_sinks3_ok() {
    python3 - "$@" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
ch1 = sys.argv[2]
streams = [s for s in data.get("streams", []) if s.get("channel_id") == ch1]
assert len(streams) == 1, f"expected exactly 1 ch1 stream, got {streams}"
s = streams[0]
assert s.get("transport") == "tcp_passive", s
assert s.get("state") == "Streaming", s
assert s.get("video_codec") == "h264", s
assert s.get("audio_codec") == "pcma", s
assert s.get("sinks") == 3, f"expected ch1 sinks=3 (FLV default + FLV ?audio=1 + RTSP TCP), got {s.get('sinks')}"
assert int(s.get("ssrc", 0)) > 0, s
PY
}

# A/V dual-track MKV assertions: codecs, sample format, and A/V alignment <= 250ms.
# matroska carries hevc/h264 + pcm_alaw copy (the mpegts muxer rejects raw G.711).
# Matroska streams expose no per-stream duration (N/A), so alignment is measured
# from packet pts: per-track max(pts) is anchored at the ffmpeg -t stop wall clock
# for BOTH tracks, so their delta measures real A/V clock skew (RTCP SR anchored),
# immune to the GOP-burst start offset that would poison a naive duration compare.
assert_av_mkv() {
    python3 - "$@" <<'PY'
import json, subprocess, sys

mkv, expect_v, expect_a = sys.argv[1], sys.argv[2], sys.argv[3]

def probe(args):
    out = subprocess.run(["ffprobe", "-v", "error"] + args + [mkv],
                         capture_output=True, text=True, timeout=30)
    assert out.returncode == 0, out.stderr
    return json.loads(out.stdout)

streams = probe(["-show_entries",
                 "stream=index,codec_type,codec_name,sample_rate,channels",
                 "-of", "json"])["streams"]
v = [s for s in streams if s.get("codec_type") == "video"]
a = [s for s in streams if s.get("codec_type") == "audio"]
assert len(v) == 1, f"expected 1 video stream, got {v}"
assert len(a) == 1, f"expected 1 audio stream, got {a}"
v, a = v[0], a[0]
assert v.get("codec_name") == expect_v, f"video codec {v.get('codec_name')}, expected {expect_v}"
assert a.get("codec_name") == expect_a, f"audio codec {a.get('codec_name')}, expected {expect_a}"
assert str(a.get("sample_rate")) == "8000", a
assert str(a.get("channels")) == "1", a

fmt = probe(["-show_entries", "format=duration", "-of", "json"]).get("format") or {}
fd = float(fmt.get("duration") or 0)
assert fd >= 5.0, f"container duration too short: {fd}"

pkts = probe(["-show_entries", "packet=stream_index,pts_time", "-of", "json"]).get("packets") or []
v_pts = [float(p["pts_time"]) for p in pkts
         if p.get("stream_index") == v.get("index") and p.get("pts_time") not in (None, "N/A")]
a_pts = [float(p["pts_time"]) for p in pkts
         if p.get("stream_index") == a.get("index") and p.get("pts_time") not in (None, "N/A")]

assert v_pts and a_pts, f"missing pts_time in MKV (v_pts={len(v_pts)}, a_pts={len(a_pts)})"
# Check BOTH end-PTS alignment and per-track duration span alignment: -t truncates each output
# stream independently, so span_delta catches A/V clock offset that max(pts) alone could mask.
ev, ea = max(v_pts), max(a_pts)
delta = abs(ev - ea)
v_span = max(v_pts) - min(v_pts)
a_span = max(a_pts) - min(a_pts)
span_delta = abs(v_span - a_span)
assert delta <= 0.25, (f"A/V last-pts delta {delta*1000:.0f}ms > 250ms "
                       f"(v_last={ev:.3f}, a_last={ea:.3f})")
assert v_span >= 5.0, f"video pts span too short: {v_span:.2f}s"
assert a_span >= 5.0, f"audio pts span too short: {a_span:.2f}s"
assert span_delta <= 0.25, (f"A/V span delta {span_delta*1000:.0f}ms > 250ms "
                            f"(v_span={v_span:.3f}s, a_span={a_span:.3f}s)")
assert len(v_pts) >= 100, f"too few video packets: {len(v_pts)}"
assert len(a_pts) >= 40, f"too few audio packets: {len(a_pts)}"
print(f"codecs ok (v={expect_v}, a={expect_a}@8000Hz mono); dur={fd:.2f}s "
      f"pkts v={len(v_pts)} a={len(a_pts)} last_pts_delta={delta*1000:.0f}ms "
      f"span_delta={span_delta*1000:.0f}ms")
PY
}

# FLV byte-level stats: header flag byte (0x01 video-only / 0x05 with audio),
# audio tag count, PCMA sound header byte per audio tag, truncated-tail-safe walk.
flv_stats() {
    python3 - "$@" <<'PY'
import sys

path, = sys.argv[1:]
data = open(path, "rb").read()
if len(data) < 13 or data[:3] != b"FLV":
    print("NO_FLV")
    sys.exit(0)
flag = data[4]
off = 13
audio_tags = 0
pcma_headers = 0
bad_audio_headers = 0
while off + 11 <= len(data):
    size = (data[off + 1] << 16) | (data[off + 2] << 8) | data[off + 3]
    if off + 11 + size + 4 > len(data):
        break  # trailing partial tag from stopping curl mid-stream
    if data[off] == 8 and size >= 1:
        audio_tags += 1
        snd = data[off + 11]
        if snd == 0x72:
            pcma_headers += 1
        else:
            bad_audio_headers += 1
    off += 11 + size + 4
print(f"{flag} {audio_tags} {pcma_headers} {bad_audio_headers}")
PY
}

assert_sim_log_v3() {
    python3 - "$@" <<'PY'
import re, sys
log_path, ch1, expect_transport = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(log_path, encoding="utf-8", errors="replace").read()

transports = {}
call_to_ch = {}
byes = 0
for line in text.splitlines():
    if "event=invite_ok" in line:
        cid = re.search(r"call_id=(\S+)", line)
        c = re.search(r"channel_id=(\S+)", line)
        t = re.search(r"transport=(\S+)", line)
        assert c and t, f"malformed invite_ok line: {line}"
        transports.setdefault(c.group(1), []).append(t.group(1))
        if cid:
            call_to_ch[cid.group(1)] = c.group(1)
    elif "event=bye_received" in line:
        cid = re.search(r"call_id=(\S+)", line)
        c = re.search(r"channel_id=(\S*)", line)
        matched_ch = (c.group(1) if c and c.group(1) else
                      (call_to_ch.get(cid.group(1), "") if cid else ""))
        if matched_ch == ch1:
            byes += 1

seen = transports.get(ch1, [])
assert seen, f"no invite_ok for {ch1} in {log_path}"
bad = [t for t in seen if t != expect_transport]
assert not bad, f"{ch1} invite_ok transports {seen}, expected all {expect_transport}"
assert byes >= 1, f"expected >=1 bye_received for {ch1}, got {byes}"
assert "reason=send_error" not in text, "unexpected send_error in simulator log"
assert "event=catalog_responded" in text, "catalog_responded log missing"
m = re.search(r"event=simulator_stopped[^\n]*tcp_frames_dropped=(\d+)", text)
assert m, "simulator_stopped log with tcp_frames_dropped missing"
assert int(m.group(1)) == 0, f"tcp_frames_dropped={m.group(1)} (expected 0)"
print(f"invite_ok x{len(seen)} ({expect_transport}), bye={byes}, tcp_frames_dropped=0")
PY
}

# ---------------------------------------------------------------------------
# Wait / check helpers
# ---------------------------------------------------------------------------

wait_http_ready() {
    local tries=0
    while [[ "${tries}" -lt 50 ]]; do
        if curl -fsS --max-time 3 "http://127.0.0.1:${HTTP_PORT}/api/streams" >/dev/null 2>&1; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Gateway HTTP port ${HTTP_PORT} did not become ready"
}

wait_catalog_channels() {
    local tries=0
    local body=""
    while [[ "${tries}" -lt 100 ]]; do
        body="$(curl -fsS --max-time 3 "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && json_catalog_ok "${body}" "${DEV_NVR}" "${CH1}" "${CH2}"; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Catalog channels did not appear in /api/streams (expected ${CH1}, ${CH2})"
}

wait_ch1_streaming() {
    # $1 = checker function, $2 = extra arg (unused), loop until checker passes
    local checker="$1"
    local tries=0
    local body=""
    while [[ "${tries}" -lt 120 ]]; do
        body="$(curl -fsS --max-time 3 "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && "${checker}" "${body}" "${CH1}"; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "ch1 stream state did not pass ${checker} in /api/streams"
}

wait_streams_empty() {
    local tries=0
    while [[ "${tries}" -lt 150 ]]; do
        local body
        body="$(curl -fsS --max-time 3 "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && echo "${body}" | grep -q '"streams":\[\]'; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Active streams did not drain to empty after idle timeout"
}

count_bound_ports() {
    local mode="$1"
    local lo="$2"
    local hi="$3"
    local ss_args
    if [[ "${mode}" == "udp" ]]; then
        ss_args="-lunH"
    else
        ss_args="-ltnH"
    fi
    ss "${ss_args}" | awk -v lo="${lo}" -v hi="${hi}" '
        {
            n = split($4, a, ":");
            p = a[n] + 0;
            if (p >= lo && p <= hi) count++;
        }
        END { print count + 0 }
    '
}

assert_ports_zero() {
    local label="$1"
    local mode="$2"
    local lo="$3"
    local hi="$4"
    local bound
    bound="$(count_bound_ports "${mode}" "${lo}" "${hi}")"
    [[ "${bound}" -eq 0 ]] || fail "${label}: expected 0 bound ${mode} ports in ${lo}-${hi}, found ${bound}"
}

assert_all_ports_reclaimed() {
    assert_ports_zero "RTP pool UDP" udp "${RTP_MIN}" "${RTP_MAX}"
    assert_ports_zero "RTP pool TCP" tcp "${RTP_MIN}" "${RTP_MAX}"
    assert_ports_zero "SIP" udp "${SIP_PORT}" "${SIP_PORT}"
    assert_ports_zero "HTTP" tcp "${HTTP_PORT}" "${HTTP_PORT}"
    assert_ports_zero "RTSP" tcp "${RTSP_PORT}" "${RTSP_PORT}"
}

assert_clean_sanitizer_log() {
    local log_file="$1"
    if grep -E "(AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|runtime error:|SUMMARY: .*Sanitizer)" \
        "${log_file}" >/dev/null 2>&1; then
        echo "--- Sanitizer error in ${log_file} ---" >&2
        cat "${log_file}" >&2
        fail "Sanitizer error detected in ${log_file}"
    fi
}

# Truncate a trailing partial FLV tag left by stopping curl mid-stream.
truncate_partial_flv_tag() {
    python3 - "$1" <<'PY'
import sys
p = sys.argv[1]
data = open(p, "rb").read()
if len(data) < 13 or data[:3] != b"FLV":
    sys.exit(0)
off = 13
while off + 11 <= len(data):
    size = (data[off + 1] << 16) | (data[off + 2] << 8) | data[off + 3]
    if off + 11 + size + 4 > len(data):
        break
    off += 11 + size + 4
if off < len(data):
    open(p, "wb").write(data[:off])
PY
}

verify_flv_decode() {
    # $1 flv file, $2 label, $3 require_cts (1/0)
    local flv_file="$1"
    local label="$2"
    local require_cts="${3:-1}"
    local err_log="${WORK_DIR}/${label}_ffmpeg.err"
    [[ -s "${flv_file}" ]] || fail "${label}: FLV file is empty"
    truncate_partial_flv_tag "${flv_file}"
    timeout -k 5 "${FFMPEG_FILE_TIMEOUT}" \
        ffmpeg -nostdin -v error -f flv -i "${flv_file}" -f null - 2>"${err_log}" || \
        fail "${label}: ffmpeg decode failed (124 = timeout killed a hung decode)"
    if [[ -s "${err_log}" ]]; then
        cat "${err_log}" >&2
        fail "${label}: ffmpeg reported decode errors"
    fi
    local frames b_frames nonzero_cts frame_types
    frame_types="$(timeout -k 5 "${FFMPEG_FILE_TIMEOUT}" ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${flv_file}")"
    frames="$(printf '%s\n' "${frame_types}" | wc -l | tr -d ' ')"
    b_frames="$(printf '%s\n' "${frame_types}" | grep -c '^B' || true)"
    nonzero_cts="$(python3 - "${flv_file}" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
off = 13
cnt = 0
while off + 11 <= len(data):
    tag_type = data[off]
    size = (data[off + 1] << 16) | (data[off + 2] << 8) | data[off + 3]
    if off + 11 + size + 4 > len(data):
        break
    if tag_type == 9 and size >= 5 and data[off + 11 + 1] == 1:
        cts = (data[off + 11 + 2] << 16) | (data[off + 11 + 3] << 8) | data[off + 11 + 4]
        if cts != 0:
            cnt += 1
    off += 11 + size + 4
print(cnt)
PY
)"
    [[ "${frames}" -ge 20 ]] || fail "${label}: too few decoded frames (${frames})"
    [[ "${b_frames}" -ge 1 ]] || fail "${label}: expected B-frames in decoded FLV, got ${b_frames}"
    if [[ "${require_cts}" -ne 0 ]]; then
        [[ "${nonzero_cts}" -ge 1 ]] || fail "${label}: expected non-zero FLV CompositionTime tags, got ${nonzero_cts}"
    fi
    echo "${frames} ${b_frames} ${nonzero_cts}"
}

tshark_has_field() {
    tshark -G fields 2>/dev/null | awk -F'\t' -v name="$1" '
        {
            if ($3 == name) { found = 1 }
        }
        END { exit(found ? 0 : 1) }
    '
}

wait_sim_catalog_responded() {
    local sim_log="$1"
    local tries=0
    while [[ "${tries}" -lt 100 ]]; do
        if [[ -f "${sim_log}" ]] && grep -q "event=catalog_responded" "${sim_log}" 2>/dev/null; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Simulator did not log event=catalog_responded in ${sim_log}"
}

start_simulator() {
    # $1 ps file, $2 log path; sets SIM_PID
    "${SIM_BIN}" \
        --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
        --device-id "${DEV_NVR}" --password "${PASSWORD}" \
        --ps-file "$1" --fps 25 --channels 2 \
        --keepalive-ms 2000 \
        2>"$2" &
    SIM_PID=$!
    register_pid "${SIM_PID}"
}

# ---------------------------------------------------------------------------
# [0/11] Preflight, watchdog, build
# ---------------------------------------------------------------------------

mark_step "preflight"

for tool in ffmpeg ffprobe curl tcpdump tshark python3 ss cmake; do
    require_cmd "${tool}"
done

if [[ "${NO_BUILD}" -eq 0 ]]; then
    if [[ ! -x "${GATEWAY_BIN}" || ! -x "${SIM_BIN}" ]]; then
        echo "=== [0/11] Binaries missing in ${BUILD_DIR}: building (ASan/UBSan, --parallel 2) ==="
        cmake -S "${REPO_ROOT}" -B "${BUILD_DIR}" -DENABLE_ASAN=ON || fail "cmake configure failed"
        # Remote hard constraint: explicit -j1/-j2 only (2-core 1.6GiB ECS, 0 swap).
        cmake --build "${BUILD_DIR}" --parallel 2 || fail "cmake build failed (-j2)"
    fi
fi
[[ -x "${GATEWAY_BIN}" ]] || fail "Missing executable: ${GATEWAY_BIN} (build with: cmake --build ${BUILD_DIR} --parallel 2)"
[[ -x "${SIM_BIN}" ]] || fail "Missing executable: ${SIM_BIN}"

# Watchdog: hard 30-min cap; on expiry reports the current step and aborts (cleanup still runs).
# Trap TERM/INT inside the watchdog subshell to kill its child `sleep` immediately so an orphaned
# `sleep` never holds SSH stdout/stderr pipes open after the script exits.
(
    sleep_pid=""
    trap '[[ -n "${sleep_pid}" ]] && kill "${sleep_pid}" 2>/dev/null || true; exit 0' TERM INT
    sleep "${E2E_TIMEOUT_SECONDS}" &
    sleep_pid=$!
    wait "${sleep_pid}" || exit 0
    echo "[FAIL] e2e_v3_verify timed out after ${E2E_TIMEOUT_SECONDS}s at step: $(cat "${STEP_FILE}" 2>/dev/null || echo '?')" >&2
    kill -INT $$
) &
WATCHDOG_PID=$!
register_pid "${WATCHDOG_PID}"

# ---------------------------------------------------------------------------
# [1/11] Deterministic PS samples + isolated gateway config
# ---------------------------------------------------------------------------

mark_step "generate-samples"

PS_H265="${WORK_DIR}/test_v3_h265_pcma.ps"
PS_H264="${WORK_DIR}/test_v3_h264_pcma.ps"
GW_CFG="${WORK_DIR}/gateway_e2e_v3.toml"
GW_LOG="${WORK_DIR}/gateway.log"
SIM1_LOG="${WORK_DIR}/simulator_h265.log"
SIM2_LOG="${WORK_DIR}/simulator_h264.log"
PCAP_FILE="${WORK_DIR}/e2e_v3_capture.pcap"
TCPDUMP_LOG="${WORK_DIR}/tcpdump.log"

bash "${SCRIPT_DIR}/generate_test_ps_v3.sh" h265+pcma "${PS_H265}"
bash "${SCRIPT_DIR}/generate_test_ps_v3.sh" h264+pcma "${PS_H264}"
[[ -s "${PS_H265}" ]] || fail "H.265+G.711A PS sample missing: ${PS_H265}"
[[ -s "${PS_H264}" ]] || fail "H.264+G.711A PS sample missing: ${PS_H264}"

cat > "${GW_CFG}" <<EOF
[sip]
sip_ip = "127.0.0.1"
sip_port = ${SIP_PORT}
sip_domain = "3402000000"
sip_id = "34020000002000000001"
public_ip = "127.0.0.1"
password = "${PASSWORD}"
keepalive_timeout_ms = 90000
nonce_ttl_ms = 30000
catalog_refresh_ms = 0

[rtp]
rtp_transport = "tcp_passive"
rtp_port_min = ${RTP_MIN}
rtp_port_max = ${RTP_MAX}
rtp_reorder_window = 64
rtp_reorder_timeout_ms = 40

[stream]
invite_timeout_ms = 2000
upstream_timeout_ms = 3000
idle_timeout_ms = 1000

[http]
http_port = ${HTTP_PORT}
slow_client_max_bytes = 4194304

[rtsp]
rtsp_port = ${RTSP_PORT}
rtsp_udp_session_timeout_ms = 5000
EOF
pass_item "PS samples generated (h265+pcma, h264+pcma; deterministic, B-frames, 20ms audio PES); \
isolated config ${GW_CFG##*/} with global rtp_transport=tcp_passive"

# ---------------------------------------------------------------------------
# [2/11] Start capture + gateway + simulator act 1 (H.265)
# ---------------------------------------------------------------------------

mark_step "start-act1"

# Capture ALL loopback UDP (SIP + RTSP-UDP RTP/RTCP on ffmpeg's dynamic ports)
# but only the relevant TCP ports (avoid FLV data streams bloating the pcap).
CAPTURE_FILTER="udp or (tcp port ${HTTP_PORT} or tcp port ${RTSP_PORT} or tcp portrange ${RTP_MIN}-${RTP_MAX})"
tcpdump -i lo -U -s 0 -w "${PCAP_FILE}" "${CAPTURE_FILTER}" 2>"${TCPDUMP_LOG}" &
TCPDUMP_PID=$!
register_pid "${TCPDUMP_PID}"
sleep 0.3

"${GATEWAY_BIN}" -c "${GW_CFG}" 2>"${GW_LOG}" &
GW_PID=$!
register_pid "${GW_PID}"
wait_http_ready

start_simulator "${PS_H265}" "${SIM1_LOG}"
wait_catalog_channels
pass_item "Act 1 gateway (SIP=${SIP_PORT} HTTP=${HTTP_PORT} RTSP=${RTSP_PORT}) + simulator H.265+G.711A; \
Catalog: 2 channels, streams=[]"

# ---------------------------------------------------------------------------
# [3/11] Act 1: RTSP(TCP) dual-track 8s copy + RTSP(UDP) 8s decode + HTTP-FLV 415 isolation
# ---------------------------------------------------------------------------

mark_step "act1-rtsp-415"

AV1_MKV="${WORK_DIR}/act1_h265_av.mkv"
AV1_ERR="${WORK_DIR}/act1_rtsp_tcp_copy.err"

# RTSP(TCP) triggers the INVITE (ingest = tcp_passive from global config) and records 8s
# dual-track. matroska is the only stock container carrying hevc/h264 + pcm_alaw -c copy
# (the mpegts muxer rejects raw G.711). -fflags +nobuffer avoids FFmpeg 6.1's rtpdec +
# AVSTREAM_PARSE_FULL probe-queue emitting packet #0 with pts=dts=AV_NOPTS_VALUE (which
# matroska rejects with EINVAL on interleaved write). timeout guards against a hung pull.
timeout -k 5 "${FFMPEG_NET_TIMEOUT}" \
    ffmpeg -nostdin -v error -fflags +nobuffer -rtsp_transport tcp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${PULL_SECONDS}" -map 0:v:0 -map 0:a:0 -c copy -f matroska \
    "${AV1_MKV}" 2>"${AV1_ERR}" &
RTSP_TCP_COPY_PID=$!
register_pid "${RTSP_TCP_COPY_PID}"

wait_ch1_streaming json_ch1_h265_ok
pass_item "Act 1 ch1 stream: transport=tcp_passive state=Streaming video_codec=h265 audio_codec=pcma"

# RTSP(UDP) dual-track live decode (also the source of rtp.pt==8 / rtcp.pt==200 pcap evidence).
RTSP_UDP_ERR="${WORK_DIR}/act1_rtsp_udp.err"
timeout -k 5 "${FFMPEG_NET_TIMEOUT}" \
    ffmpeg -nostdin -v error -rtsp_transport udp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${PULL_SECONDS}" -f null - 2>"${RTSP_UDP_ERR}" &
RTSP_UDP_PID=$!
register_pid "${RTSP_UDP_PID}"
sleep 1

# HTTP-FLV on the same live H.265 stream: must answer 415 + rtsp:// hint, RTSP viewers unaffected.
FLV415_BODY="${WORK_DIR}/act1_415_body.txt"
FLV415_CODE="$(curl -sS --max-time 25 -o "${FLV415_BODY}" -w '%{http_code}' \
    "http://127.0.0.1:${HTTP_PORT}/live/${CH1}.flv" 2>"${WORK_DIR}/act1_415_curl.err" || echo curl_rc=$?)"
[[ "${FLV415_CODE}" == "415" ]] || \
    fail "Act 1 HTTP-FLV on H.265 stream: expected HTTP 415, got '${FLV415_CODE}' (body: $(head -c 200 "${FLV415_BODY}" 2>/dev/null))"
grep -q "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" "${FLV415_BODY}" || \
    fail "Act 1 415 body missing rtsp:// hint (got: $(head -c 200 "${FLV415_BODY}"))"
pass_item "Act 1 HTTP-FLV 415 isolation: HTTP 415 + rtsp://127.0.0.1:${RTSP_PORT}/live/<ch> hint in body"

# The 415 viewer must not disturb the concurrent RTSP audience: both ffmpeg jobs exit 0, stderr empty.
if ! wait "${RTSP_TCP_COPY_PID}"; then
    cat "${AV1_ERR}" >&2 || true
    fail "Act 1 RTSP(TCP) copy exited non-zero after concurrent 415 request"
fi
if [[ -s "${AV1_ERR}" ]]; then
    cat "${AV1_ERR}" >&2
    fail "Act 1 RTSP(TCP) copy -v error reported errors after concurrent 415 request"
fi
if ! wait "${RTSP_UDP_PID}"; then
    cat "${RTSP_UDP_ERR}" >&2 || true
    fail "Act 1 RTSP(UDP) decode exited non-zero"
fi
if [[ -s "${RTSP_UDP_ERR}" ]]; then
    cat "${RTSP_UDP_ERR}" >&2
    fail "Act 1 RTSP(UDP) -v error reported decode errors"
fi
pass_item "Act 1 RTSP viewers unaffected by 415: RTSP(TCP) copy and RTSP(UDP) decode rc=0, stderr empty (0 errors)"

AV1_PROBE="$(assert_av_mkv "${AV1_MKV}" hevc pcm_alaw)" || fail "Act 1 MKV assertions failed (codec/duration)"
pass_item "Act 1 ffprobe: ${AV1_PROBE}"

# Re-decode the recorded MKV end-to-end: 0 decode errors on the full dual-track file.
AV1_MKV_ERR="${WORK_DIR}/act1_mkv_decode.err"
timeout -k 5 "${FFMPEG_FILE_TIMEOUT}" \
    ffmpeg -nostdin -v error -i "${AV1_MKV}" -f null - 2>"${AV1_MKV_ERR}" || \
    fail "Act 1 MKV re-decode exited non-zero (124 = timeout killed a hung decode)"
if [[ -s "${AV1_MKV_ERR}" ]]; then
    cat "${AV1_MKV_ERR}" >&2
    fail "Act 1 MKV re-decode reported errors"
fi
pass_item "Act 1 dual-track MKV re-decode: 0 errors (hevc + pcm_alaw)"

# ---------------------------------------------------------------------------
# [4/11] Act 1 teardown: streams drain, simulator #1 SIGINT
# ---------------------------------------------------------------------------

mark_step "act1-teardown"

wait_streams_empty
sleep 0.2
kill -INT "${SIM_PID}"
wait_pid_graceful "${SIM_PID}" 40 || fail "Simulator #1 failed graceful SIGINT exit (rc != 0)"
assert_clean_sanitizer_log "${SIM1_LOG}"
SIM1_SUMMARY="$(assert_sim_log_v3 "${SIM1_LOG}" "${CH1}" tcp_passive)" || \
    fail "Act 1 simulator log assertions failed"
pass_item "Act 1 teardown: streams=[] after idle; simulator #1 SIGINT rc=0, sanitizer clean; ${SIM1_SUMMARY}"

# ---------------------------------------------------------------------------
# [5/11] Act 2: simulator #2 (H.264+G.711A) on the same gateway/device
# ---------------------------------------------------------------------------

mark_step "start-act2"

start_simulator "${PS_H264}" "${SIM2_LOG}"
# Act 1 simulator #1 exited without unregistering so DEV_NVR stays online until #2 re-registers
# on its new UDP port; wait for #2's own REGISTER + Catalog response before pulling Act 2 streams.
wait_sim_catalog_responded "${SIM2_LOG}"
wait_catalog_channels
pass_item "Act 2 simulator H.264+G.711A registered (same device ${DEV_NVR}); Catalog refreshed"

# ---------------------------------------------------------------------------
# [6/11] Act 2: three concurrent consumers (FLV default / FLV ?audio=1 / RTSP TCP dual track)
# ---------------------------------------------------------------------------

mark_step "act2-three-consumers"

CH_FLV_VONLY="${WORK_DIR}/act2_flv_vonly.flv"
CH_FLV_AV="${WORK_DIR}/act2_flv_av.flv"
AV2_MKV="${WORK_DIR}/act2_h264_av.mkv"
AV2_ERR="${WORK_DIR}/act2_rtsp_tcp_copy.err"

curl -sS --max-time "${HTTP_FLV_MAX_SECONDS}" \
    "http://127.0.0.1:${HTTP_PORT}/live/${CH1}.flv" \
    -o "${CH_FLV_VONLY}" 2>"${WORK_DIR}/act2_curl_vonly.err" &
CURL_VONLY_PID=$!
register_pid "${CURL_VONLY_PID}"

curl -sS --max-time "${HTTP_FLV_MAX_SECONDS}" \
    "http://127.0.0.1:${HTTP_PORT}/live/${CH1}.flv?audio=1" \
    -o "${CH_FLV_AV}" 2>"${WORK_DIR}/act2_curl_av.err" &
CURL_AV_PID=$!
register_pid "${CURL_AV_PID}"

timeout -k 5 "${FFMPEG_NET_TIMEOUT}" \
    ffmpeg -nostdin -v error -fflags +nobuffer -rtsp_transport tcp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${PULL_SECONDS}" -map 0:v:0 -map 0:a:0 -c copy -f matroska \
    "${AV2_MKV}" 2>"${AV2_ERR}" &
RTSP2_COPY_PID=$!
register_pid "${RTSP2_COPY_PID}"

wait_ch1_streaming json_ch1_h264_sinks3_ok
pass_item "Act 2 ch1 concurrent: transport=tcp_passive state=Streaming video_codec=h264 audio_codec=pcma sinks=3"

sleep "${FLV_SECONDS}"

# Stop HTTP-FLV clients with SIGTERM (background jobs ignore SIGINT under non-interactive bash).
kill -TERM "${CURL_VONLY_PID}" 2>/dev/null || true
wait_pid_graceful "${CURL_VONLY_PID}" 30 || true
kill -TERM "${CURL_AV_PID}" 2>/dev/null || true
wait_pid_graceful "${CURL_AV_PID}" 30 || true

if ! wait "${RTSP2_COPY_PID}"; then
    cat "${AV2_ERR}" >&2 || true
    fail "Act 2 RTSP(TCP) copy exited non-zero"
fi
if [[ -s "${AV2_ERR}" ]]; then
    cat "${AV2_ERR}" >&2
    fail "Act 2 RTSP(TCP) copy -v error reported errors"
fi

# FLV default: pure video only (header 0x01, zero audio tags), 0 decode errors, B-frames, CTS.
FLV_VONLY_STATS="$(flv_stats "${CH_FLV_VONLY}")"
read -r FLV_VONLY_FLAG FLV_VONLY_ATAGS FLV_VONLY_PCMA FLV_VONLY_BAD <<< "${FLV_VONLY_STATS}"
[[ "${FLV_VONLY_FLAG}" == "0x01" || "${FLV_VONLY_FLAG}" == "1" ]] || \
    fail "Act 2 FLV default: header flag byte ${FLV_VONLY_FLAG}, expected 0x01 (video-only)"
[[ "${FLV_VONLY_ATAGS}" == "0" ]] || \
    fail "Act 2 FLV default: ${FLV_VONLY_ATAGS} audio tags, expected 0"
FLV_VONLY_DEC="$(verify_flv_decode "${CH_FLV_VONLY}" act2_flv_vonly 1)"
read -r FLV_VONLY_FRAMES FLV_VONLY_B FLV_VONLY_CTS <<< "${FLV_VONLY_DEC}"
pass_item "Act 2 HTTP-FLV default: header 0x01, 0 audio tags, decode 0 errors, \
frames=${FLV_VONLY_FRAMES} B=${FLV_VONLY_B} CTS=${FLV_VONLY_CTS}"

# FLV ?audio=1: header 0x05, PCMA 0x72 audio tags, ffprobe pcm_alaw, 0 decode errors.
FLV_AV_STATS="$(flv_stats "${CH_FLV_AV}")"
read -r FLV_AV_FLAG FLV_AV_ATAGS FLV_AV_PCMA FLV_AV_BAD <<< "${FLV_AV_STATS}"
[[ "${FLV_AV_FLAG}" == "0x05" || "${FLV_AV_FLAG}" == "5" ]] || \
    fail "Act 2 FLV ?audio=1: header flag byte ${FLV_AV_FLAG}, expected 0x05 (audio+video)"
[[ "${FLV_AV_ATAGS}" -ge 100 ]] || \
    fail "Act 2 FLV ?audio=1: too few audio tags (${FLV_AV_ATAGS}, expected >=100 for ~8s)"
[[ "${FLV_AV_BAD}" == "0" ]] || \
    fail "Act 2 FLV ?audio=1: ${FLV_AV_BAD} audio tags with wrong sound header (expected 0x72 PCMA)"
FLV_AV_CODEC="$(timeout -k 5 "${FFMPEG_FILE_TIMEOUT}" ffprobe -v error -select_streams a:0 -show_entries stream=codec_name -of default=nw=1:nk=1 "${CH_FLV_AV}")"
[[ "${FLV_AV_CODEC}" == "pcm_alaw" ]] || \
    fail "Act 2 FLV ?audio=1: ffprobe audio codec '${FLV_AV_CODEC}', expected pcm_alaw"
FLV_AV_DEC="$(verify_flv_decode "${CH_FLV_AV}" act2_flv_av 1)"
read -r FLV_AV_FRAMES FLV_AV_B FLV_AV_CTS <<< "${FLV_AV_DEC}"
pass_item "Act 2 HTTP-FLV ?audio=1: header 0x05, audio_tags=${FLV_AV_ATAGS} (0x72 PCMA), \
ffprobe pcm_alaw, decode 0 errors, frames=${FLV_AV_FRAMES} B=${FLV_AV_B}"

# RTSP dual track: ffprobe h264+pcm_alaw + A/V alignment + 0-error re-decode.
AV2_PROBE="$(assert_av_mkv "${AV2_MKV}" h264 pcm_alaw)" || fail "Act 2 MKV assertions failed (codec/duration)"
AV2_MKV_ERR="${WORK_DIR}/act2_mkv_decode.err"
timeout -k 5 "${FFMPEG_FILE_TIMEOUT}" \
    ffmpeg -nostdin -v error -i "${AV2_MKV}" -f null - 2>"${AV2_MKV_ERR}" || \
    fail "Act 2 MKV re-decode exited non-zero (124 = timeout killed a hung decode)"
if [[ -s "${AV2_MKV_ERR}" ]]; then
    cat "${AV2_MKV_ERR}" >&2
    fail "Act 2 MKV re-decode reported errors"
fi
pass_item "Act 2 RTSP dual track: ${AV2_PROBE}; MKV re-decode 0 errors"

# ---------------------------------------------------------------------------
# [7/11] Act 2 teardown + gateway SIGINT
# ---------------------------------------------------------------------------

mark_step "act2-teardown"

wait_streams_empty
sleep 0.2
kill -INT "${SIM_PID}"
wait_pid_graceful "${SIM_PID}" 40 || fail "Simulator #2 failed graceful SIGINT exit (rc != 0)"
assert_clean_sanitizer_log "${SIM2_LOG}"
SIM2_SUMMARY="$(assert_sim_log_v3 "${SIM2_LOG}" "${CH1}" tcp_passive)" || \
    fail "Act 2 simulator log assertions failed"
pass_item "Act 2 teardown: streams=[] after idle; simulator #2 SIGINT rc=0, sanitizer clean; ${SIM2_SUMMARY}"

# Stop capture before SIGINT so the pcap stays focused on the lifecycle traffic.
kill -TERM "${TCPDUMP_PID}" 2>/dev/null || true
wait_pid_graceful "${TCPDUMP_PID}" 30 || true

kill -INT "${GW_PID}"
wait_pid_graceful "${GW_PID}" 50 || fail "Gateway failed graceful SIGINT exit (rc != 0)"
assert_clean_sanitizer_log "${GW_LOG}"
pass_item "Gateway SIGINT exit code 0; sanitizer log clean (ASan/UBSan 0 leaks, 0 reports)"

# ---------------------------------------------------------------------------
# [8/11] Port reclamation (100%)
# ---------------------------------------------------------------------------

mark_step "port-reclaim"

assert_all_ports_reclaimed
pass_item "Ports 100% reclaimed: 0 bound in RTP ${RTP_MIN}-${RTP_MAX} (UDP+TCP), SIP ${SIP_PORT}, HTTP ${HTTP_PORT}, RTSP ${RTSP_PORT}"

# ---------------------------------------------------------------------------
# [9/11] tshark protocol audit: dual SETUP, H.265 SDP, PT=8, RTCP SR, HTTP 415
# ---------------------------------------------------------------------------

mark_step "tshark-audit"

[[ -s "${PCAP_FILE}" ]] || fail "Capture pcap is empty: ${PCAP_FILE}"

SIP_PCAP="${WORK_DIR}/sip.pcap"
RTSP_PCAP="${WORK_DIR}/rtsp.pcap"
HTTP_PCAP="${WORK_DIR}/http.pcap"
tcpdump -r "${PCAP_FILE}" -w "${SIP_PCAP}" "udp port ${SIP_PORT}" 2>/dev/null
tcpdump -r "${PCAP_FILE}" -w "${RTSP_PCAP}" "tcp port ${RTSP_PORT}" 2>/dev/null
tcpdump -r "${PCAP_FILE}" -w "${HTTP_PCAP}" "tcp port ${HTTP_PORT}" 2>/dev/null

# --- RTSP dual SETUP with trackID=0 and trackID=1 ---
RTSP_SETUP_OPTS=(-o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp")
if tshark_has_field "rtsp.url"; then
    SETUP_URIS="$(tshark -r "${RTSP_PCAP}" "${RTSP_SETUP_OPTS[@]}" -Y 'rtsp.method == "SETUP"' \
        -T fields -e rtsp.url 2>/dev/null || true)"
else
    SETUP_URIS="$(tshark -r "${RTSP_PCAP}" "${RTSP_SETUP_OPTS[@]}" -Y 'rtsp.method == "SETUP"' -V 2>/dev/null \
        | grep -o 'rtsp://[^ ]*trackID=[01]' || true)"
fi
SETUP_TOTAL="$(printf '%s\n' "${SETUP_URIS}" | grep -c 'trackID=' || true)"
SETUP_T0="$(printf '%s\n' "${SETUP_URIS}" | grep -c 'trackID=0' || true)"
SETUP_T1="$(printf '%s\n' "${SETUP_URIS}" | grep -c 'trackID=1' || true)"
[[ "${SETUP_T0}" -ge 2 && "${SETUP_T1}" -ge 2 ]] || \
    fail "tshark: RTSP dual SETUP missing (trackID=0 x${SETUP_T0}, trackID=1 x${SETUP_T1}, total ${SETUP_TOTAL})"

# --- H.265 SDP: sprop-vps / sprop-sps / sprop-pps (DESCRIBE 200 body) ---
RTSP_SDP_TEXT="$(tshark -r "${RTSP_PCAP}" "${RTSP_SETUP_OPTS[@]}" -Y 'rtsp' -V 2>/dev/null \
    | grep -E 'sprop-vps=|sprop-sps=|sprop-pps=|sprop-parameter-sets=|PCMA/8000|trackID=[01]' || true)"
for needle in "sprop-vps=" "sprop-sps=" "sprop-pps=" "sprop-parameter-sets=" "PCMA/8000"; do
    grep -q -- "${needle}" <<< "${RTSP_SDP_TEXT}" || fail "tshark: RTSP SDP missing ${needle}"
done
pass_item "tshark RTSP: dual SETUP trackID=0 x${SETUP_T0} + trackID=1 x${SETUP_T1}; SDP has \
sprop-vps/sps/pps (H.265), sprop-parameter-sets (H.264), PCMA/8000"

# Collect negotiated UDP client_port pairs from RTSP SETUP for explicit RTP/RTCP decoding.
CLIENT_PORTS="$(tshark -r "${RTSP_PCAP}" "${RTSP_SETUP_OPTS[@]}" -Y 'rtsp.method == "SETUP"' -V 2>/dev/null \
    | grep -Eo 'client_port=[0-9]+-[0-9]+' | grep -Eo '[0-9]+' || true)"
MEDIA_DECODE_ARGS=(-d "tcp.port==${RTSP_PORT},rtsp")
if [[ -n "${CLIENT_PORTS}" ]]; then
    while read -r p; do
        [[ -n "${p}" ]] && MEDIA_DECODE_ARGS+=(-d "udp.port==${p},rtp")
    done < <(printf '%s\n' "${CLIENT_PORTS}" | awk 'NR%2==1')
    while read -r p; do
        [[ -n "${p}" ]] && MEDIA_DECODE_ARGS+=(-d "udp.port==${p},rtcp")
    done < <(printf '%s\n' "${CLIENT_PORTS}" | awk 'NR%2==0')
fi

# --- PCMA RTP PT=8 (audio track media) ---
RTP_PT8_COUNT=0
if tshark_has_field "rtp.p_type"; then
    RTP_PT8_COUNT="$(tshark -r "${PCAP_FILE}" "${MEDIA_DECODE_ARGS[@]}" -Y 'rtp.p_type == 8' 2>/dev/null \
        | wc -l | tr -d ' ' || echo 0)"
fi
if [[ "${RTP_PT8_COUNT}" -eq 0 ]]; then
    # Fallback: scan UDP payloads for 20ms PCMA RTP (12B header + 160B payload = 172B, V=2, PT=8).
    RTP_PT8_COUNT="$(tshark -r "${PCAP_FILE}" -Y 'udp' -T fields -e udp.payload 2>/dev/null \
        | python3 -c '
import sys
n = 0
for line in sys.stdin:
    h = "".join(ch for ch in line.strip() if ch in "0123456789abcdefABCDEF")
    if len(h) != 344:
        continue
    b0 = int(h[0:2], 16)
    b1 = int(h[2:4], 16)
    if (b0 >> 6) == 2 and (b1 & 0x7F) == 8:
        n += 1
print(n)
' || echo 0)"
fi
[[ "${RTP_PT8_COUNT}" -ge 20 ]] || \
    fail "tshark: PCMA RTP PT=8 packets ${RTP_PT8_COUNT}, expected >=20"

# --- RTCP SR PT=200 ---
RTCP_SR_COUNT=0
if tshark_has_field "rtcp.pt"; then
    RTCP_SR_COUNT="$(tshark -r "${PCAP_FILE}" "${MEDIA_DECODE_ARGS[@]}" -Y 'rtcp.pt == 200' 2>/dev/null \
        | wc -l | tr -d ' ' || echo 0)"
fi
if [[ "${RTCP_SR_COUNT}" -eq 0 ]]; then
    # Fallback: scan UDP payloads for exact 28B RTCP SR (V=2, RC=0, PT=200, length=6).
    RTCP_SR_COUNT="$(tshark -r "${PCAP_FILE}" -Y 'udp' -T fields -e udp.payload 2>/dev/null \
        | python3 -c '
import sys
n = 0
for line in sys.stdin:
    h = "".join(ch for ch in line.strip() if ch in "0123456789abcdefABCDEF")
    if len(h) != 56:
        continue
    if h[0:4].lower() == "80c8" and h[4:8].lower() == "0006":
        n += 1
print(n)
' || echo 0)"
fi
[[ "${RTCP_SR_COUNT}" -ge 2 ]] || \
    fail "tshark: RTCP SR (PT=200) packets ${RTCP_SR_COUNT}, expected >=2 (first-frame + 5s)"
pass_item "tshark media: PCMA RTP PT=8 packets=${RTP_PT8_COUNT} (>=20); RTCP SR PT=200 \
packets=${RTCP_SR_COUNT} (>=2)"

# --- HTTP 415 responses for the H.265 FLV request ---
HTTP_415_COUNT=0
if tshark_has_field "http.response.code"; then
    HTTP_415_COUNT="$(tshark -r "${HTTP_PCAP}" \
        -o tcp.desegment_tcp_streams:FALSE -o http.desegment_body:FALSE \
        -d "tcp.port==${HTTP_PORT},http" \
        -Y 'http.response.code == 415' -T fields -e http.response.code 2>/dev/null \
        | grep -c '^415' || true)"
fi
[[ "${HTTP_415_COUNT}" -ge 1 ]] || \
    fail "tshark: expected >=1 HTTP 415 response for H.265 FLV request, got ${HTTP_415_COUNT}"
pass_item "tshark HTTP: ${HTTP_415_COUNT} x 415 responses for H.265 HTTP-FLV request"

# ---------------------------------------------------------------------------
# [10/11] Optional full regression (CTest + v1 + v2)
# ---------------------------------------------------------------------------

if [[ "${WITH_REGRESSION}" -eq 1 ]]; then
    mark_step "regression"
    ctest --test-dir "${BUILD_DIR}" --output-on-failure -j2 || fail "CTest full suite failed"
    pass_item "CTest full suite green (incl. v3 unit tests)"
    bash "${SCRIPT_DIR}/e2e_verify.sh" || fail "v1 e2e_verify.sh regression failed"
    pass_item "v1 e2e_verify.sh regression green"
    bash "${SCRIPT_DIR}/e2e_v2_verify.sh" || fail "v2 e2e_v2_verify.sh regression failed"
    pass_item "v2 e2e_v2_verify.sh regression green"
fi

# ---------------------------------------------------------------------------
# [11/11] Done
# ---------------------------------------------------------------------------

mark_step "done"
echo "All v3 E2E assertions passed."
exit 0
