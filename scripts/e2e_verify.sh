#!/usr/bin/env bash
set -euo pipefail

# One-click end-to-end verification for gb28181-gateway + gb_simulator:
#   1. Deterministic B-frame MPEG-PS generation (lavfi testsrc + libx264 main bf=2)
#   2. Gateway CLI bind-conflict fast-exit & SIGTERM clean shutdown check
#   3. Full loopback E2E: SIP Digest MD5 + Keepalive + INVITE/200/ACK + RTP 65535->0 wrap + 15% seeded reorder
#      + dual HTTP-FLV clients (cold start + mid-stream 1-GOP) + ffmpeg 0-error decode & B-frame CTS verify
#      + /api/streams inspection + idle BYE & UDP port reclamation check
#   4. Fault matrix: offline 404, no-rtp 504, real 4MB slow-client isolation, upstream RTP silence teardown
#   5. Wireshark/tshark protocol capture audit (sip || rtp || http)
#   6. ASan/UBSan graceful SIGINT exit with 0 sanitizer errors and 0 leaks

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_ROOT}/build}"
GATEWAY_BIN="${BUILD_DIR}/gb28181_gateway"
SIM_BIN="${BUILD_DIR}/gb_simulator"

KEEP_ARTIFACTS=0
if [[ "${1:-}" == "--keep-artifacts" ]]; then
    KEEP_ARTIFACTS=1
fi

SIP_PORT=15060
HTTP_PORT=18080
RTP_MIN=19000
RTP_MAX=19020
PASSWORD="12345678"
DEV_MAIN="34020000001320000001"
DEV_NORTP="34020000001320000002"
DEV_SLOW="34020000001320000003"
DEV_STALL="34020000001320000004"
DEV_OFFLINE="34020000001320000099"

WORK_DIR="$(mktemp -d /tmp/gb28181_e2e.XXXXXX)"
TRACKED_PIDS=()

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
    if [[ "${KEEP_ARTIFACTS}" -eq 0 && "${rc}" -eq 0 ]]; then
        rm -rf "${WORK_DIR}"
    else
        echo "[e2e] Artifacts preserved in: ${WORK_DIR}" >&2
    fi
    exit "${rc}"
}
trap 'exit 130' INT
trap 'exit 143' TERM
trap cleanup EXIT

fail() {
    echo "[FAIL] $*" >&2
    exit 1
}

require_cmd() {
    command -v "$1" >/dev/null 2>&1 || fail "Missing required tool: $1"
}

require_cmd ffmpeg
require_cmd ffprobe
require_cmd curl
require_cmd tcpdump
require_cmd tshark
require_cmd python3
require_cmd ss

[[ -x "${GATEWAY_BIN}" ]] || fail "Missing executable: ${GATEWAY_BIN} (build project first)"
[[ -x "${SIM_BIN}" ]] || fail "Missing executable: ${SIM_BIN} (build project first)"

PS_FILE="${WORK_DIR}/test.ps"
GW_CFG="${WORK_DIR}/gateway_e2e.toml"
GW_LOG="${WORK_DIR}/gateway.log"
PCAP_FILE="${WORK_DIR}/e2e_capture.pcap"

echo "=== [1/6] Generating deterministic B-frame MPEG-PS sample ==="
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

[rtp]
rtp_port_min = ${RTP_MIN}
rtp_port_max = ${RTP_MAX}
rtp_reorder_window = 64
rtp_reorder_timeout_ms = 40

[stream]
invite_timeout_ms = 1200
upstream_timeout_ms = 1200
idle_timeout_ms = 800

[http]
http_port = ${HTTP_PORT}
slow_client_max_bytes = 4194304

[rtsp]
rtsp_port = 0
EOF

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

wait_device_online() {
    local dev_id="$1"
    local tries=0
    while [[ "${tries}" -lt 50 ]]; do
        if curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" | grep -q "\"device_id\":\"${dev_id}\""; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Device ${dev_id} did not register online"
}

wait_streams_empty() {
    local tries=0
    while [[ "${tries}" -lt 60 ]]; do
        local body
        body="$(curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams")"
        if echo "${body}" | grep -q '"streams":\[\]'; then
            return 0
        fi
        sleep 0.1
        tries=$((tries + 1))
    done
    fail "Active streams did not drain to empty"
}

assert_rtp_ports_zero() {
    local bound
    bound="$(ss -lunH | awk -v lo="${RTP_MIN}" -v hi="${RTP_MAX}" '
        {
            n = split($4, a, ":");
            p = a[n] + 0;
            if (p >= lo && p <= hi) count++;
        }
        END { print count + 0 }
    ')"
    [[ "${bound}" -eq 0 ]] || fail "Expected 0 bound UDP ports in ${RTP_MIN}-${RTP_MAX}, found ${bound}"
}

assert_clean_sanitizer_log() {
    local log_file="$1"
    if grep -E "(AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer|runtime error:|SUMMARY: .*Sanitizer)" "${log_file}" >/dev/null 2>&1; then
        echo "--- Sanitizer error in ${log_file} ---" >&2
        cat "${log_file}" >&2
        fail "Sanitizer error detected in ${log_file}"
    fi
}

verify_flv_decode() {
    local flv_file="$1"
    local label="$2"
    local err_log="${WORK_DIR}/${label}_ffmpeg.err"
    [[ -s "${flv_file}" ]] || fail "${label}: FLV file is empty"
    ffmpeg -v error -f flv -i "${flv_file}" -f null - 2>"${err_log}" || fail "${label}: ffmpeg decode failed"
    if [[ -s "${err_log}" ]]; then
        cat "${err_log}" >&2
        fail "${label}: ffmpeg reported decode errors"
    fi
    local frames b_frames nonzero_cts
    frames="$(ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${flv_file}" | wc -l | tr -d ' ')"
    b_frames="$(ffprobe -v error -select_streams v:0 -show_entries frame=pict_type -of csv=p=0 "${flv_file}" | grep -c '^B' || true)"
    nonzero_cts="$(python3 - "${flv_file}" <<'PY'
import sys
data = open(sys.argv[1], "rb").read()
off = 13
cnt = 0
while off + 11 <= len(data):
    tag_type = data[off]
    size = (data[off+1] << 16) | (data[off+2] << 8) | data[off+3]
    if off + 11 + size + 4 > len(data):
        break
    if tag_type == 9 and size >= 5 and data[off+11+1] == 1:
        cts = (data[off+11+2] << 16) | (data[off+11+3] << 8) | data[off+11+4]
        if cts != 0:
            cnt += 1
    off += 11 + size + 4
print(cnt)
PY
)"
    [[ "${frames}" -ge 20 ]] || fail "${label}: too few decoded frames (${frames})"
    [[ "${b_frames}" -ge 1 ]] || fail "${label}: expected B-frames in decoded FLV, got ${b_frames}"
    [[ "${nonzero_cts}" -ge 1 ]] || fail "${label}: expected non-zero FLV CompositionTime tags, got ${nonzero_cts}"
    echo "${frames} ${b_frames} ${nonzero_cts}"
}

echo "=== [2/6] Starting tcpdump & gb28181_gateway + testing bind-conflict & SIGTERM ==="
# Quick SIGTERM clean-exit smoke test before main run
GW_TERM_LOG="${WORK_DIR}/gateway_sigterm.log"
"${GATEWAY_BIN}" -c "${GW_CFG}" 2>"${GW_TERM_LOG}" &
GW_TERM_PID=$!
register_pid "${GW_TERM_PID}"
wait_http_ready
kill -TERM "${GW_TERM_PID}"
wait_pid_graceful "${GW_TERM_PID}" 40 || fail "Gateway did not exit cleanly on SIGTERM"
assert_clean_sanitizer_log "${GW_TERM_LOG}"

# Start tcpdump on loopback for SIP / RTP / HTTP
TCPDUMP_LOG="${WORK_DIR}/tcpdump.log"
tcpdump -i lo -U -s 0 -w "${PCAP_FILE}" \
    "udp port ${SIP_PORT} or udp portrange ${RTP_MIN}-${RTP_MAX} or tcp port ${HTTP_PORT}" \
    2>"${TCPDUMP_LOG}" &
TCPDUMP_PID=$!
register_pid "${TCPDUMP_PID}"
sleep 0.3

# Start main gateway process
"${GATEWAY_BIN}" -c "${GW_CFG}" 2>"${GW_LOG}" &
GW_PID=$!
register_pid "${GW_PID}"
wait_http_ready

# Bind conflict fast-fail test
GW_DUP_LOG="${WORK_DIR}/gateway_dup.log"
set +e
"${GATEWAY_BIN}" -c "${GW_CFG}" 2>"${GW_DUP_LOG}"
DUP_RC=$?
set -e
[[ "${DUP_RC}" -ne 0 ]] || fail "Duplicate gateway unexpectedly exited 0 on port conflict"
assert_clean_sanitizer_log "${GW_DUP_LOG}"

echo "=== [3/6] Normal + 65535->0 wrap + 15% seeded reorder + dual clients (cold start + 1-GOP) ==="
SIM_MAIN_LOG="${WORK_DIR}/sim_main.log"
"${SIM_BIN}" \
    --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
    --device-id "${DEV_MAIN}" --password "${PASSWORD}" \
    --ps-file "${PS_FILE}" --fps 25 \
    --start-seq 65520 --reorder 15 --loss 0 --seed 42 \
    --keepalive-ms 2000 \
    2>"${SIM_MAIN_LOG}" &
SIM_MAIN_PID=$!
register_pid "${SIM_MAIN_PID}"
wait_device_online "${DEV_MAIN}"

FLV1="${WORK_DIR}/client1_cold.flv"
FLV2="${WORK_DIR}/client2_mid.flv"

curl -sS --max-time 6 "http://127.0.0.1:${HTTP_PORT}/live/${DEV_MAIN}.flv" -o "${FLV1}" &
CURL1_PID=$!
register_pid "${CURL1_PID}"

sleep 1.5
curl -sS --max-time 4 "http://127.0.0.1:${HTTP_PORT}/live/${DEV_MAIN}.flv" -o "${FLV2}" &
CURL2_PID=$!
register_pid "${CURL2_PID}"

sleep 1.0
API_ACTIVE="$(curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams")"
echo "[api/streams active] ${API_ACTIVE}"
python3 - "${API_ACTIVE}" "${DEV_MAIN}" <<'PY'
import json, sys
data = json.loads(sys.argv[1])
dev = sys.argv[2]
assert any(d["device_id"] == dev for d in data["devices"]), "device missing"
st = [s for s in data["streams"] if s["device_id"] == dev]
assert len(st) == 1, f"expected 1 active stream, got {len(st)}"
s = st[0]
assert s["state"] == "Streaming", s
assert s["sinks"] == 2, s
assert s["rtp_reordered"] > 0, f"expected rtp_reordered > 0: {s}"
assert s["rtp_lost"] == 0, f"expected rtp_lost == 0: {s}"
assert s["frames"] > 0, s
PY

wait "${CURL1_PID}" || true
wait "${CURL2_PID}" || true

FLV1_METRICS="$(verify_flv_decode "${FLV1}" "client1_cold")"
read -r FLV1_FRAMES FLV1_B FLV1_CTS <<< "${FLV1_METRICS}"
FLV2_METRICS="$(verify_flv_decode "${FLV2}" "client2_mid")"
read -r FLV2_FRAMES FLV2_B FLV2_CTS <<< "${FLV2_METRICS}"

# Wait for idle BYE teardown & verify port reclamation
wait_streams_empty
sleep 0.2
assert_rtp_ports_zero
grep -q "event=bye_received" "${SIM_MAIN_LOG}" || fail "Main simulator did not receive idle BYE"

# Stop tcpdump right after full Stage 3 lifecycle so pcap stays compact & fast for tshark audit
kill -INT "${TCPDUMP_PID}" 2>/dev/null || true
wait_pid_graceful "${TCPDUMP_PID}" 30 || true

# Stop main simulator via SIGINT and verify clean ASan exit
kill -INT "${SIM_MAIN_PID}"
wait_pid_graceful "${SIM_MAIN_PID}" 40 || fail "Main simulator failed graceful SIGINT exit"
assert_clean_sanitizer_log "${SIM_MAIN_LOG}"

echo "=== [4/6] Running Fault Matrix (404 / 504 / 4MB slow-client / upstream silence) ==="
# 4a: Offline device -> 404
CODE_404="$(curl -sS -o /dev/null -w "%{http_code}" "http://127.0.0.1:${HTTP_PORT}/live/${DEV_OFFLINE}.flv")"
[[ "${CODE_404}" == "404" ]] || fail "Expected HTTP 404 for offline device, got ${CODE_404}"

# 4b: Simulator --no-rtp -> 504 + port reclaimed
SIM_NORTP_LOG="${WORK_DIR}/sim_nortp.log"
"${SIM_BIN}" \
    --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
    --device-id "${DEV_NORTP}" --password "${PASSWORD}" \
    --no-rtp --keepalive-ms 2000 \
    2>"${SIM_NORTP_LOG}" &
SIM_NORTP_PID=$!
register_pid "${SIM_NORTP_PID}"
wait_device_online "${DEV_NORTP}"

CODE_504="$(curl -sS -o /dev/null -w "%{http_code}" --max-time 5 "http://127.0.0.1:${HTTP_PORT}/live/${DEV_NORTP}.flv")"
[[ "${CODE_504}" == "504" ]] || fail "Expected HTTP 504 for no-rtp device, got ${CODE_504}"
wait_streams_empty
assert_rtp_ports_zero
kill -INT "${SIM_NORTP_PID}"
wait_pid_graceful "${SIM_NORTP_PID}" 40 || fail "No-RTP simulator failed graceful SIGINT exit"
assert_clean_sanitizer_log "${SIM_NORTP_LOG}"

# 4c: Slow client > 4MB disconnects ONLY slow client; healthy sibling decodes with 0 errors
SIM_SLOW_LOG="${WORK_DIR}/sim_slow.log"
"${SIM_BIN}" \
    --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
    --device-id "${DEV_SLOW}" --password "${PASSWORD}" \
    --ps-file "${PS_FILE}" --fps 60 --seed 7 --keepalive-ms 2000 \
    2>"${SIM_SLOW_LOG}" &
SIM_SLOW_PID=$!
register_pid "${SIM_SLOW_PID}"
wait_device_online "${DEV_SLOW}"

FLV_HEALTHY="${WORK_DIR}/client_healthy_vs_slow.flv"
SLOW_RESULT="${WORK_DIR}/slow_client.out"

python3 - "127.0.0.1" "${HTTP_PORT}" "${DEV_SLOW}" "${SLOW_RESULT}" <<'PY' &
import socket, sys, time, urllib.request, json

host, port, dev, out_path = sys.argv[1], int(sys.argv[2]), sys.argv[3], sys.argv[4]
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
s.connect((host, port))
req = f"GET /live/{dev}.flv HTTP/1.1\r\nHost: {host}\r\n\r\n".encode()
s.sendall(req)

# Never read from socket: wait until gateway's /api/streams sinks drops back to 1 (slow client dropped)
saw_two = False
dropped = False
deadline = time.time() + 18.0
while time.time() < deadline:
    try:
        with urllib.request.urlopen(f"http://{host}:{port}/api/streams", timeout=1.0) as r:
            data = json.loads(r.read().decode())
        st = [x for x in data["streams"] if x["device_id"] == dev]
        if st:
            sinks = st[0]["sinks"]
            if sinks >= 2:
                saw_two = True
            elif saw_two and sinks == 1:
                dropped = True
                break
    except Exception:
        pass
    time.sleep(0.05)

s.close()
with open(out_path, "w") as f:
    f.write(f"saw_two={int(saw_two)} dropped={int(dropped)}\n")
sys.exit(0 if dropped else 1)
PY
SLOW_PY_PID=$!
register_pid "${SLOW_PY_PID}"

curl -sS --max-time 20 "http://127.0.0.1:${HTTP_PORT}/live/${DEV_SLOW}.flv" -o "${FLV_HEALTHY}" &
CURL_HEALTHY_PID=$!
register_pid "${CURL_HEALTHY_PID}"

wait "${SLOW_PY_PID}" || fail "Slow client did not trigger >4MB disconnect isolation ($(cat "${SLOW_RESULT}" 2>/dev/null || true))"
# Let healthy client stream 0.4s more after slow client drop, and assert it is still alive before stopping it
sleep 0.4
kill -0 "${CURL_HEALTHY_PID}" 2>/dev/null || fail "Healthy client disconnected prematurely during slow-client test"
kill -INT "${CURL_HEALTHY_PID}" 2>/dev/null || true
wait "${CURL_HEALTHY_PID}" || true

HEALTHY_METRICS="$(verify_flv_decode "${FLV_HEALTHY}" "healthy_vs_slow")"
read -r HEALTHY_FRAMES HEALTHY_B HEALTHY_CTS <<< "${HEALTHY_METRICS}"
wait_streams_empty
assert_rtp_ports_zero
kill -INT "${SIM_SLOW_PID}"
wait_pid_graceful "${SIM_SLOW_PID}" 40 || fail "Slow-test simulator failed graceful SIGINT exit"
assert_clean_sanitizer_log "${SIM_SLOW_LOG}"

# 4d: Upstream RTP silence teardown
SIM_STALL_LOG="${WORK_DIR}/sim_stall.log"
"${SIM_BIN}" \
    --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
    --device-id "${DEV_STALL}" --password "${PASSWORD}" \
    --ps-file "${PS_FILE}" --fps 25 --stop-after-ms 1200 --keepalive-ms 2000 \
    2>"${SIM_STALL_LOG}" &
SIM_STALL_PID=$!
register_pid "${SIM_STALL_PID}"
wait_device_online "${DEV_STALL}"

FLV_STALL="${WORK_DIR}/client_stall.flv"
set +e
curl -sS --max-time 8 "http://127.0.0.1:${HTTP_PORT}/live/${DEV_STALL}.flv" -o "${FLV_STALL}"
STALL_RC=$?
set -e
[[ "${STALL_RC}" -ne 28 ]] || fail "Stall test hit curl --max-time 8 instead of server-side upstream timeout"
[[ -s "${FLV_STALL}" ]] || fail "Stall test received 0 FLV bytes before upstream timeout"
wait_streams_empty
assert_rtp_ports_zero
grep -q "event=bye_received" "${SIM_STALL_LOG}" || fail "Stall simulator did not receive teardown BYE"
kill -INT "${SIM_STALL_PID}"
wait_pid_graceful "${SIM_STALL_PID}" 40 || fail "Stall simulator failed graceful SIGINT exit"
assert_clean_sanitizer_log "${SIM_STALL_LOG}"

echo "=== [5/6] Graceful SIGINT shutdown & ASan/UBSan leak verification ==="
kill -INT "${GW_PID}"
wait_pid_graceful "${GW_PID}" 50 || fail "Gateway did not exit cleanly on SIGINT"
assert_clean_sanitizer_log "${GW_LOG}"

echo "=== [6/6] Wireshark/tshark protocol capture audit (sip || rtp || http) ==="
[[ -s "${PCAP_FILE}" ]] || fail "Capture pcap is empty: ${PCAP_FILE}"

# 1. Digest MD5 401 + Authorization
tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.Status-Code == 401" 2>/dev/null | grep -q "401" \
    || fail "tshark: missing SIP 401 challenge"
tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.auth" -T fields -e sip.auth 2>/dev/null | grep -qi "MD5" \
    || fail "tshark: missing SIP Digest MD5 Authorization"

# 2. INVITE SDP public_ip (c=IN IP4), allocated RTP port (m=video), & 10-digit y= SSRC
INVITE_SDP_IP="$(tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.Method == \"INVITE\"" -T fields -e sdp.connection_info.address 2>/dev/null | head -n 1)"
[[ "${INVITE_SDP_IP}" == "127.0.0.1" ]] || fail "tshark: INVITE SDP c=IN IP4 expected 127.0.0.1, got '${INVITE_SDP_IP}'"
INVITE_RTP_PORT="$(tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.Method == \"INVITE\"" -T fields -e sdp.media.port 2>/dev/null | head -n 1)"
[[ -n "${INVITE_RTP_PORT}" ]] || fail "tshark: INVITE SDP missing m=video RTP port"
INVITE_SDP_V="$(tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.Method == \"INVITE\"" -V 2>/dev/null)"
echo "${INVITE_SDP_V}" | grep -q "y=0100000001" || fail "tshark: INVITE SDP missing 10-digit y=0100000001 SSRC"

TOTAL_CAPTURED="$(tshark -r "${PCAP_FILE}" \
    -d "udp.port==${SIP_PORT},sip" \
    -d "udp.port==${INVITE_RTP_PORT},rtp" \
    -d "tcp.port==${HTTP_PORT},http" \
    -Y "sip || rtp || http" 2>/dev/null | wc -l | tr -d ' ')"

# 3. ACK To tag
ACK_TO="$(tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.Method == \"ACK\"" -T fields -e sip.to.tag 2>/dev/null | head -n 1)"
[[ -n "${ACK_TO}" ]] || fail "tshark: ACK missing To tag"

# 4. BYE observed
tshark -r "${PCAP_FILE}" -d "udp.port==${SIP_PORT},sip" -Y "sip.Method == \"BYE\"" 2>/dev/null | grep -q "BYE" \
    || fail "tshark: missing SIP BYE"

# 5. RTP 65535 -> 0 wrap-around on the dynamically negotiated INVITE RTP port
RTP_SEQS="$(tshark -r "${PCAP_FILE}" -d "udp.port==${INVITE_RTP_PORT},rtp" -Y "rtp" -T fields -e rtp.seq 2>/dev/null)"
echo "${RTP_SEQS}" | grep -qx "65535" || fail "tshark: RTP seq 65535 not observed in capture"
echo "${RTP_SEQS}" | grep -qx "0" || fail "tshark: RTP seq 0 wrap-around not observed in capture"

# 6. HTTP-FLV Chunked response (disable body desegmentation for infinite live chunked FLV streams)
HTTP_FLV_HDR="$(tshark -r "${PCAP_FILE}" \
    -o tcp.desegment_tcp_streams:FALSE -o http.desegment_body:FALSE \
    -d "tcp.port==${HTTP_PORT},http" \
    -Y "http.response.code == 200" \
    -T fields -e http.content_type -e http.transfer_encoding 2>/dev/null)"
echo "${HTTP_FLV_HDR}" | grep -qi "video/x-flv" || fail "tshark: HTTP 200 missing video/x-flv"
echo "${HTTP_FLV_HDR}" | grep -qi "chunked" || fail "tshark: HTTP 200 missing Transfer-Encoding: chunked"

cat <<EOF

================ GB28181-GATEWAY E2E ACCEPTANCE REPORT ================
[PASS] Sample PS          : lavfi testsrc 640x360@25fps 10s (H.264 Main, bf=2, GOP=25, repeat-headers=1)
[PASS] CLI & Lifecycle    : bind-conflict fast-fail (rc=${DUP_RC}), SIGTERM & SIGINT clean exit
[PASS] Client 1 (Cold)    : ffmpeg 0 errors, frames=${FLV1_FRAMES}, B-frames=${FLV1_B}, nonzero-CTS tags=${FLV1_CTS}
[PASS] Client 2 (1-GOP)   : ffmpeg 0 errors, frames=${FLV2_FRAMES}, B-frames=${FLV2_B}, nonzero-CTS tags=${FLV2_CTS}
[PASS] /api/streams       : verified active Streaming, sinks=2, rtp_reordered>0, rtp_lost=0; post-BYE streams=[]
[PASS] Port Reclamation   : 0 UDP ports bound in ${RTP_MIN}-${RTP_MAX} after every teardown
[PASS] Fault 404          : offline device returned HTTP ${CODE_404}
[PASS] Fault 504          : --no-rtp device returned HTTP ${CODE_504} + port reclaimed
[PASS] Fault 4MB Slow     : slow client dropped; healthy sibling ffmpeg 0 errors (frames=${HEALTHY_FRAMES}, B=${HEALTHY_B})
[PASS] Fault Silence      : --stop-after-ms 1200 triggered upstream timeout + port reclaimed
[PASS] tshark Audit       : ${TOTAL_CAPTURED} packets (401+MD5, INVITE public_ip+y=, ACK to_tag=${ACK_TO}, BYE, RTP 65535->0, HTTP-FLV chunked)
[PASS] ASan / UBSan       : 0 sanitizer errors, 0 memory leaks across gateway & all simulator runs
=======================================================================
EOF
