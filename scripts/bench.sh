#!/usr/bin/env bash
set -euo pipefail

# Reproducible Release performance benchmark for gb28181-gateway:
# - Isolated bench instance: SIP 127.0.0.1:15060, HTTP 127.0.0.1:18080, RTP 11000-12000
# - Never touches any existing gateway/simulator processes outside this script
# - Multi-stream capacity sweep: 1 / 4 / 8 / 16 / 32 streams x 60s
# - First-frame latency: 10x cold-start + 10x mid-stream 1-GOP instant start (medians)

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "${SCRIPT_DIR}/.." && pwd)"
BUILD_DIR="${BUILD_DIR:-${REPO_ROOT}/build-release}"
GATEWAY_BIN="${BUILD_DIR}/gb28181_gateway"
SIM_BIN="${BUILD_DIR}/gb_simulator"

SIP_PORT="${SIP_PORT:-15060}"
HTTP_PORT="${HTTP_PORT:-18080}"
RTP_MIN="${RTP_MIN:-11000}"
RTP_MAX="${RTP_MAX:-12000}"
TIERS="${TIERS:-1 4 8 16 32}"
DURATION_SEC="${DURATION_SEC:-60}"
LATENCY_RUNS="${LATENCY_RUNS:-10}"
REORDER_PCT="${REORDER_PCT:-0}"
SEED="${SEED:-42}"
PS_FILE="${PS_FILE:-${REPO_ROOT}/test.ps}"

[[ -x "${GATEWAY_BIN}" ]] || { echo "ERROR: missing ${GATEWAY_BIN}" >&2; exit 1; }
[[ -x "${SIM_BIN}" ]] || { echo "ERROR: missing ${SIM_BIN}" >&2; exit 1; }
for cmd in curl python3 awk; do
    command -v "${cmd}" >/dev/null 2>&1 || { echo "ERROR: missing ${cmd}" >&2; exit 1; }
done

WORK_DIR="$(mktemp -d /tmp/gb28181_bench.XXXXXX)"
ALL_PIDS=()

track_pid() {
    ALL_PIDS+=("$1")
}

kill_pid_list() {
    local sig="$1"
    shift || true
    for pid in "$@"; do
        if [[ -n "${pid}" ]] && kill -0 "${pid}" 2>/dev/null; then
            kill "-${sig}" "${pid}" 2>/dev/null || true
        fi
    done
}

wait_pid_list() {
    for pid in "$@"; do
        if [[ -n "${pid}" ]]; then
            wait "${pid}" 2>/dev/null || true
        fi
    done
}

cleanup() {
    local rc=$?
    trap - EXIT INT TERM
    set +e
    kill_pid_list INT "${ALL_PIDS[@]:-}"
    sleep 0.3
    kill_pid_list TERM "${ALL_PIDS[@]:-}"
    sleep 0.2
    kill_pid_list KILL "${ALL_PIDS[@]:-}"
    wait_pid_list "${ALL_PIDS[@]:-}"
    rm -rf "${WORK_DIR}"
    exit "${rc}"
}
trap 'exit 130' INT
trap 'exit 143' TERM
trap cleanup EXIT

if [[ ! -s "${PS_FILE}" ]]; then
    PS_FILE="${WORK_DIR}/test.ps"
    bash "${SCRIPT_DIR}/generate_test_ps.sh" "${PS_FILE}" </dev/null
fi

# Independent bench-only random password & temporary config (never written into repo)
BENCH_PW="$(python3 -c 'import secrets, string; c = string.ascii_letters + string.digits; print("".join(secrets.choice(c) for _ in range(20)))')"
BENCH_CFG="${WORK_DIR}/gateway_bench.toml"
cat > "${BENCH_CFG}" <<EOF
[sip]
sip_ip = "127.0.0.1"
sip_port = ${SIP_PORT}
sip_domain = "3402000000"
sip_id = "34020000002000000001"
public_ip = "127.0.0.1"
password = "${BENCH_PW}"
keepalive_timeout_ms = 90000
nonce_ttl_ms = 30000

[rtp]
rtp_port_min = ${RTP_MIN}
rtp_port_max = ${RTP_MAX}
rtp_reorder_window = 64
rtp_reorder_timeout_ms = 40

[stream]
invite_timeout_ms = 5000
upstream_timeout_ms = 10000
idle_timeout_ms = 400

[http]
http_port = ${HTTP_PORT}
slow_client_max_bytes = 4194304
EOF
chmod 600 "${BENCH_CFG}"

# Host metadata
CPU_MODEL="$(awk -F: '/model name/ {gsub(/^[ \t]+/, "", $2); print $2; exit}' /proc/cpuinfo)"
CPU_CORES="$(nproc)"
MEM_TOTAL="$(awk '/MemTotal/ {printf "%.2f GiB", $2/1024/1024}' /proc/meminfo)"
KERNEL_VER="$(uname -sr)"
RMEM_MAX="$(cat /proc/sys/net/core/rmem_max)"
PS_BYTES="$(stat -c%s "${PS_FILE}")"
CLK_TCK="$(getconf CLK_TCK)"

echo "================ GB28181-GATEWAY BENCHMARK ENV ================"
echo "Kernel      : ${KERNEL_VER}"
echo "CPU         : ${CPU_CORES} vCPU (${CPU_MODEL})"
echo "Memory      : ${MEM_TOTAL}"
echo "rmem_max    : ${RMEM_MAX} bytes"
echo "Gateway Bin : ${GATEWAY_BIN}"
echo "Sample PS   : ${PS_FILE} (${PS_BYTES} bytes, 640x360@25fps Main bf=2 ~4.5Mbps)"
echo "Bench Ports : SIP 127.0.0.1:${SIP_PORT}, HTTP 127.0.0.1:${HTTP_PORT}, RTP ${RTP_MIN}-${RTP_MAX}"
echo "Parameters  : tiers=[${TIERS}] duration=${DURATION_SEC}s reorder=${REORDER_PCT}% latency_runs=${LATENCY_RUNS}"
echo "==============================================================="

# Start isolated bench gateway
GW_LOG="${WORK_DIR}/gateway_bench.log"
"${GATEWAY_BIN}" -c "${BENCH_CFG}" </dev/null >"${GW_LOG}" 2>&1 &
GW_PID=$!
track_pid "${GW_PID}"

for _ in $(seq 1 50); do
    if curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" >/dev/null 2>&1; then
        break
    fi
    sleep 0.1
done
curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" >/dev/null

wait_devices_online() {
    local expected_csv="$1"
    for _ in $(seq 1 150); do
        if curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" | python3 -c '
import json, sys
want = set(sys.argv[1].split(","))
got = {d["device_id"] for d in json.load(sys.stdin).get("devices", [])}
sys.exit(0 if want.issubset(got) else 1)
' "${expected_csv}"; then
            return 0
        fi
        sleep 0.1
    done
    echo "ERROR: timed out waiting for tier devices online" >&2
    return 1
}

wait_streams_empty() {
    for _ in $(seq 1 100); do
        if curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" | grep -q '"streams":\[\]'; then
            return 0
        fi
        sleep 0.1
    done
    echo "ERROR: timed out waiting for streams to drain" >&2
    return 1
}

read_proc_ticks() {
    awk '{print $14 + $15}' "/proc/$1/stat"
}

read_proc_rss_kb() {
    awk '/^VmRSS:/ {print $2}' "/proc/$1/status"
}

RESULTS_CSV="${WORK_DIR}/tier_results.csv"
echo "streams,active_streams,cpu_pct,rss_avg_mb,rss_peak_mb,rtp_received,rtp_lost,total_frames,total_bytes,throughput_mbps" > "${RESULTS_CSV}"

echo ""
echo "=== [Part 1] Multi-stream Capacity Sweep (${DURATION_SEC}s per tier) ==="
for N in ${TIERS}; do
    echo "--- Running tier: ${N} concurrent stream(s) for ${DURATION_SEC}s ---"
    TIER_SIM_PIDS=()
    TIER_CURL_PIDS=()
    DEV_IDS=()

    for i in $(seq 1 "${N}"); do
        DEV_ID="$(printf '34020000001320%02d%04d' "${N}" "${i}")"
        DEV_IDS+=("${DEV_ID}")
        "${SIM_BIN}" \
            --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
            --device-id "${DEV_ID}" --password "${BENCH_PW}" \
            --ps-file "${PS_FILE}" --fps 25 \
            --start-seq 65520 --reorder "${REORDER_PCT}" --loss 0 --seed "$((SEED + i))" \
            --keepalive-ms 30000 \
            </dev/null >"${WORK_DIR}/sim_${N}_${i}.log" 2>&1 &
        spid=$!
        TIER_SIM_PIDS+=("${spid}")
        track_pid "${spid}"
    done

    DEV_CSV="$(IFS=,; echo "${DEV_IDS[*]}")"
    wait_devices_online "${DEV_CSV}"

    for idx in "${!DEV_IDS[@]}"; do
        DEV_ID="${DEV_IDS[$idx]}"
        BYTE_FILE="${WORK_DIR}/bytes_${N}_${idx}.txt"
        rm -f "${BYTE_FILE}"
        (
            curl -sS --max-time "${DURATION_SEC}" -o /dev/null -w "%{size_download}\n" \
                "http://127.0.0.1:${HTTP_PORT}/live/${DEV_ID}.flv" >"${BYTE_FILE}" 2>/dev/null || true
        ) &
        cpid=$!
        TIER_CURL_PIDS+=("${cpid}")
        track_pid "${cpid}"
    done

    # Allow brief ramp-up for cold-start INVITE/ACK, then sample steady-state window
    RAMP_SEC=2
    if [[ "${DURATION_SEC}" -le 5 ]]; then
        RAMP_SEC=1
    fi
    sleep "${RAMP_SEC}"

    TICKS_START="$(read_proc_ticks "${GW_PID}")"
    WALL_START="$(python3 -c 'import time; print(f"{time.monotonic():.6f}")')"

    RSS_SAMPLES_FILE="${WORK_DIR}/rss_${N}.txt"
    : > "${RSS_SAMPLES_FILE}"
    SAMPLE_END_SEC=$((DURATION_SEC - 1))
    ELAPSED="${RAMP_SEC}"
    while [[ "${ELAPSED}" -lt "${SAMPLE_END_SEC}" ]]; do
        read_proc_rss_kb "${GW_PID}" >> "${RSS_SAMPLES_FILE}"
        STEP=2
        if [[ $((ELAPSED + STEP)) -gt "${SAMPLE_END_SEC}" ]]; then
            STEP=$((SAMPLE_END_SEC - ELAPSED))
        fi
        sleep "${STEP}"
        ELAPSED=$((ELAPSED + STEP))
    done
    read_proc_rss_kb "${GW_PID}" >> "${RSS_SAMPLES_FILE}"

    # Snapshot /api/streams and CPU right before curl clients finish
    API_SNAP="${WORK_DIR}/api_${N}.json"
    curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" > "${API_SNAP}"
    TICKS_END="$(read_proc_ticks "${GW_PID}")"
    WALL_END="$(python3 -c 'import time; print(f"{time.monotonic():.6f}")')"

    wait_pid_list "${TIER_CURL_PIDS[@]}"

    # Aggregate metrics cleanly in Python
    ROW="$(python3 - "${N}" "${DURATION_SEC}" "${CLK_TCK}" "${TICKS_START}" "${TICKS_END}" "${WALL_START}" "${WALL_END}" "${RSS_SAMPLES_FILE}" "${API_SNAP}" "${WORK_DIR}" <<'PY'
import glob, json, os, sys

n = int(sys.argv[1])
dur = float(sys.argv[2])
clk_tck = float(sys.argv[3])
t0, t1 = int(sys.argv[4]), int(sys.argv[5])
w0, w1 = float(sys.argv[6]), float(sys.argv[7])
rss_path, api_path, work_dir = sys.argv[8], sys.argv[9], sys.argv[10]

wall = max(0.001, w1 - w0)
cpu_pct = ((t1 - t0) / clk_tck) / wall * 100.0

rss_kb = [int(x.strip()) for x in open(rss_path) if x.strip()]
rss_avg_mb = (sum(rss_kb) / len(rss_kb)) / 1024.0 if rss_kb else 0.0
rss_peak_mb = max(rss_kb) / 1024.0 if rss_kb else 0.0

api = json.load(open(api_path))
streams = api.get("streams", [])
active = sum(1 for s in streams if s.get("state") == "Streaming")
rtp_recv = sum(int(s.get("rtp_received", 0)) for s in streams)
rtp_lost = sum(int(s.get("rtp_lost", 0)) for s in streams)
frames = sum(int(s.get("frames", 0)) for s in streams)

total_bytes = 0
for p in glob.glob(os.path.join(work_dir, f"bytes_{n}_*.txt")):
    txt = open(p).read().strip()
    if txt:
        total_bytes += int(txt.splitlines()[-1])

mbps = (total_bytes * 8.0) / dur / 1e6
print(f"{n},{active},{cpu_pct:.1f},{rss_avg_mb:.1f},{rss_peak_mb:.1f},{rtp_recv},{rtp_lost},{frames},{total_bytes},{mbps:.2f}")
PY
)"
    echo "${ROW}" >> "${RESULTS_CSV}"
    echo "  -> ${ROW}"

    # Tear down tier simulators & wait for clean drain
    kill_pid_list INT "${TIER_SIM_PIDS[@]}"
    wait_pid_list "${TIER_SIM_PIDS[@]}"
    wait_streams_empty
    sleep 0.5
done

echo ""
echo "=== [Part 2] First-Frame Latency Benchmark (${LATENCY_RUNS}x Cold Start + ${LATENCY_RUNS}x Mid-Stream 1-GOP) ==="
LAT_DEV="34020000001320000901"
"${SIM_BIN}" \
    --server-ip 127.0.0.1 --server-port "${SIP_PORT}" \
    --device-id "${LAT_DEV}" --password "${BENCH_PW}" \
    --ps-file "${PS_FILE}" --fps 25 \
    --start-seq 65520 --reorder 0 --loss 0 --seed 42 \
    --keepalive-ms 30000 \
    </dev/null >"${WORK_DIR}/sim_latency.log" 2>&1 &
LAT_SIM_PID=$!
track_pid "${LAT_SIM_PID}"

for _ in $(seq 1 50); do
    if curl -fsS "http://127.0.0.1:${HTTP_PORT}/api/streams" | grep -q "\"device_id\":\"${LAT_DEV}\""; then
        break
    fi
    sleep 0.1
done

LATENCY_PROBE_PY="${WORK_DIR}/probe_first_frame.py"
cat > "${LATENCY_PROBE_PY}" <<'PY'
import socket, sys, time

host, port, dev = sys.argv[1], int(sys.argv[2]), sys.argv[3]
t0 = time.perf_counter()
s = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
s.settimeout(8.0)
s.connect((host, port))
s.sendall(f"GET /live/{dev}.flv HTTP/1.1\r\nHost: {host}\r\n\r\n".encode())

raw = bytearray()
hdr_done = False
chunk_buf = bytearray()
flv = bytearray()
chunk_state = "size"
chunk_rem = 0

def consume_chunks():
    global chunk_state, chunk_rem
    while True:
        if chunk_state == "size":
            idx = chunk_buf.find(b"\r\n")
            if idx < 0:
                return
            line = bytes(chunk_buf[:idx]).decode().split(";")[0].strip()
            del chunk_buf[:idx + 2]
            chunk_rem = int(line, 16)
            if chunk_rem == 0:
                chunk_state = "eof"
                return
            chunk_state = "data"
        elif chunk_state == "data":
            if len(chunk_buf) < chunk_rem + 2:
                return
            flv.extend(chunk_buf[:chunk_rem])
            del chunk_buf[:chunk_rem + 2]
            chunk_state = "size"
        else:
            return

def has_first_video_frame():
    if len(flv) < 13:
        return False
    off = 13
    while off + 11 <= len(flv):
        tag_type = flv[off]
        size = (flv[off + 1] << 16) | (flv[off + 2] << 8) | flv[off + 3]
        if off + 11 + size + 4 > len(flv):
            return False
        if tag_type == 9 and size >= 5 and flv[off + 11 + 1] == 1:
            return True
        off += 11 + size + 4
    return False

first_frame_ms = None
while first_frame_ms is None:
    data = s.recv(65536)
    if not data:
        break
    if not hdr_done:
        raw.extend(data)
        sep = raw.find(b"\r\n\r\n")
        if sep >= 0:
            hdr = bytes(raw[:sep]).decode(errors="ignore")
            if "200 OK" not in hdr:
                raise RuntimeError(f"Non-200 HTTP response: {hdr.splitlines()[0]}")
            chunk_buf.extend(raw[sep + 4:])
            raw.clear()
            hdr_done = True
            consume_chunks()
            if has_first_video_frame():
                first_frame_ms = (time.perf_counter() - t0) * 1000.0
    else:
        chunk_buf.extend(data)
        consume_chunks()
        if has_first_video_frame():
            first_frame_ms = (time.perf_counter() - t0) * 1000.0

s.close()
if first_frame_ms is None:
    raise RuntimeError("Stream ended before first complete FLV video frame tag")
print(f"{first_frame_ms:.2f}")
PY

COLD_SAMPLES=()
for r in $(seq 1 "${LATENCY_RUNS}"); do
    wait_streams_empty
    ms="$(python3 "${LATENCY_PROBE_PY}" 127.0.0.1 "${HTTP_PORT}" "${LAT_DEV}")"
    COLD_SAMPLES+=("${ms}")
    echo "  Cold start #${r}: ${ms} ms"
done

# Mid-stream 1-GOP instant start: hold stream warm with 1 background viewer
curl -sS "http://127.0.0.1:${HTTP_PORT}/live/${LAT_DEV}.flv" -o /dev/null 2>/dev/null &
HOLDER_PID=$!
track_pid "${HOLDER_PID}"
sleep 1.5

MID_SAMPLES=()
for r in $(seq 1 "${LATENCY_RUNS}"); do
    ms="$(python3 "${LATENCY_PROBE_PY}" 127.0.0.1 "${HTTP_PORT}" "${LAT_DEV}")"
    MID_SAMPLES+=("${ms}")
    echo "  Mid-stream #${r}: ${ms} ms"
    sleep 0.2
done

kill_pid_list INT "${HOLDER_PID}" "${LAT_SIM_PID}"
wait_pid_list "${HOLDER_PID}" "${LAT_SIM_PID}"
wait_streams_empty

echo ""
echo "================ BENCHMARK SUMMARY ================"
python3 - "${RESULTS_CSV}" "${COLD_SAMPLES[*]}" "${MID_SAMPLES[*]}" <<'PY'
import csv, statistics, sys

csv_path = sys.argv[1]
cold = [float(x) for x in sys.argv[2].split() if x]
mid = [float(x) for x in sys.argv[3].split() if x]

print("| 并发路数 | 活跃流数 | 网关 CPU (%) | RSS 均值 (MiB) | RSS 峰值 (MiB) | RTP 收包 | RTP 丢包 | 总帧数 | 拉流总字节 (MB) | 聚合吞吐 (Mbps) |")
print("| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |")
with open(csv_path) as f:
    for row in csv.DictReader(f):
        mb = int(row["total_bytes"]) / (1024 * 1024)
        print(f'| {row["streams"]} | {row["active_streams"]} | {row["cpu_pct"]}% | {row["rss_avg_mb"]} | {row["rss_peak_mb"]} | {row["rtp_received"]} | {row["rtp_lost"]} | {row["total_frames"]} | {mb:.2f} | {row["throughput_mbps"]} |')

def summarize(name, vals):
    s = sorted(vals)
    med = statistics.median(s)
    p95 = s[min(len(s) - 1, int(round(0.95 * (len(s) - 1))))]
    print(f"{name}: median={med:.2f} ms, min={s[0]:.2f} ms, p95={p95:.2f} ms, max={s[-1]:.2f} ms, samples={[round(v,2) for v in vals]}")

print("")
summarize("Cold Start (首帧延迟)", cold)
summarize("Mid-Stream 1-GOP (秒开延迟)", mid)
PY
echo "==================================================="
