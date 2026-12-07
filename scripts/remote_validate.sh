#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Copyright (c) 2026 Mrunmoy <mrunmoy@gmail.com>
# Reusable, library-agnostic remote validation runner for embedded Linux nodes (e.g. Raspberry Pi 2B).
# Zero mandatory dependencies on Atlas or Nix on the target node; runs inside tmpfs (/tmp/remote-val)
# to avoid SD card wear, enforces exclusive node reservation, survives SSH disconnect, and records
# CPU/RAM/thermal/throttling telemetry + machine-readable manifest.json.

set -euo pipefail

REMOTE_ROOT="/tmp/remote-val"
LOCK_FILE="${REMOTE_ROOT}/.node.lock"

usage() {
    cat <<'EOF'
Usage: scripts/remote_validate.sh <command> <ssh-host> [options]

Commands:
  status  <host>                                   Inspect node model, RAM, temp, throttling, lock
  deploy  <host> --job <id> [--ref <git-ref>]      Deploy commit-pinned source and/or binary to tmpfs
                 [--binary <path>] [--expect-model <substr>]
  run     <host> --job <id> --cmd "<shell-cmd>"    Reserve node exclusively and launch persistent job
                 [--telemetry-interval <sec>]
  monitor <host> --job <id> [--lines <N>]          Show live status, log tail, and thermal/RAM telemetry
  fetch   <host> --job <id> --out <local-dir>      Retrieve manifest.json, job.log, and telemetry.jsonl
  cancel  <host> --job <id>                        Controlled cancellation and lock release
  cleanup <host> --job <id>                        Safely remove finished isolated job directory
EOF
}

die() {
    echo "[remote_validate] ERROR: $*" >&2
    exit 1
}

validate_job_id() {
    local id="$1"
    [[ -n "$id" && "$id" =~ ^[A-Za-z0-9._-]+$ ]] || die "Invalid job id: '$id'"
}

cmd_status() {
    local host="$1"
    ssh -o BatchMode=yes -o ConnectTimeout=8 "$host" bash -s <<EOF
set -euo pipefail
echo "host=\$(hostname) ip=\$(hostname -I | awk '{print \$1}')"
echo "model=\$(tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown)"
echo "kernel=\$(uname -sr) arch=\$(uname -m) bits=\$(getconf LONG_BIT)"
free -m | awk 'NR==2{printf "mem_total_mb=%s mem_used_mb=%s mem_avail_mb=%s\n",\$2,\$3,\$7} NR==3{printf "swap_total_mb=%s swap_used_mb=%s\n",\$2,\$3}'
df -h /tmp | awk 'NR==2{printf "tmpfs_size=%s tmpfs_used=%s tmpfs_avail=%s\n",\$2,\$3,\$4}'
temp=\$(vcgencmd measure_temp 2>/dev/null | cut -d= -f2 || awk '{printf "%.1f'\''C", \$1/1000}' /sys/class/thermal/thermal_zone0/temp 2>/dev/null || echo unknown)
throt=\$(vcgencmd get_throttled 2>/dev/null | cut -d= -f2 || echo unknown)
echo "temp=\$temp throttled=\$throt"
if [ -f "${LOCK_FILE}" ]; then
    cat "${LOCK_FILE}"
else
    echo "reservation=free"
fi
EOF
}

cmd_deploy() {
    local host="$1"; shift
    local job_id="" ref="" bin_path="" expect_model=""
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --job) job_id="$2"; shift 2 ;;
            --ref) ref="$2"; shift 2 ;;
            --binary) bin_path="$2"; shift 2 ;;
            --expect-model) expect_model="$2"; shift 2 ;;
            *) die "Unknown deploy option: $1" ;;
        esac
    done
    validate_job_id "$job_id"

    local remote_dir="${REMOTE_ROOT}/${job_id}"
    local commit_sha="none"
    if [[ -n "$ref" ]]; then
        commit_sha="$(git rev-parse "$ref")"
    fi

    # Verify target model guard and create isolated tmpfs directory
    local model
    model="$(ssh -o BatchMode=yes "$host" "tr -d '\0' < /proc/device-tree/model 2>/dev/null || echo unknown")"
    if [[ -n "$expect_model" && "$model" != *"$expect_model"* ]]; then
        die "Target model mismatch on '$host': got '$model', expected substring '$expect_model'"
    fi

    ssh -o BatchMode=yes "$host" "mkdir -p '${remote_dir}/src' '${remote_dir}/bin'"

    if [[ -n "$ref" ]]; then
        echo "[remote_validate] Streaming commit-pinned source (${commit_sha:0:12}) -> ${host}:${remote_dir}/src"
        git archive --format=tar "$commit_sha" | ssh -o BatchMode=yes "$host" "tar -xf - -C '${remote_dir}/src'"
    fi

    if [[ -n "$bin_path" ]]; then
        [[ -f "$bin_path" ]] || die "Binary not found: $bin_path"
        local bname
        bname="$(basename "$bin_path")"
        echo "[remote_validate] Copying binary ${bname} -> ${host}:${remote_dir}/bin/${bname}"
        scp -q -o BatchMode=yes "$bin_path" "${host}:${remote_dir}/bin/${bname}"
        ssh -o BatchMode=yes "$host" "chmod +x '${remote_dir}/bin/${bname}'"
    fi

    local now_iso
    now_iso="$(date -Iseconds)"
    ssh -o BatchMode=yes "$host" "cat > '${remote_dir}/manifest.json'" <<EOF
{
  "job_id": "${job_id}",
  "commit": "${commit_sha}",
  "host": "${host}",
  "model": "${model}",
  "deployed_at": "${now_iso}",
  "remote_dir": "${remote_dir}",
  "status": "deployed"
}
EOF
    echo "[remote_validate] Deployed job=${job_id} commit=${commit_sha:0:12} model='${model}'"
}

cmd_run() {
    local host="$1"; shift
    local job_id="" cmd="" interval="60"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --job) job_id="$2"; shift 2 ;;
            --cmd) cmd="$2"; shift 2 ;;
            --telemetry-interval) interval="$2"; shift 2 ;;
            *) die "Unknown run option: $1" ;;
        esac
    done
    validate_job_id "$job_id"
    [[ -n "$cmd" ]] || die "--cmd is required"

    local remote_dir="${REMOTE_ROOT}/${job_id}"
    # Encode command in base64 to avoid any SSH quoting issues
    local cmd_b64
    cmd_b64="$(printf '%s' "$cmd" | base64 -w0)"

    ssh -o BatchMode=yes "$host" bash -s -- "$remote_dir" "$job_id" "$cmd_b64" "$interval" <<'REMOTE_EOF'
set -euo pipefail
REMOTE_DIR="$1"
JOB_ID="$2"
CMD_B64="$3"
INTERVAL="$4"
LOCK_FILE="/tmp/remote-val/.node.lock"

[ -d "$REMOTE_DIR" ] || { echo "Job dir missing: $REMOTE_DIR" >&2; exit 1; }

# Exclusive node reservation check
if [ -f "$LOCK_FILE" ]; then
    OLD_PID=$(awk -F= '/^pid=/{print $2}' "$LOCK_FILE" || true)
    OLD_JOB=$(awk -F= '/^job=/{print $2}' "$LOCK_FILE" || true)
    if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
        echo "Node is exclusively reserved by job=$OLD_JOB (pid=$OLD_PID)" >&2
        exit 2
    fi
    rm -f "$LOCK_FILE"
fi

printf '%s\n' "$(echo "$CMD_B64" | base64 -d)" > "${REMOTE_DIR}/payload.sh"
chmod +x "${REMOTE_DIR}/payload.sh"

cat > "${REMOTE_DIR}/runner.sh" <<'WRAP_EOF'
#!/usr/bin/env bash
set -uo pipefail
REMOTE_DIR="$1"
JOB_ID="$2"
INTERVAL="$3"
LOCK_FILE="/tmp/remote-val/.node.lock"

export PATH="$PATH:/usr/sbin:/sbin"
cd "$REMOTE_DIR"
START_ISO="$(date -Iseconds)"
echo "job=${JOB_ID}" > "$LOCK_FILE"
echo "pid=$$" >> "$LOCK_FILE"
echo "started=${START_ISO}" >> "$LOCK_FILE"

python3 - "$REMOTE_DIR/manifest.json" "running" "$START_ISO" "$$" <<'PY'
import json, sys
p, st, ts, pid = sys.argv[1:]
try:
    d = json.load(open(p))
except Exception:
    d = {}
d.update({"status": st, "started_at": ts, "runner_pid": int(pid)})
json.dump(d, open(p, "w"), indent=2)
PY

# Launch payload in its own process group and log stdout/stderr
bash "${REMOTE_DIR}/payload.sh" > "${REMOTE_DIR}/job.log" 2>&1 &
PAYLOAD_PID=$!
echo "$PAYLOAD_PID" > "${REMOTE_DIR}/payload.pid"

# Companion telemetry loop (CPU, RAM, RSS, swap, temp, throttling)
(
    while kill -0 "$PAYLOAD_PID" 2>/dev/null; do
        TS="$(date -Iseconds)"
        TEMP="$(vcgencmd measure_temp 2>/dev/null | sed 's/temp=//;s/'"'"'C//' || awk '{printf "%.1f", $1/1000}' /sys/class/thermal/thermal_zone0/temp 2>/dev/null || echo 0)"
        THROT="$(vcgencmd get_throttled 2>/dev/null | cut -d= -f2 || echo 0x0)"
        MEM_AVAIL="$(free -m | awk 'NR==2{print $7}')"
        SWAP_USED="$(free -m | awk 'NR==3{print $3}')"
        LOAD1="$(awk '{print $1}' /proc/loadavg)"
        RSS_KB="$(ps -o rss= --ppid "$PAYLOAD_PID" -p "$PAYLOAD_PID" 2>/dev/null | awk '{s+=$1} END{print s+0}')"
        printf '{"ts":"%s","temp_c":"%s","throttled":"%s","mem_avail_mb":%s,"swap_used_mb":%s,"load1":%s,"rss_kb":%s}\n' \
            "$TS" "$TEMP" "$THROT" "${MEM_AVAIL:-0}" "${SWAP_USED:-0}" "${LOAD1:-0}" "${RSS_KB:-0}" >> "${REMOTE_DIR}/telemetry.jsonl"
        sleep "$INTERVAL"
    done
) &
TEL_PID=$!

wait "$PAYLOAD_PID"
RC=$?
kill "$TEL_PID" 2>/dev/null || true
wait "$TEL_PID" 2>/dev/null || true

END_ISO="$(date -Iseconds)"
STATUS="passed"
if [ "$RC" -ne 0 ]; then
    STATUS="failed"
fi

python3 - "$REMOTE_DIR/manifest.json" "$STATUS" "$END_ISO" "$RC" <<'PY'
import json, sys
p, st, ts, rc = sys.argv[1:]
try:
    d = json.load(open(p))
except Exception:
    d = {}
d.update({"status": st, "finished_at": ts, "exit_code": int(rc)})
json.dump(d, open(p, "w"), indent=2)
PY

rm -f "$LOCK_FILE"
exit "$RC"
WRAP_EOF
chmod +x "${REMOTE_DIR}/runner.sh"

nohup setsid "${REMOTE_DIR}/runner.sh" "$REMOTE_DIR" "$JOB_ID" "$INTERVAL" >/dev/null 2>&1 < /dev/null &
sleep 1
echo "[remote_validate] Launched persistent job=${JOB_ID} (runner_pid=$!)"
cat "$LOCK_FILE" 2>/dev/null || true
REMOTE_EOF
}

cmd_monitor() {
    local host="$1"; shift
    local job_id="" lines="15"
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --job) job_id="$2"; shift 2 ;;
            --lines) lines="$2"; shift 2 ;;
            *) die "Unknown monitor option: $1" ;;
        esac
    done
    validate_job_id "$job_id"
    local remote_dir="${REMOTE_ROOT}/${job_id}"
    ssh -o BatchMode=yes "$host" bash -s -- "$remote_dir" "$lines" <<'EOF'
set -euo pipefail
D="$1"; N="$2"
[ -d "$D" ] || { echo "No such job dir: $D" >&2; exit 1; }
echo "=== MANIFEST ==="
cat "$D/manifest.json" 2>/dev/null || true
echo ""
echo "=== LATEST TELEMETRY ==="
tail -n 3 "$D/telemetry.jsonl" 2>/dev/null || echo "(no telemetry yet)"
echo "=== LOG TAIL ($N lines) ==="
tail -n "$N" "$D/job.log" 2>/dev/null || echo "(no log yet)"
EOF
}

cmd_fetch() {
    local host="$1"; shift
    local job_id="" out_dir=""
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --job) job_id="$2"; shift 2 ;;
            --out) out_dir="$2"; shift 2 ;;
            *) die "Unknown fetch option: $1" ;;
        esac
    done
    validate_job_id "$job_id"
    [[ -n "$out_dir" ]] || die "--out is required"
    mkdir -p "$out_dir"
    local remote_dir="${REMOTE_ROOT}/${job_id}"
    for f in manifest.json job.log telemetry.jsonl; do
        scp -q -o BatchMode=yes "${host}:${remote_dir}/${f}" "${out_dir}/${f}" 2>/dev/null || true
    done
    echo "[remote_validate] Fetched job=${job_id} artifacts into ${out_dir}"
}

cmd_cancel() {
    local host="$1"; shift
    local job_id=""
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --job) job_id="$2"; shift 2 ;;
            *) die "Unknown cancel option: $1" ;;
        esac
    done
    validate_job_id "$job_id"
    local remote_dir="${REMOTE_ROOT}/${job_id}"
    ssh -o BatchMode=yes "$host" bash -s -- "$remote_dir" <<'EOF'
set -euo pipefail
D="$1"
LOCK_FILE="/tmp/remote-val/.node.lock"
if [ -f "$D/payload.pid" ]; then
    PID=$(cat "$D/payload.pid")
    kill -TERM -- "-$PID" "$PID" 2>/dev/null || true
    sleep 2
    kill -KILL -- "-$PID" "$PID" 2>/dev/null || true
fi
if [ -f "$D/manifest.json" ]; then
    python3 - "$D/manifest.json" <<'PY'
import json, sys, datetime
p = sys.argv[1]
d = json.load(open(p))
d.update({"status": "cancelled", "finished_at": datetime.datetime.now().isoformat()})
json.dump(d, open(p, "w"), indent=2)
PY
fi
rm -f "$LOCK_FILE"
echo "[remote_validate] Cancelled job in $D and released node lock"
EOF
}

cmd_cleanup() {
    local host="$1"; shift
    local job_id=""
    while [[ $# -gt 0 ]]; do
        case "$1" in
            --job) job_id="$2"; shift 2 ;;
            *) die "Unknown cleanup option: $1" ;;
        esac
    done
    validate_job_id "$job_id"
    local remote_dir="${REMOTE_ROOT}/${job_id}"
    ssh -o BatchMode=yes "$host" bash -s -- "$remote_dir" "$job_id" <<'EOF'
set -euo pipefail
D="$1"; J="$2"
LOCK_FILE="/tmp/remote-val/.node.lock"
if [ -f "$LOCK_FILE" ] && grep -q "^job=${J}$" "$LOCK_FILE"; then
    PID=$(awk -F= '/^pid=/{print $2}' "$LOCK_FILE" || true)
    if [ -n "$PID" ] && kill -0 "$PID" 2>/dev/null; then
        echo "Refusing cleanup while job=$J is running (pid=$PID)" >&2
        exit 1
    fi
fi
rm -rf "$D"
echo "[remote_validate] Cleaned up $D"
EOF
}

[[ $# -ge 2 ]] || { usage; exit 1; }
SUBCMD="$1"; HOST="$2"; shift 2
case "$SUBCMD" in
    status)  cmd_status  "$HOST" "$@" ;;
    deploy)  cmd_deploy  "$HOST" "$@" ;;
    run)     cmd_run     "$HOST" "$@" ;;
    monitor) cmd_monitor "$HOST" "$@" ;;
    fetch)   cmd_fetch   "$HOST" "$@" ;;
    cancel)  cmd_cancel  "$HOST" "$@" ;;
    cleanup) cmd_cleanup "$HOST" "$@" ;;
    *) usage; exit 1 ;;
esac
