#!/usr/bin/env bash
# Integration smoke test: runs the full binary with the mock DeckLink backend
# against a real MXL domain in tmpfs (IMPLEMENTATION_PLAN.md §6.2).
#
# Usage: tests/integration/smoke.sh [path-to-mxl-decklink]
set -u -o pipefail

BIN="${1:-build/mxl-decklink}"
WEB_PORT="${WEB_PORT_OVERRIDE:-19080}"

FAILURES=0
PID=""
DOMAIN=""

say() { echo "[smoke] $*"; }

fail() {
    echo "[smoke] FAIL: $*" >&2
    FAILURES=$((FAILURES + 1))
}

cleanup() {
    if [[ -n "$PID" ]] && kill -0 "$PID" 2>/dev/null; then
        kill -9 "$PID" 2>/dev/null || true
    fi
    [[ -n "$DOMAIN" ]] && rm -rf "$DOMAIN"
}
trap cleanup EXIT

require_cmd() {
    command -v "$1" >/dev/null || { echo "[smoke] missing tool: $1" >&2; exit 2; }
}
require_cmd curl
require_cmd python3

[[ -x "$BIN" ]] || { echo "[smoke] binary not found: $BIN" >&2; exit 2; }

common_env() {
    # HD720p50 keeps the ring footprint small enough for a 64 MiB /dev/shm.
    # exec so that a backgrounded `common_env … &` yields the binary's PID in
    # $! (kill/wait must target the binary, not a wrapper subshell).
    exec env -i \
        PATH="$PATH" \
        LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        MXL_DECKLINK_BACKEND=mock \
        MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
        MXL_DOMAIN_PATH="$DOMAIN" \
        WEB_PORT="$WEB_PORT" \
        LOG_LEVEL=info \
        CH0_DIRECTION=input \
        CH0_SUBDEVICE_INDEX=0 \
        CH0_VIDEO_MODE=HD720p50 \
        CH0_AUDIO_CHANNEL_COUNT=2 \
        CH0_VIDEO_ANC_ENABLE=true \
        CH0_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
        CH0_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
        CH0_AF0_CHANNEL_COUNT=2 \
        CH0_AF0_MAP=0,1 \
        CH0_MXL_ANC_FLOW_ID=db3bd465-2772-484f-8fac-830b0471258b \
        CH0_LABEL=smoke-in \
        CH1_DIRECTION=output \
        CH1_SUBDEVICE_INDEX=0 \
        CH1_VIDEO_MODE=HD720p50 \
        CH1_AUDIO_CHANNEL_COUNT=2 \
        CH1_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
        CH1_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
        CH1_AF0_CHANNEL_COUNT=2 \
        CH1_AF0_MAP=0,1 \
        CH1_LABEL=smoke-out \
        "$@"
}

http_code() {
    curl -s -o /dev/null -w '%{http_code}' --max-time 3 "http://127.0.0.1:$WEB_PORT$1" 2>/dev/null
}

wait_for_readyz() {
    local deadline=$(( $(date +%s) + $1 ))
    while (( $(date +%s) < deadline )); do
        [[ "$(http_code /readyz)" == "200" ]] && return 0
        sleep 0.5
    done
    return 1
}

statusz_field() {
    curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/statusz" |
        python3 -c "
import json, sys
data = json.load(sys.stdin)
ch = [c for c in data['channels'] if c['label'] == '$1'][0]
print(ch['$2'])
"
}

# ---------------------------------------------------------------------------
say "test 1: invalid configuration exits 78 (EX_CONFIG)"
env -i PATH="$PATH" LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
    MXL_DECKLINK_BACKEND=mock MXL_DECKLINK_CARD_INDEX=0 \
    CH0_DIRECTION=input CH0_SUBDEVICE_INDEX=0 \
    CH0_MXL_VIDEO_FLOW_ID=not-a-uuid \
    "$BIN" >/dev/null 2>&1
rc=$?
[[ $rc == 78 ]] || fail "expected exit 78 for invalid UUID, got $rc"

DOMAIN=$(mktemp -d /dev/shm/mxl-smoke.XXXXXX)
env -i PATH="$PATH" LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
    MXL_DECKLINK_CARD_ID=0xa1b2c3d4 MXL_DOMAIN_PATH="$DOMAIN" \
    DIRECTION=input MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
    CH0_DIRECTION=input \
    "$BIN" >/dev/null 2>&1
rc=$?
[[ $rc == 78 ]] || fail "expected exit 78 for mixed v1.0/v1.1 env, got $rc"
rm -rf "$DOMAIN"
DOMAIN=""

# ---------------------------------------------------------------------------
say "test 1b: first-deploy empty config brings the web UI up"
EMPTY_DOMAIN=$(mktemp -d /dev/shm/mxl-smoke.XXXXXX)
DOMAIN="$EMPTY_DOMAIN"
env -i PATH="$PATH" LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
    MXL_DECKLINK_BACKEND=mock MXL_DOMAIN_PATH="$EMPTY_DOMAIN" \
    WEB_PORT="$WEB_PORT" LOG_LEVEL=info \
    "$BIN" >/tmp/mxl-smoke-empty-$$.log 2>&1 &
PID=$!
if ! wait_for_readyz 20; then
    fail "empty config: /readyz did not reach 200"
    sed -n '1,40p' /tmp/mxl-smoke-empty-$$.log >&2
else
    chans=$(curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/api/status" |
        python3 -c "import json,sys; print(len(json.load(sys.stdin).get('channels',['x'])))") || chans=err
    [[ "$chans" == "0" ]] || fail "empty config: expected 0 channels, got $chans"
    [[ "$(http_code /)" == "200" ]] || fail "empty config: web UI not served"
    say "empty config: UI up with 0 channels"
fi
kill -TERM "$PID" 2>/dev/null
wait "$PID" 2>/dev/null || true
PID=""
rm -rf "$EMPTY_DOMAIN"
DOMAIN=""
rm -f /tmp/mxl-smoke-empty-$$.log

# ---------------------------------------------------------------------------
say "test 2: end-to-end input+output channels on the mock card"
DOMAIN=$(mktemp -d /dev/shm/mxl-smoke.XXXXXX)
LOG="/tmp/mxl-smoke-$$.log"
common_env "$BIN" >"$LOG" 2>&1 &
PID=$!

if ! wait_for_readyz 30; then
    fail "/readyz did not reach 200 within 30 s"
    sed -n '1,50p' "$LOG" >&2
else
    say "/readyz is 200"
fi

sleep 3

state_in=$(statusz_field smoke-in state) || state_in=err
state_out=$(statusz_field smoke-out state) || state_out=err
[[ "$state_in" == "healthy" ]] || fail "input channel state: $state_in"
[[ "$state_out" == "healthy" ]] || fail "output channel state: $state_out"

grains1=$(statusz_field smoke-in grains_committed) || grains1=0
sleep 2
grains2=$(statusz_field smoke-in grains_committed) || grains2=0
if (( grains2 <= grains1 )); then
    fail "input grains not advancing: $grains1 → $grains2"
else
    say "input grains advancing at rate: $grains1 → $grains2"
fi
# ~50 fps: expect roughly 100 grains in 2 s (accept 60–140).
delta=$((grains2 - grains1))
if (( delta < 60 || delta > 140 )); then
    fail "grain rate implausible for 50 fps: $delta grains in 2 s"
fi

out_frames1=$(statusz_field smoke-out frames_total) || out_frames1=0
sleep 1
out_frames2=$(statusz_field smoke-out frames_total) || out_frames2=0
(( out_frames2 > out_frames1 )) || fail "output frames not advancing: $out_frames1 → $out_frames2"
# The output set CHx_SDI_LEVEL (default A) and reports the effective signalling.
sdi_out=$(statusz_field smoke-out sdi_output) || sdi_out=err
[[ "$sdi_out" == *"'smpte_level': 'A'"* && "$sdi_out" == *"'link_configuration': 'single'"* && "$sdi_out" == *"'requested_level': 'A'"* ]] ||
    fail "/statusz sdi_output of the output: $sdi_out"

# MXL domain must contain the flows.
for flow in 5fbec3b1-1b0f-417d-9059-8b94a47197ed b3bb5be7-9fe9-4324-a5bb-4c70e1084449 db3bd465-2772-484f-8fac-830b0471258b; do
    [[ -e "$DOMAIN/$flow.mxl-flow" || -d "$DOMAIN/$flow" ]] || fail "flow $flow not materialized in domain"
done

metrics=$(curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/metrics")
echo "$metrics" | grep -q 'mxl_decklink_frames_total{.*channel_label="smoke-in".*}' || fail "frames_total metric missing"
echo "$metrics" | grep -q 'mxl_decklink_grains_committed_total' || fail "grains_committed metric missing"
echo "$metrics" | grep -q 'mxl_decklink_grain_commit_latency_seconds_bucket' || fail "commit latency histogram missing"
echo "$metrics" | grep -q 'mxl_decklink_active_video_flow_id' || fail "active flow info metric missing"
frames_metric=$(echo "$metrics" | grep 'mxl_decklink_frames_total' | grep 'smoke-in' | awk '{print $NF}')
python3 - "$frames_metric" <<'EOF' || fail "frames_total metric not > 0"
import sys
raise SystemExit(0 if float(sys.argv[1]) > 0 else 1)
EOF

say "test 2b: a silent client and a client that never reads do not stall /livez and /metrics"
python3 "$(dirname "$0")/slow_client.py" "$WEB_PORT" 10 / || fail "slow or silent client stalled the web server"

say "test 3: graceful shutdown exits 143 within the grace period"
kill -TERM "$PID"
shutdown_ok=1
for _ in $(seq 1 100); do
    if ! kill -0 "$PID" 2>/dev/null; then
        shutdown_ok=0
        break
    fi
    sleep 0.1
done
if (( shutdown_ok != 0 )); then
    fail "process did not exit within 10 s of SIGTERM"
else
    wait "$PID"
    rc=$?
    [[ $rc == 143 ]] || fail "expected exit 143 on SIGTERM, got $rc"
fi
PID=""

# ---------------------------------------------------------------------------
say "test 4: signal loss degrades the channel; /readyz stays 200 (it does not wait for a signal)"
rm -rf "$DOMAIN"; DOMAIN=$(mktemp -d /dev/shm/mxl-smoke.XXXXXX)
LOG2="/tmp/mxl-smoke-loss-$$.log"
common_env \
    MXL_HEALTH_MIN_HEALTHY_CHANNELS=2 \
    MOCK_SIGNAL_LOSS_AFTER_FRAMES=150 \
    MOCK_SIGNAL_LOSS_DURATION_FRAMES=150 \
    "$BIN" >"$LOG2" 2>&1 &
PID=$!

wait_for_readyz 30 || fail "signal-loss run: /readyz did not reach 200"

# The outage starts after 3 s (150 frames at 50 fps) and lasts 3 s.
for state in degraded healthy; do
    seen=0
    deadline=$(( $(date +%s) + 12 ))
    while (( $(date +%s) < deadline )); do
        [[ "$(http_code /readyz)" == "200" ]] || fail "/readyz is not 200 while the signal is lost"
        if [[ "$(statusz_field smoke-in state)" == "$state" ]]; then
            seen=1
            break
        fi
        sleep 0.2
    done
    (( seen == 1 )) || fail "the input did not become $state"
done
kill -0 "$PID" 2>/dev/null || fail "process died during signal loss"
grep -q '"event":"signal_lost"' "$LOG2" || fail "signal_lost event not logged"

kill -TERM "$PID" 2>/dev/null
wait "$PID" 2>/dev/null
PID=""

# ---------------------------------------------------------------------------
say "test 5: auto format change replaces the video flow with a new UUID (§3.8)"
rm -rf "$DOMAIN"; DOMAIN=$(mktemp -d /dev/shm/mxl-smoke.XXXXXX)
# Short domain history keeps the HD1080p50 auto-start ring inside a 64 MiB /dev/shm.
printf '{"urn:x-mxl:option:history_duration/v1.0": 100000000}' > "$DOMAIN/options.json"
LOG3="/tmp/mxl-smoke-fc-$$.log"
fc_env() {
    exec env -i \
        PATH="$PATH" LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        MXL_DECKLINK_BACKEND=mock MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
        MXL_DOMAIN_PATH="$DOMAIN" WEB_PORT="$WEB_PORT" \
        MOCK_FORMAT_CHANGE_AFTER_FRAMES=100 MOCK_FORMAT_CHANGE_MODE=HD720p50 \
        CH0_DIRECTION=input CH0_SUBDEVICE_INDEX=0 CH0_VIDEO_MODE=auto \
        CH0_AUDIO_CHANNEL_COUNT=2 \
        CH0_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
        CH0_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
        CH0_AF0_CHANNEL_COUNT=2 \
        CH0_AF0_MAP=0,1 \
        CH0_LABEL=smoke-fc \
        "$BIN"
}
fc_env >"$LOG3" 2>&1 &
PID=$!

wait_for_readyz 30 || fail "format-change run: /readyz did not reach 200"
# The change fires after 2 s (100 frames at 50 fps) + 5 s reader grace.
new_flow=""
deadline=$(( $(date +%s) + 20 ))
while (( $(date +%s) < deadline )); do
    flow=$(statusz_field smoke-fc active_video_flow_id 2>/dev/null) || flow=""
    if [[ -n "$flow" && "$flow" != "5fbec3b1-1b0f-417d-9059-8b94a47197ed" ]]; then
        new_flow="$flow"
        break
    fi
    sleep 0.5
done
if [[ -z "$new_flow" ]]; then
    fail "video flow UUID was not replaced after the format change"
else
    say "flow replaced: 5fbec3b1-… → $new_flow"
fi
[[ "$(statusz_field smoke-fc state)" == "healthy" ]] || sleep 1
[[ "$(statusz_field smoke-fc state)" == "healthy" ]] || fail "format-change run: channel did not return to healthy"
grep -q '"event":"video_flow_replaced"' "$LOG3" || fail "video_flow_replaced event not logged"

kill -TERM "$PID" 2>/dev/null
wait "$PID" 2>/dev/null
rc=$?
[[ $rc == 143 ]] || fail "format-change run: expected exit 143 on SIGTERM, got $rc"
PID=""

# ---------------------------------------------------------------------------
say "test 6: web interface — config API, live channel apply, domain browser (§7.5/§7.6)"
rm -rf "$DOMAIN"
SCANROOT=$(mktemp -d /dev/shm/mxl-smoke.XXXXXX)
DOMAIN="$SCANROOT" # cleanup trap removes the scan root
WEBDOMAIN="$SCANROOT/main"
mkdir -p "$WEBDOMAIN"
printf '{"urn:x-mxl:option:history_duration/v1.0": 100000000}' > "$WEBDOMAIN/options.json"
CONFDIR=$(mktemp -d /tmp/mxl-smoke-conf.XXXXXX)
LOG4="/tmp/mxl-smoke-web-$$.log"
web_env() {
    exec env -i \
        PATH="$PATH" LD_LIBRARY_PATH="${LD_LIBRARY_PATH:-}" \
        MXL_DECKLINK_BACKEND=mock MXL_DECKLINK_CARD_ID=0xa1b2c3d4 \
        MXL_DOMAIN_PATH="$WEBDOMAIN" MXL_DOMAIN_SCAN_PATH="$SCANROOT" \
        MXL_CONFIG_FILE="$CONFDIR/config.json" \
        WEB_PORT="$WEB_PORT" \
        CH0_DIRECTION=input CH0_SUBDEVICE_INDEX=0 CH0_VIDEO_MODE=HD720p50 \
        CH0_AUDIO_CHANNEL_COUNT=2 \
        CH0_MXL_VIDEO_FLOW_ID=5fbec3b1-1b0f-417d-9059-8b94a47197ed \
        CH0_AF0_FLOW_ID=b3bb5be7-9fe9-4324-a5bb-4c70e1084449 \
        CH0_AF0_CHANNEL_COUNT=2 \
        CH0_AF0_MAP=0,1 \
        CH0_LABEL=smoke-web-in \
        "$BIN"
}
web_env >"$LOG4" 2>&1 &
PID=$!
wait_for_readyz 30 || fail "web run: /readyz did not reach 200"

webapi() { curl -s --max-time 5 "http://127.0.0.1:$WEB_PORT$1"; }

# UI page and status endpoint (same port as health/metrics).
# Do not use `curl | grep -q` under `pipefail`: grep exits on the first match
# while curl/echo is still writing → SIGPIPE → false failure (flaky once the
# embedded SPA grew past ~100 KiB).
page=$(webapi /) || page=""
grep -q "mxl-decklink" <<<"$page" || fail "web UI index page not served (got ${#page} bytes)"
# Health and metrics share WEB_PORT.
[[ "$(http_code /livez)" == "200" ]] || fail "/livez not on WEB_PORT"
curl -s --max-time 3 "http://127.0.0.1:$WEB_PORT/metrics" | grep mxl_decklink_frames_total >/dev/null \
    || fail "/metrics not on WEB_PORT"
state=$(webapi /api/status | python3 -c "import json,sys; print(json.load(sys.stdin)['channels'][0]['state'])") || state=err
[[ "$state" == "healthy" ]] || fail "web /api/status channel state: $state"
webapi /api/status | python3 -c "
import json,sys
c = json.load(sys.stdin)['channels'][0]
a = c.get('audio') or {}
assert a.get('enabled') is True, a
assert a.get('deck_channel_count') == 2, a
assert len(a.get('flows') or []) == 1, a
assert a['flows'][0]['channel_count'] == 2, a
assert a['flows'][0]['map'] == [0, 1], a
assert a['flows'][0].get('mxl_present') is True, a
" || fail "web /api/status missing audio overview"

# Card status includes the detected input mode from the mock.
detected=$(webapi /api/card | python3 -c "import json,sys; print(json.load(sys.stdin)['subdevices'][0]['status']['detected_input_mode'])") || detected=err
[[ "$detected" == "HD720p50" ]] || fail "web /api/card detected input mode: $detected"

# The card's SDI output signalling is reported; no output has set it in this run (the mock's default is Level B).
level=$(webapi /api/card | python3 -c "import json,sys; print(json.load(sys.stdin)['subdevices'][0]['status']['sdi_output']['smpte_level'])") || level=err
[[ "$level" == "B" ]] || fail "web /api/card sdi_output.smpte_level: $level"

# Domain scan sees the current domain; flow browser lists CH0's flows.
webapi /api/domains | python3 -c "
import json,sys
d = json.load(sys.stdin)
assert any(x['current'] and x['flow_count'] >= 2 for x in d['domains']), d
" || fail "web /api/domains did not report the current domain with flows"
webapi "/api/flows" | grep -q "video/v210" || fail "web /api/flows missing the video flow"

# Domain creation round-trip.
curl -s --max-time 5 -X POST "http://127.0.0.1:$WEB_PORT/api/domains" \
    -d "{\"path\":\"$SCANROOT/created\",\"label\":\"smoke\",\"history_ms\":120}" | grep -q '"ok":true' || fail "domain creation failed"
[[ -f "$SCANROOT/created/domain_def.json" && -f "$SCANROOT/created/options.json" ]] || fail "created domain missing marker files"

# Live channel apply: add an output channel (loopback), env keys immutable.
curl -s --max-time 5 -X PUT "http://127.0.0.1:$WEB_PORT/api/config" -d '{
    "set": {"CH1_DIRECTION":"output","CH1_SUBDEVICE_INDEX":"0","CH1_VIDEO_MODE":"HD720p50",
            "CH1_AUDIO_CHANNEL_COUNT":"2","CH1_MXL_VIDEO_FLOW_ID":"5fbec3b1-1b0f-417d-9059-8b94a47197ed",
            "CH1_AF0_FLOW_ID":"b3bb5be7-9fe9-4324-a5bb-4c70e1084449","CH1_AF0_CHANNEL_COUNT":"2","CH1_AF0_MAP":"0,1","CH1_LABEL":"smoke-web-out"}}' \
    | grep -q '"channels_added":\[1\]' || fail "live channel add via /api/config failed"
sleep 3
out_state=$(webapi /api/status | python3 -c "
import json,sys
chans = {c['index']: c for c in json.load(sys.stdin)['channels']}
print(chans.get(1, {}).get('state', 'missing'))") || out_state=err
[[ "$out_state" == "healthy" ]] || fail "dynamically added output channel state: $out_state"
grep -q '"CH1_DIRECTION": "output"' "$CONFDIR/config.json" || fail "config file was not persisted"

curl -s --max-time 5 -X PUT "http://127.0.0.1:$WEB_PORT/api/config" -d '{"set":{"CH0_DIRECTION":"output"}}' \
    | grep -q "environment variable" || fail "env-supplied key was not rejected as immutable"

kill -TERM "$PID" 2>/dev/null
wait "$PID" 2>/dev/null
rc=$?
[[ $rc == 143 ]] || fail "web run: expected exit 143 on SIGTERM, got $rc"
PID=""
rm -rf "$CONFDIR"
rm -f "$LOG" "$LOG2" "$LOG3" "$LOG4"

# ---------------------------------------------------------------------------
if (( FAILURES > 0 )); then
    echo "[smoke] $FAILURES failure(s)" >&2
    exit 1
fi
say "all smoke tests passed"
