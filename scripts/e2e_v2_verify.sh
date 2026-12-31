#!/usr/bin/env bash
set -euo pipefail

# One-click v2 loopback E2E verification for gb28181-gateway + gb_simulator:
#   1. Deterministic B-frame MPEG-PS generation + isolated temporary gateway config
#   2. SIP Digest REGISTER + Keepalive + Catalog query / 2-fragment response -> 2 channels discovered
#   3. Channel 1: HTTP-FLV ?transport=tcp (RTP over TCP Passive) + concurrent RTSP(TCP) + RTSP(UDP) -> sinks=3
#      Channel 2: default UDP HTTP-FLV concurrently, proving per-channel isolation
#   4. ffmpeg -v error 0 decode errors + B-frames for ch1/ch2/rtsp_tcp/rtsp_udp FLV outputs
#   5. Idle BYE teardown: per-channel BYE, streams=[], RTP/TCP port range fully reclaimed
#   6. SIGINT graceful exit (gateway + simulator rc=0, 0 sanitizer errors/leaks)
#   7. tshark audit: Catalog XML, TCP Passive/UDP SDP, RFC 4571 frames, RTSP, HTTP-FLV Chunked
#
# D3: this script is E2E only; the full unit-test suite is run separately during acceptance.
# D4: ch1 starts with HTTP-FLV ?transport=tcp, then RTSP TCP/UDP join without query; ch2 uses UDP.

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_ROOT}/build}"
GATEWAY_BIN="${BUILD_DIR}/gb28181_gateway"
SIM_BIN="${BUILD_DIR}/gb_simulator"

usage() {
    cat <<'EOF'
Usage: bash scripts/e2e_v2_verify.sh [--keep-artifacts] [--tcp-framing <normal|coalesce|split>]

Options:
  --keep-artifacts                 Keep logs, FLV files and pcap under the temporary work dir
  --tcp-framing <mode>             Simulator --tcp-framing mode: normal (default) | coalesce | split
                                   Passed directly as a simulator command-line argument.
Environment:
  BUILD_DIR                        Build directory containing gb28181_gateway and gb_simulator
                                   (default: <repo>/build)
EOF
}

KEEP_ARTIFACTS=0
TCP_FRAMING="normal"
while [[ $# -gt 0 ]]; do
    case "$1" in
        --keep-artifacts)
            KEEP_ARTIFACTS=1
            shift
            ;;
        --tcp-framing)
            if [[ $# -lt 2 ]]; then
                echo "[FAIL] missing value after --tcp-framing" >&2
                exit 2
            fi
            TCP_FRAMING="$2"
            shift 2
            ;;
        --tcp-framing=*)
            TCP_FRAMING="${1#*=}"
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "[FAIL] unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done
case "${TCP_FRAMING}" in
    normal|coalesce|split) ;;
    *)
        echo "[FAIL] invalid --tcp-framing (expected normal|coalesce|split): ${TCP_FRAMING}" >&2
        exit 2
        ;;
esac

SIP_PORT=15060
HTTP_PORT=18080
RTSP_PORT=18554
RTP_MIN=19100
RTP_MAX=19140
PASSWORD="12345678"
DEV_NVR="34020000001320000001"
CH1="34020000001310000001"
CH2="34020000001310000002"
RTSP_DECODE_SECONDS=4
RTSP_STATS_SECONDS=4
HTTP_FLV_MAX_SECONDS=60

WORK_DIR="$(mktemp -d /tmp/gb28181_e2e_v2.XXXXXX)"
TRACKED_PIDS=()
PASS_ITEMS=()
FAIL_ITEMS=()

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

print_summary() {
    echo ""
    echo "=============== GB28181-GATEWAY V2 E2E ACCEPTANCE REPORT ==============="
    echo "TCP framing : ${TCP_FRAMING}"
    echo "Ports       : SIP=${SIP_PORT} HTTP=${HTTP_PORT} RTSP=${RTSP_PORT} RTP=${RTP_MIN}-${RTP_MAX}"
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
        FAIL_ITEMS+=("aborted with exit code ${rc}")
    fi
    print_summary
    if [[ "${KEEP_ARTIFACTS}" -eq 0 && "${rc}" -eq 0 ]]; then
        echo "[e2e_v2] Work dir removed (use --keep-artifacts to retain: ${WORK_DIR})" >&2
        rm -rf "${WORK_DIR}"
    else
        echo "[e2e_v2] Artifacts preserved in: ${WORK_DIR}" >&2
    fi
    exit "${rc}"
}
trap 'exit 130' INT
trap 'exit 143' TERM
trap cleanup EXIT

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || fail "Missing required tool: $1"
}

for tool in ffmpeg ffprobe curl tcpdump tshark python3 ss; do
    require_cmd "${tool}"
done

[[ -x "${GATEWAY_BIN}" ]] || fail "Missing executable: ${GATEWAY_BIN} (build project first)"
[[ -x "${SIM_BIN}" ]] || fail "Missing executable: ${SIM_BIN} (build project first)"

PS_FILE="${WORK_DIR}/test.ps"
GW_CFG="${WORK_DIR}/gateway_e2e_v2.toml"
GW_LOG="${WORK_DIR}/gateway.log"
SIM_LOG="${WORK_DIR}/simulator.log"
PCAP_FILE="${WORK_DIR}/e2e_v2_capture.pcap"
TCPDUMP_LOG="${WORK_DIR}/tcpdump.log"
CH1_FLV="${WORK_DIR}/ch1_tcp.flv"
CH2_FLV="${WORK_DIR}/ch2_udp.flv"
CH1_CURL_ERR="${WORK_DIR}/curl_ch1.err"
CH2_CURL_ERR="${WORK_DIR}/curl_ch2.err"
RTSP_TCP_ERR="${WORK_DIR}/rtsp_tcp.err"
RTSP_UDP_ERR="${WORK_DIR}/rtsp_udp.err"
RTSP_TCP_STATS_LOG="${WORK_DIR}/rtsp_tcp_showinfo.log"
RTSP_UDP_STATS_LOG="${WORK_DIR}/rtsp_udp_showinfo.log"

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

json_ch1_tcp_streaming_ok() {
    python3 - "$@" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
ch1 = sys.argv[2]
streams = [s for s in data.get("streams", []) if s.get("channel_id") == ch1]
assert len(streams) == 1, f"expected exactly 1 ch1 stream, got {streams}"
s = streams[0]
assert s.get("transport") == "tcp_passive", s
assert s.get("state") == "Streaming", s
PY
}

json_both_streams_ok() {
    python3 - "$@" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
ch1, ch2 = sys.argv[2], sys.argv[3]
streams = data.get("streams", [])
assert len(streams) == 2, f"expected exactly 2 streams, got {streams}"
by_id = {}
for s in streams:
    cid = s.get("channel_id")
    assert cid not in by_id, f"duplicate stream channel_id: {cid}"
    by_id[cid] = s
assert set(by_id) == {ch1, ch2}, f"unexpected stream set: {sorted(by_id)}"
s1, s2 = by_id[ch1], by_id[ch2]
assert s1.get("transport") == "tcp_passive", s1
assert s2.get("transport") == "udp", s2
assert s1.get("state") == "Streaming", s1
assert s2.get("state") == "Streaming", s2
assert s1.get("sinks") == 3, f"expected ch1 sinks=3 (HTTP-FLV + RTSP TCP + RTSP UDP), got {s1.get('sinks')}"
assert s2.get("sinks", 0) >= 1, s2
assert s1.get("rtp_port") != s2.get("rtp_port"), f"rtp_port collision: {s1.get('rtp_port')}"
assert int(s1.get("ssrc", 0)) > 0, s1
PY
}

extract_sip_bodies_from_udp_hex() {
    local mode="$1"
    local filter="${2:-}"
    python3 -c '
import sys
mode = sys.argv[1]
filt = sys.argv[2]
bodies = []
for line in sys.stdin:
    hex_str = "".join(ch for ch in line if ch in "0123456789abcdefABCDEF")
    if not hex_str or len(hex_str) % 2 != 0:
        continue
    raw = bytes.fromhex(hex_str).decode("latin-1")
    sep = raw.find("\r\n\r\n")
    if sep < 0:
        continue
    hdr = raw[:sep]
    body = raw[sep + 4:]
    first = hdr.split("\r\n", 1)[0]
    if mode == "MESSAGE" and first.startswith("MESSAGE "):
        bodies.append(body)
    elif mode == "INVITE" and first.startswith("INVITE ") and filt in first:
        bodies.append(body)
    elif mode == "200" and first.startswith("SIP/2.0 200 "):
        bodies.append(body)
print("\n".join(bodies))
' "${mode}" "${filter}"
}

assert_catalog_bodies() {
    python3 - "$@" <<'PY'
import re, sys
text, ch1, ch2 = sys.argv[1], sys.argv[2], sys.argv[3]
assert "<Query>" in text and "<CmdType>Catalog</CmdType>" in text, "missing Catalog Query XML"
assert re.search(r"<SN>\d+</SN>", text), "missing Catalog Query SN"
assert "<Response>" in text, "missing Catalog Response XML"
assert "<SumNum>2</SumNum>" in text, "missing SumNum=2 in Catalog Response"
assert text.count('Num="1"') >= 2, 'expected two Catalog fragments with DeviceList Num="1"'
assert ch1 in text and ch2 in text, "missing channel IDs in Catalog Response"
PY
}

assert_invite_ch1() {
    python3 - "$@" <<'PY'
import re, sys
sdp = sys.argv[1]
assert "TCP/RTP/AVP 96" in sdp, "ch1 INVITE SDP missing TCP/RTP/AVP 96"
for token in ("a=setup:passive", "a=connection:new", "a=recvonly"):
    assert token in sdp, f"ch1 INVITE SDP missing {token}"
assert re.search(r"y=\d{10}", sdp), "ch1 INVITE SDP missing 10-digit y= SSRC"
PY
}

assert_invite_ch2() {
    python3 - "$@" <<'PY'
import sys
sdp = sys.argv[1]
assert "RTP/AVP 96" in sdp, "ch2 INVITE SDP missing RTP/AVP 96"
assert "TCP/RTP/AVP" not in sdp, "ch2 INVITE SDP unexpectedly uses TCP/RTP/AVP"
assert "a=setup:passive" not in sdp, "ch2 INVITE SDP unexpectedly uses a=setup:passive"
PY
}

assert_invite_200_sdp() {
    python3 - "$@" <<'PY'
import re, sys
text = sys.argv[1]
assert "a=setup:active" in text, "INVITE 200 OK SDP missing a=setup:active"
assert "TCP/RTP/AVP 96" in text, "INVITE 200 OK SDP missing TCP/RTP/AVP 96"
assert re.search(r"y=\d{10}", text), "INVITE 200 OK SDP missing 10-digit y= SSRC"
PY
}

assert_http_uris() {
    python3 - "$@" <<'PY'
import sys
text, ch1, ch2 = sys.argv[1], sys.argv[2], sys.argv[3]
assert f"/live/{ch1}.flv?transport=tcp" in text, "missing ch1 ?transport=tcp request URI"
assert f"/live/{ch2}.flv" in text, "missing ch2 request URI"
PY
}

assert_rtsp_methods() {
    python3 - "$@" <<'PY'
import sys
methods = {tok for tok in sys.argv[1].split() if tok}
required = {"DESCRIBE", "SETUP", "PLAY", "TEARDOWN"}
assert required.issubset(methods), f"missing RTSP methods {sorted(required - methods)}; seen {sorted(methods)}"
print(",".join(sorted(methods)))
PY
}

parse_showinfo_types() {
    python3 - "$@" <<'PY'
import re, sys
text = open(sys.argv[1], encoding="utf-8", errors="replace").read()
types = re.findall(r"\bn:\s*\d+\b.*?\b(?:pict_type|type):([IPB])\b", text)
if not types:
    raise AssertionError("no decoded video frame lines with type/pict_type found in showinfo log")
print(len(types), types.count("B"))
PY
}

assert_sim_log() {
    python3 - "$@" <<'PY'
import re, sys
log_path, ch1, ch2 = sys.argv[1], sys.argv[2], sys.argv[3]
text = open(log_path, encoding="utf-8", errors="replace").read()

inv_by_call = {}
transports = {}
for line in text.splitlines():
    if "event=invite_ok" not in line:
        continue
    m = re.search(r"call_id=(\S+)", line)
    c = re.search(r"channel_id=(\S+)", line)
    t = re.search(r"transport=(\S+)", line)
    if not (m and c and t):
        raise AssertionError(f"malformed invite_ok line: {line}")
    inv_by_call[m.group(1)] = c.group(1)
    transports.setdefault(c.group(1), []).append(t.group(1))
assert transports.get(ch1) == ["tcp_passive"], f"ch1 invite_ok transports: {transports.get(ch1)}"
assert transports.get(ch2) == ["udp"], f"ch2 invite_ok transports: {transports.get(ch2)}"

byes = {ch1: 0, ch2: 0}
for line in text.splitlines():
    if "event=bye_received" not in line:
        continue
    m = re.search(r"call_id=(\S+)", line)
    c = re.search(r"channel_id=(\S*)", line)
    ch = c.group(1) if c and c.group(1) else (inv_by_call.get(m.group(1), "") if m else "")
    if ch in byes:
        byes[ch] += 1
assert byes[ch1] >= 1 and byes[ch2] >= 1, f"bye_received per channel: {byes}"
assert "reason=send_error" not in text, "unexpected send_error in simulator log"
assert "event=catalog_responded" in text, "catalog_responded log missing"
m = re.search(r"event=simulator_stopped[^\n]*tcp_frames_dropped=(\d+)", text)
assert m, "simulator_stopped log with tcp_frames_dropped missing"
assert int(m.group(1)) == 0, f"tcp_frames_dropped={m.group(1)} (expected 0)"
PY
}

check_rfc4571_payload() {
    local expected_ssrc="$1"
    python3 -c '
import sys
expected_ssrc = int(sys.argv[1])
hex_chunks = []
in_data = False
for line in sys.stdin:
    s = line.strip()
    if s.startswith("===="):
        in_data = not in_data
        continue
    if not in_data or s.startswith("Follow:") or s.startswith("Filter:") or s.startswith("Node "):
        continue
    # Server->client lines are tab-indented in follow,tcp,raw; keep client->server (simulator->gateway).
    if not line.startswith("\t"):
        hex_chunks.append(s)
hex_chars = "".join(ch for ch in "".join(hex_chunks) if ch in "0123456789abcdefABCDEF")
if len(hex_chars) % 2 != 0:
    raise AssertionError("odd number of hex characters in follow,tcp,raw stream")
buf = bytes.fromhex(hex_chars)
if not buf:
    raise AssertionError("empty TCP payload for ch1 RFC 4571 stream")
i = 0
frames = 0
ssrcs = set()
trailing_bytes = 0
while i < len(buf):
    if i + 2 > len(buf):
        # Peer closed TCP between split length-prefix bytes at teardown EOF.
        trailing_bytes = len(buf) - i
        break
    frame_len = int.from_bytes(buf[i:i + 2], "big")
    if frame_len < 12 or frame_len > 2048:
        raise AssertionError(f"RFC 4571 invalid frame length at offset {i}: {frame_len}")
    if i + 2 + frame_len > len(buf):
        # Peer closed TCP mid-frame at teardown EOF (e.g. split mode after 2B prefix).
        trailing_bytes = len(buf) - i
        break
    rtp = buf[i + 2:i + 2 + frame_len]
    if (rtp[0] >> 6) != 2:
        raise AssertionError(f"bad RTP version byte: {rtp[0]:#x}")
    pt = rtp[1] & 0x7F
    if pt != 96:
        raise AssertionError(f"bad RTP payload type: {pt}")
    ssrc = int.from_bytes(rtp[8:12], "big")
    ssrcs.add(ssrc)
    frames += 1
    i += 2 + frame_len
if frames < 20:
    raise AssertionError(f"too few RFC 4571 frames: {frames}")
if ssrcs != {expected_ssrc}:
    raise AssertionError(f"SSRC mismatch: seen {sorted(ssrcs)}, expected {expected_ssrc}")
tail_note = f" eof_partial={trailing_bytes}B" if trailing_bytes else ""
print(f"frames={frames} ssrc={expected_ssrc} pt=96{tail_note}")
' "${expected_ssrc}"
}

wait_http_ready() {
    local tries=0
    while [[ "${tries}" -lt 50 ]]; do
        if curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" >/dev/null 2>&1; then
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
        body="$(curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && json_catalog_ok "${body}" "${DEV_NVR}" "${CH1}" "${CH2}"; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Catalog channels did not appear in /api/streams (expected ${CH1}, ${CH2})"
}

wait_ch1_streaming() {
    local tries=0
    local body=""
    while [[ "${tries}" -lt 80 ]]; do
        body="$(curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && json_ch1_tcp_streaming_ok "${body}" "${CH1}"; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "ch1 TCP Passive streaming state did not appear in /api/streams"
}

wait_both_streams() {
    local tries=0
    local body=""
    while [[ "${tries}" -lt 45 ]]; do
        body="$(curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && json_both_streams_ok "${body}" "${CH1}" "${CH2}"; then
            echo "${body}"
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    return 1
}

wait_streams_empty() {
    local tries=0
    while [[ "${tries}" -lt 150 ]]; do
        local body
        body="$(curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" 2>/dev/null || true)"
        if [[ -n "${body}" ]] && echo "${body}" | grep -q '"streams":\[\]'; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Active streams did not drain to empty after idle timeout"
}

count_bound_ports_in_range() {
    local mode="$1"
    local ss_args
    if [[ "${mode}" == "udp" ]]; then
        ss_args="-lunH"
    else
        ss_args="-ltnH"
    fi
    ss "${ss_args}" | awk -v lo="${RTP_MIN}" -v hi="${RTP_MAX}" '
        {
            n = split($4, a, ":");
            p = a[n] + 0;
            if (p >= lo && p <= hi) count++;
        }
        END { print count + 0 }
    '
}

assert_rtp_ports_zero() {
    local bound_udp bound_tcp
    bound_udp="$(count_bound_ports_in_range udp)"
    bound_tcp="$(count_bound_ports_in_range tcp)"
    [[ "${bound_udp}" -eq 0 ]] || fail "Expected 0 bound UDP ports in ${RTP_MIN}-${RTP_MAX}, found ${bound_udp}"
    [[ "${bound_tcp}" -eq 0 ]] || fail "Expected 0 bound TCP ports in ${RTP_MIN}-${RTP_MAX}, found ${bound_tcp}"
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

verify_flv_decode() {
    local flv_file="$1"
    local label="$2"
    local require_cts="${3:-1}"
    local err_log="${WORK_DIR}/${label}_ffmpeg.err"
    [[ -s "${flv_file}" ]] || fail "${label}: FLV file is empty"
    # Truncate any single trailing partial FLV tag chopped by stopping curl mid-stream.
    python3 - "${flv_file}" <<'PY'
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
    ffmpeg -nostdin -v error -f flv -i "${flv_file}" -f null - 2>"${err_log}" || fail "${label}: ffmpeg decode failed"
    if [[ -s "${err_log}" ]]; then
        cat "${err_log}" >&2
        fail "${label}: ffmpeg reported decode errors"
    fi
    local frames b_frames nonzero_cts frame_types
    frame_types="$(ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${flv_file}")"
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

echo "=== [1/9] Generating deterministic B-frame PS sample & isolated gateway config ==="
bash "${SCRIPT_DIR}/generate_test_ps.sh" "${PS_FILE}"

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
rtp_transport = "udp"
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
pass_item "PS sample generated (deterministic H.264 Main with B-frames); isolated config ${GW_CFG##*/}"

echo "=== [2/9] Starting tcpdump, gateway and 2-channel simulator; waiting Catalog discovery ==="
CAPTURE_FILTER="udp port ${SIP_PORT} or udp portrange ${RTP_MIN}-${RTP_MAX}"
CAPTURE_FILTER+=" or tcp port ${HTTP_PORT} or tcp port ${RTSP_PORT}"
CAPTURE_FILTER+=" or tcp portrange ${RTP_MIN}-${RTP_MAX}"
tcpdump -i lo -U -s 0 -w "${PCAP_FILE}" "${CAPTURE_FILTER}" 2>"${TCPDUMP_LOG}" &
TCPDUMP_PID=$!
register_pid "${TCPDUMP_PID}"
sleep 0.3

"${GATEWAY_BIN}" -c "${GW_CFG}" 2>"${GW_LOG}" &
GW_PID=$!
register_pid "${GW_PID}"
wait_http_ready

"${SIM_BIN}" \
    --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
    --device-id "${DEV_NVR}" --password "${PASSWORD}" \
    --ps-file "${PS_FILE}" --fps 25 --channels 2 \
    --keepalive-ms 2000 --tcp-framing "${TCP_FRAMING}" \
    2>"${SIM_LOG}" &
SIM_PID=$!
register_pid "${SIM_PID}"

wait_catalog_channels
pass_item "Catalog discovery: 2 channels (${CH1}, ${CH2}) in /api/streams devices[].channels[], streams=[]"
pass_item "Simulator started with --channels 2 --tcp-framing ${TCP_FRAMING}; \
gateway HTTP ${HTTP_PORT}, RTSP ${RTSP_PORT}"

echo "=== [3/9] Channel 1: HTTP-FLV ?transport=tcp cold start (TCP Passive ingest) ==="
curl -sS --max-time "${HTTP_FLV_MAX_SECONDS}" \
    "http://127.0.0.1:${HTTP_PORT}/live/${CH1}.flv?transport=tcp" \
    -o "${CH1_FLV}" 2>"${CH1_CURL_ERR}" &
CH1_CURL_PID=$!
register_pid "${CH1_CURL_PID}"

wait_ch1_streaming
pass_item "Ch1 HTTP-FLV ?transport=tcp -> channel_id=${CH1} transport=tcp_passive state=Streaming"

echo "=== [4/9] Channel 1: concurrent RTSP(TCP)+RTSP(UDP) full decode; Channel 2: default UDP HTTP-FLV ==="
ffmpeg -nostdin -v error -rtsp_transport tcp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${RTSP_DECODE_SECONDS}" -f null - 2>"${RTSP_TCP_ERR}" &
RTSP_TCP_PID=$!
register_pid "${RTSP_TCP_PID}"

ffmpeg -nostdin -v error -rtsp_transport udp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${RTSP_DECODE_SECONDS}" -f null - 2>"${RTSP_UDP_ERR}" &
RTSP_UDP_PID=$!
register_pid "${RTSP_UDP_PID}"

curl -sS --max-time "${HTTP_FLV_MAX_SECONDS}" \
    "http://127.0.0.1:${HTTP_PORT}/live/${CH2}.flv" \
    -o "${CH2_FLV}" 2>"${CH2_CURL_ERR}" &
CH2_CURL_PID=$!
register_pid "${CH2_CURL_PID}"

API_BOTH="$(wait_both_streams)" || \
    fail "Expected ch1 (tcp_passive, sinks=3) and ch2 (udp) streams concurrently in /api/streams"
read -r CH1_RTP_PORT CH1_SSRC CH2_RTP_PORT < <(python3 - "${API_BOTH}" "${CH1}" "${CH2}" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
ch1, ch2 = sys.argv[2], sys.argv[3]
by_id = {s["channel_id"]: s for s in data["streams"]}
print(by_id[ch1]["rtp_port"], by_id[ch1]["ssrc"], by_id[ch2]["rtp_port"])
PY
)
[[ -n "${CH1_RTP_PORT}" && -n "${CH1_SSRC}" && -n "${CH2_RTP_PORT}" ]] || \
    fail "Failed to read ch1/ch2 rtp_port/ssrc from /api/streams"
pass_item "Concurrent streams: ch1 transport=tcp_passive sinks=3 (HTTP-FLV+RTSP TCP+RTSP UDP), \
ch2 transport=udp; independent rtp_ports ${CH1_RTP_PORT}/${CH2_RTP_PORT}, ch1 ssrc=${CH1_SSRC}"

if ! wait "${RTSP_TCP_PID}"; then
    cat "${RTSP_TCP_ERR}" >&2 || true
    fail "ffmpeg RTSP(TCP) decode-to-null exited non-zero"
fi
if ! wait "${RTSP_UDP_PID}"; then
    cat "${RTSP_UDP_ERR}" >&2 || true
    fail "ffmpeg RTSP(UDP) decode-to-null exited non-zero"
fi
if [[ -s "${RTSP_TCP_ERR}" ]]; then
    cat "${RTSP_TCP_ERR}" >&2
    fail "ffmpeg RTSP(TCP) -v error reported decode errors"
fi
if [[ -s "${RTSP_UDP_ERR}" ]]; then
    cat "${RTSP_UDP_ERR}" >&2
    fail "ffmpeg RTSP(UDP) -v error reported decode errors"
fi
pass_item "RTSP(TCP) and RTSP(UDP) ffmpeg -v error decode to null: exit code 0, stderr empty (0 errors)"

echo "=== [5/9] Decoding HTTP-FLV and RTSP outputs (0 errors, B-frames) ==="
kill -0 "${CH1_CURL_PID}" 2>/dev/null || \
    fail "ch1 HTTP-FLV curl exited before RTSP stats (see ${CH1_CURL_ERR})"
kill -0 "${CH2_CURL_PID}" 2>/dev/null || \
    fail "ch2 HTTP-FLV curl exited before RTSP stats (see ${CH2_CURL_ERR})"

# RTSP frame/B-frame stats via showinfo on full decode to null (no FLV remux of RTSP streams).
ffmpeg -nostdin -hide_banner -v info -rtsp_transport tcp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${RTSP_STATS_SECONDS}" -vf showinfo -f null - \
    >/dev/null 2>"${RTSP_TCP_STATS_LOG}" &
RTSP_TCP_STATS_PID=$!
register_pid "${RTSP_TCP_STATS_PID}"

ffmpeg -nostdin -hide_banner -v info -rtsp_transport udp \
    -i "rtsp://127.0.0.1:${RTSP_PORT}/live/${CH1}" \
    -t "${RTSP_STATS_SECONDS}" -vf showinfo -f null - \
    >/dev/null 2>"${RTSP_UDP_STATS_LOG}" &
RTSP_UDP_STATS_PID=$!
register_pid "${RTSP_UDP_STATS_PID}"

if ! wait "${RTSP_TCP_STATS_PID}"; then
    tail -n 30 "${RTSP_TCP_STATS_LOG}" >&2 || true
    fail "ffmpeg RTSP(TCP) showinfo stats decode failed"
fi
if ! wait "${RTSP_UDP_STATS_PID}"; then
    tail -n 30 "${RTSP_UDP_STATS_LOG}" >&2 || true
    fail "ffmpeg RTSP(UDP) showinfo stats decode failed"
fi

RTSP_TCP_TYPES="$(parse_showinfo_types "${RTSP_TCP_STATS_LOG}")" || \
    fail "RTSP(TCP) showinfo stats: no decoded frame types found"
read -r RTSP_TCP_FRAMES RTSP_TCP_B <<< "${RTSP_TCP_TYPES}"
RTSP_UDP_TYPES="$(parse_showinfo_types "${RTSP_UDP_STATS_LOG}")" || \
    fail "RTSP(UDP) showinfo stats: no decoded frame types found"
read -r RTSP_UDP_FRAMES RTSP_UDP_B <<< "${RTSP_UDP_TYPES}"
[[ "${RTSP_TCP_FRAMES}" -ge 20 ]] || fail "RTSP(TCP): too few decoded frames (${RTSP_TCP_FRAMES})"
[[ "${RTSP_TCP_B}" -ge 1 ]] || fail "RTSP(TCP): expected B-frames, got ${RTSP_TCP_B}"
[[ "${RTSP_UDP_FRAMES}" -ge 20 ]] || fail "RTSP(UDP): too few decoded frames (${RTSP_UDP_FRAMES})"
[[ "${RTSP_UDP_B}" -ge 1 ]] || fail "RTSP(UDP): expected B-frames, got ${RTSP_UDP_B}"
pass_item "RTSP frame stats (showinfo): TCP frames=${RTSP_TCP_FRAMES} B=${RTSP_TCP_B}; \
UDP frames=${RTSP_UDP_FRAMES} B=${RTSP_UDP_B} (frames>=20, B>=1, 0 decode errors)"

# Stop HTTP-FLV clients after RTSP decode/stats (use SIGTERM: background jobs ignore SIGINT under non-interactive bash).
kill -TERM "${CH1_CURL_PID}" 2>/dev/null || true
wait "${CH1_CURL_PID}" || true
kill -TERM "${CH2_CURL_PID}" 2>/dev/null || true
wait "${CH2_CURL_PID}" || true

CH1_METRICS="$(verify_flv_decode "${CH1_FLV}" "ch1_tcp" 1)"
read -r CH1_FRAMES CH1_B CH1_CTS <<< "${CH1_METRICS}"
CH2_METRICS="$(verify_flv_decode "${CH2_FLV}" "ch2_udp" 1)"
read -r CH2_FRAMES CH2_B CH2_CTS <<< "${CH2_METRICS}"
pass_item "HTTP-FLV decode: ch1 frames=${CH1_FRAMES} B=${CH1_B} CTS=${CH1_CTS}; \
ch2 frames=${CH2_FRAMES} B=${CH2_B} CTS=${CH2_CTS}; ffmpeg -v error 0 errors, frames>=20, B>=1, non-zero CTS>=1"

echo "=== [6/9] Waiting idle BYE teardown, per-channel BYE & RTP/TCP port reclamation ==="
wait_streams_empty
sleep 0.2
assert_rtp_ports_zero
pass_item "Idle teardown: /api/streams streams=[]; 0 UDP and 0 TCP ports bound in ${RTP_MIN}-${RTP_MAX}"

# Stop capture before SIGINT so the pcap stays compact and focused on the lifecycle traffic
kill -TERM "${TCPDUMP_PID}" 2>/dev/null || true
wait_pid_graceful "${TCPDUMP_PID}" 30 || true

echo "=== [7/9] Graceful SIGINT shutdown, exit codes, sanitizer logs & simulator stats ==="
kill -INT "${SIM_PID}"
wait_pid_graceful "${SIM_PID}" 40 || fail "Simulator failed graceful SIGINT exit (rc != 0)"
assert_clean_sanitizer_log "${SIM_LOG}"
pass_item "Simulator SIGINT exit code 0; sanitizer log clean"

kill -INT "${GW_PID}"
wait_pid_graceful "${GW_PID}" 50 || fail "Gateway failed graceful SIGINT exit (rc != 0)"
assert_clean_sanitizer_log "${GW_LOG}"
pass_item "Gateway SIGINT exit code 0; sanitizer log clean"

assert_sim_log "${SIM_LOG}" "${CH1}" "${CH2}" || fail "Simulator log assertions failed (invite/bye/drop/catalog)"
pass_item "Simulator log: per-channel invite_ok (ch1 tcp_passive, ch2 udp), \
bye_received for both channels, catalog_responded, tcp_frames_dropped=0, no reason=send_error"

echo "=== [8/9] tshark SIP / RTSP / HTTP protocol audit ==="
[[ -s "${PCAP_FILE}" ]] || fail "Capture pcap is empty: ${PCAP_FILE}"

# Pre-split pcap by protocol port with tcpdump (fast BPF pass) so tshark never stalls reassembling 100MB+ FLV TCP streams.
SIP_PCAP="${WORK_DIR}/sip.pcap"
RTSP_PCAP="${WORK_DIR}/rtsp.pcap"
HTTP_PCAP="${WORK_DIR}/http.pcap"
RTP1_PCAP="${WORK_DIR}/rtp1.pcap"
tcpdump -r "${PCAP_FILE}" -w "${SIP_PCAP}" "udp port ${SIP_PORT}" 2>/dev/null
tcpdump -r "${PCAP_FILE}" -w "${RTSP_PCAP}" "tcp port ${RTSP_PORT}" 2>/dev/null
tcpdump -r "${PCAP_FILE}" -w "${HTTP_PCAP}" "tcp port ${HTTP_PORT}" 2>/dev/null
tcpdump -r "${PCAP_FILE}" -w "${RTP1_PCAP}" "tcp dst port ${CH1_RTP_PORT}" 2>/dev/null

SIP_UDP_HEX="$(tshark -r "${SIP_PCAP}" -Y "udp.port == ${SIP_PORT}" \
    -T fields -e udp.payload 2>/dev/null || true)"

SIP_MSG_BODIES="$(printf '%s\n' "${SIP_UDP_HEX}" | extract_sip_bodies_from_udp_hex MESSAGE)"
assert_catalog_bodies "${SIP_MSG_BODIES}" "${CH1}" "${CH2}" || \
    fail "tshark: SIP Catalog Query/Response field assertions failed"
pass_item "tshark SIP Catalog: MESSAGE bodies contain Query+Response, CmdType=Catalog, SN, \
SumNum=2, two Num=1 fragments, both channel IDs"

INV_CH1_SDP="$(printf '%s\n' "${SIP_UDP_HEX}" | extract_sip_bodies_from_udp_hex INVITE "${CH1}")"
assert_invite_ch1 "${INV_CH1_SDP}" || fail "tshark: ch1 INVITE TCP Passive SDP fields missing"
pass_item "tshark SIP ch1 INVITE: Request-URI contains ch1, \
SDP TCP/RTP/AVP 96 + a=setup:passive + a=connection:new + a=recvonly + y=<10-digit>"

INV_CH2_SDP="$(printf '%s\n' "${SIP_UDP_HEX}" | extract_sip_bodies_from_udp_hex INVITE "${CH2}")"
assert_invite_ch2 "${INV_CH2_SDP}" || fail "tshark: ch2 INVITE UDP SDP fields missing"
pass_item "tshark SIP ch2 INVITE: Request-URI contains ch2, SDP RTP/AVP 96 without TCP/RTP/AVP or a=setup:passive"

INV_200_BODIES="$(printf '%s\n' "${SIP_UDP_HEX}" | extract_sip_bodies_from_udp_hex 200)"
assert_invite_200_sdp "${INV_200_BODIES}" || fail "tshark: INVITE 200 OK SDP missing a=setup:active/TCP-RTP/y="
pass_item "tshark SIP 200 OK: SDP contains TCP/RTP/AVP 96 + a=setup:active + y=<10-digit>"

ACK_TO_TAG="$(tshark -r "${SIP_PCAP}" -d "udp.port==${SIP_PORT},sip" \
    -Y 'sip.Method == "ACK"' -T fields -e sip.to.tag 2>/dev/null | head -n 1 || true)"
[[ -n "${ACK_TO_TAG}" ]] || fail "tshark: ACK missing sip.to.tag"
BYE_COUNT="$(tshark -r "${SIP_PCAP}" -d "udp.port==${SIP_PORT},sip" \
    -Y 'sip.Method == "BYE"' -T fields -e sip.Method 2>/dev/null | grep -c 'BYE' || true)"
[[ "${BYE_COUNT}" -ge 2 ]] || fail "tshark: expected >=2 SIP BYE (channels), got ${BYE_COUNT}"
pass_item "tshark SIP dialog: ACK sip.to.tag=${ACK_TO_TAG}, BYE count=${BYE_COUNT}"

# RTSP audit
RTSP_STATUS_FIELD=""
for cand in rtsp.status_code rtsp.status rtsp.response_code rtsp.status_line; do
    if tshark_has_field "${cand}"; then
        RTSP_STATUS_FIELD="${cand}"
        break
    fi
done

if tshark_has_field "rtsp.method"; then
    RTSP_METHODS_RAW="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
        -Y 'rtsp' -T fields -e rtsp.method 2>/dev/null || true)"
else
    RTSP_METHODS_RAW="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
        -Y 'rtsp' -V 2>/dev/null | grep -E 'Request Method|Method:' || true)"
fi
RTSP_METHODS_SEEN="$(assert_rtsp_methods "${RTSP_METHODS_RAW}")" || \
    fail "tshark: RTSP method assertions failed (need DESCRIBE/SETUP/PLAY/TEARDOWN)"

if [[ -n "${RTSP_STATUS_FIELD}" ]]; then
    RTSP_200_COUNT="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
        -Y 'rtsp' -T fields -e "${RTSP_STATUS_FIELD}" 2>/dev/null | grep -c '^200' || true)"
else
    RTSP_200_COUNT="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
        -Y 'rtsp' -V 2>/dev/null | grep -cE 'Status( Code)?: 200' || true)"
fi
[[ "${RTSP_200_COUNT}" -ge 4 ]] || \
    fail "tshark: expected >=4 RTSP 200 responses, got ${RTSP_200_COUNT}"

if tshark_has_field "rtsp.transport"; then
    RTSP_TRANSPORT_VALUES="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
        -Y 'rtsp' -T fields -e rtsp.transport 2>/dev/null || true)"
else
    RTSP_TRANSPORT_VALUES="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
        -Y 'rtsp' -V 2>/dev/null \
        | grep -Eo 'interleaved=[0-9]+-[0-9]+|client_port=[0-9]+-[0-9]+' || true)"
fi
grep -qi "interleaved=0-1" <<< "${RTSP_TRANSPORT_VALUES}" || \
    fail "tshark: RTSP TCP SETUP missing interleaved=0-1"
grep -qi "client_port=" <<< "${RTSP_TRANSPORT_VALUES}" || \
    fail "tshark: RTSP UDP SETUP missing client_port"

RTSP_SDP_TEXT="$(tshark -r "${RTSP_PCAP}" -o tcp.desegment_tcp_streams:FALSE -d "tcp.port==${RTSP_PORT},rtsp" \
    -Y 'rtsp' -V 2>/dev/null \
    | grep -E 'sprop-parameter-sets=|profile-level-id=|trackID=0|RTP/AVP' || true)"
for needle in "sprop-parameter-sets=" "profile-level-id=" "trackID=0" "RTP/AVP"; do
    grep -q -- "${needle}" <<< "${RTSP_SDP_TEXT}" || fail "tshark: RTSP SDP missing ${needle}"
done
pass_item "tshark RTSP: methods=[${RTSP_METHODS_SEEN}], 200 responses=${RTSP_200_COUNT}, \
TCP interleaved=0-1, UDP client_port present, DESCRIBE SDP has sprop-parameter-sets/profile-level-id/trackID=0"

# HTTP-FLV audit
HTTP_URIS="$(tshark -r "${HTTP_PCAP}" \
    -o tcp.desegment_tcp_streams:FALSE -o http.desegment_body:FALSE \
    -d "tcp.port==${HTTP_PORT},http" \
    -Y 'http' -T fields -e http.request.uri 2>/dev/null || true)"
assert_http_uris "${HTTP_URIS}" "${CH1}" "${CH2}" || \
    fail "tshark: HTTP request URIs missing ch1 ?transport=tcp or ch2 path"

HTTP_200_COUNT="$(tshark -r "${HTTP_PCAP}" \
    -o tcp.desegment_tcp_streams:FALSE -o http.desegment_body:FALSE \
    -d "tcp.port==${HTTP_PORT},http" \
    -Y 'http.response.code == 200' -T fields -e http.response.code 2>/dev/null | grep -c '^200' || true)"
[[ "${HTTP_200_COUNT}" -ge 2 ]] || fail "tshark: expected >=2 HTTP 200 responses, got ${HTTP_200_COUNT}"

HTTP_HEADERS="$(tshark -r "${HTTP_PCAP}" \
    -o tcp.desegment_tcp_streams:FALSE -o http.desegment_body:FALSE \
    -d "tcp.port==${HTTP_PORT},http" \
    -Y 'http.response.code == 200' \
    -T fields -e http.content_type -e http.transfer_encoding 2>/dev/null || true)"
HTTP_FLV_CT_COUNT="$(printf '%s\n' "${HTTP_HEADERS}" | grep -ci "video/x-flv" || true)"
[[ "${HTTP_FLV_CT_COUNT}" -ge 2 ]] || fail "tshark: HTTP 200 responses missing video/x-flv"
HTTP_CHUNKED_COUNT="$(printf '%s\n' "${HTTP_HEADERS}" | grep -ci "chunked" || true)"
[[ "${HTTP_CHUNKED_COUNT}" -ge 2 ]] || \
    fail "tshark: HTTP 200 responses missing Transfer-Encoding: chunked"
pass_item "tshark HTTP-FLV: ch1 URI ?transport=tcp and ch2 URI verified, \
200 responses=${HTTP_200_COUNT}, content-type video/x-flv, Transfer-Encoding chunked"

echo "=== [9/9] tshark RFC 4571 frame self-check (hex, CH1 TCP Passive port ${CH1_RTP_PORT}) ==="
RFC4571_SUMMARY="$(tshark -r "${RTP1_PCAP}" -q -z "follow,tcp,raw,0" 2>/dev/null \
    | check_rfc4571_payload "${CH1_SSRC}")" || \
    fail "tshark: RFC 4571 hex self-check failed on ch1 TCP Passive payload"
pass_item "tshark RFC 4571: ${RFC4571_SUMMARY} \
(2-byte big-endian length + RTP V=2 PT=96 same SSRC; hex self-check)"
echo "All v2 E2E assertions passed."
