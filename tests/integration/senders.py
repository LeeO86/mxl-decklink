#!/usr/bin/env python3
"""IS-05 master_enable of the MXL senders, null and foreign parameters, start errors.

Usage: tests/integration/senders.py [path-to-mxl-decklink]
Mock card, no registry. Leaves its small directory below /dev/shm.
"""
import json
import os
import re
import signal
import subprocess
import sys
import tempfile
import time
import urllib.error
import urllib.request

BIN = sys.argv[1] if len(sys.argv) > 1 else "build/mxl-decklink"
WEB, NMOS = 19184, 13314
ROOT = tempfile.mkdtemp(prefix="mxl-senders.", dir="/dev/shm")
DOMAIN, CONFIG, LOG = f"{ROOT}/own", f"{ROOT}/config", f"{ROOT}/log"
DOMAIN_ID = "abcdef11-1111-4111-8111-111111111111"
VIDEO = "5fbec3b1-1b0f-417d-9059-8b94a47197ed"
AUDIO = ["b3bb5be7-9fe9-4324-a5bb-4c70e1084449", "b3bb5be7-9fe9-4324-a5bb-4c70e1084450"]
ANC = "db3bd465-2772-484f-8fac-830b0471258b"
GONE = "deadbeef-0000-4000-8000-000000000000"
proc = None


def channel(index, direction, label, **more):
    p = f"CH{index}_"
    return {p + "DIRECTION": direction, p + "SUBDEVICE_INDEX": index, p + "VIDEO_MODE": "HD720p50", p + "AUDIO_CHANNEL_COUNT": 8,
            p + "MXL_VIDEO_FLOW_ID": VIDEO, p + "AF0_FLOW_ID": AUDIO[0], p + "AF0_CHANNEL_COUNT": 2, p + "AF0_MAP": "0,1",
            p + "AF1_FLOW_ID": AUDIO[1], p + "AF1_CHANNEL_COUNT": 2, p + "AF1_MAP": "2,3",
            p + "LABEL": label, **{p + k: v for k, v in more.items()}}


INPUT = channel(0, "input", "in", VIDEO_ANC_ENABLE="true", MXL_ANC_FLOW_ID=ANC)
BOTH = {**INPUT, **channel(1, "output", "out")}


def environment(channels, **more):
    env = {"PATH": os.environ["PATH"], "LD_LIBRARY_PATH": os.environ.get("LD_LIBRARY_PATH", ""), "MXL_DECKLINK_BACKEND": "mock",
           "MXL_OUTPUT_DOMAIN_DIR": DOMAIN, "MXL_OUTPUT_DOMAIN_ID": DOMAIN_ID, "MXL_DOMAIN_SCAN_PATH": ROOT, "STATE_DIR": CONFIG,
           "WEB_PORT": WEB, "NMOS_ENABLE": "True", "NMOS_PORT": NMOS, "NMOS_SEED": "senders-test", **channels, **more}
    return {k: str(v) for k, v in env.items()}


def start(channels, **more):
    global proc
    proc = subprocess.Popen([BIN], env=environment(channels, **more), stdout=open(LOG, "a"), stderr=subprocess.STDOUT)
    until("the start", lambda: status()["channels"][0]["state"] == "healthy", 15)


def stop(sig=signal.SIGTERM):
    global proc
    proc.send_signal(sig)
    proc.wait(20)
    proc = None


def http(method, path, body=None, port=NMOS):
    req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method=method, headers={"Content-Type": "application/json"},
                                 data=None if body is None else json.dumps(body).encode())
    try:
        with urllib.request.urlopen(req, timeout=5) as r:
            code, text = r.status, r.read().decode()
    except urllib.error.HTTPError as e:
        code, text = e.code, e.read().decode()
    try:
        return code, json.loads(text)
    except ValueError:
        return code, text


def status():
    return http("GET", "/statusz", port=WEB)[1]


def until(what, condition, limit=1.0):
    begin = time.monotonic()
    while True:
        try:
            if condition():
                return time.monotonic() - begin
        except (OSError, KeyError, TypeError, IndexError):
            pass
        assert time.monotonic() - begin < limit, f"{what}: not within {limit} s"
        time.sleep(0.02)


def flows():
    return {n[:-9] for n in os.listdir(DOMAIN) if n.endswith(".mxl-flow")}


def events(name):
    with open(LOG) as f:
        return [json.loads(line) for line in f if f'"event":"{name}"' in line]


def resource(kind, label):
    return next(r for r in http("GET", f"/x-nmos/node/v1.3/{kind}")[1] if r["label"] == label)


def path(kind, rid):
    return f"/x-nmos/connection/v1.2/single/{kind}/{rid}"


def patch(rid, enable, params=None, mode="activate_immediate", when=None, kind="senders", url=None, expect=(200, 202)):
    body = {"activation": {"mode": mode, "requested_time": when}}
    if enable is not None:
        body["master_enable"] = enable
    if params is not None:
        body["transport_params"] = [params]
    code, answer = http("PATCH", url or path(kind, rid) + "/staged", body)
    assert code in expect, (code, answer)
    return answer


def metric(sender):
    text = http("GET", "/metrics", port=WEB)[1]
    return float(re.search(rf'^mxl_decklink_sender_enabled{{[^}}]*sender="{sender}"[^}}]*}} (\S+)$', text, re.M).group(1))


def agree(rid, on, flow):
    active, staged = (http("GET", f"{path('senders', rid)}/{e}")[1] for e in ("active", "staged"))
    sender = http("GET", f"/x-nmos/node/v1.3/senders/{rid}")[1]
    assert active["master_enable"] is on and staged["master_enable"] is on, (active, staged)
    assert sender["subscription"]["active"] is on, sender
    assert active["transport_params"][0] == {"mxl_domain_id": DOMAIN_ID, "mxl_flow_id": flow}, active
    assert sender["flow_id"] == flow


def run_error(expect, needle, channels, **more):
    r = subprocess.run([BIN], env=environment(channels, **more), capture_output=True, text=True, timeout=20)
    assert r.returncode == expect, (r.returncode, r.stderr + r.stdout)
    assert needle in r.stderr + r.stdout, (needle, r.stderr + r.stdout)


def main():
    every = {VIDEO, *AUDIO, ANC}
    start(BOTH)
    until("all flows", lambda: flows() == every, 5)
    until("the output plays", lambda: status()["channels"][1]["state"] == "healthy", 10)
    audio0 = next(s["id"] for s in http("GET", "/x-nmos/node/v1.3/senders")[1] if s["flow_id"] == AUDIO[0])
    video = resource("senders", "in Video")["id"]
    reconnects = [c["reconnects"] for c in status()["channels"]]

    for rid, flow, name in ((video, VIDEO, "video"), (audio0, AUDIO[0], "audio0")):
        frames = status()["channels"][0]["frames_total"]
        begun = len(events("input_channel_started"))
        patch(rid, False, {"mxl_domain_id": None, "mxl_flow_id": None})
        off = until("the flow goes", lambda: flows() == every - {flow})
        patch(rid, False)  # the same again
        time.sleep(0.5)
        agree(rid, False, flow)
        assert metric(name) == 0
        assert http("GET", "/readyz", port=WEB)[0] == 200
        channel0 = status()["channels"][0]
        assert (channel0 if name == "video" else channel0["audio"]["flows"][0])["sender_enabled"] is False
        assert channel0["frames_total"] >= frames + 15 and channel0["signal_locked"], channel0
        patch(rid, True, {"mxl_domain_id": None, "mxl_flow_id": None})
        on = until("the flow is back", lambda: flows() == every)
        time.sleep(0.2)
        agree(rid, True, flow)
        assert metric(name) == 1
        assert len(events("input_channel_started")) == begun, "the capture was restarted"
        print(f"{name}: gone after {off * 1000:.0f} ms, back after {on * 1000:.0f} ms")
    until("the output plays again", lambda: status()["channels"][1]["state"] == "healthy", 5)
    assert [c["reconnects"] for c in status()["channels"]] == reconnects, "a channel was restarted"
    assert len(events("sender_disabled")) == 2 and len(events("sender_enabled")) == 2
    assert events("sender_disabled")[0]["sender"] == video and events("sender_disabled")[0]["client"] == "127.0.0.1"
    print("ok: one sender off and on, capture, other flows and SDI output go on")

    before = [http("GET", f"{path('senders', video)}/{e}")[1] for e in ("active", "staged")]
    wrong = {"mxl_domain_id": GONE}
    url = path("senders", video) + "/staged"
    doubled = [url[:i] + "/" + url[i:] for i, c in enumerate(url) if c == "/"] + [url + "/"]
    for u in [url, *doubled]:
        expect = (400,) if u == url else (400, 404)
        patch(video, False, wrong, url=u, expect=expect)
        patch(video, None, wrong, mode=None, url=u, expect=expect)
        patch(video, False, wrong, mode="activate_scheduled_relative", when="1:0", url=u, expect=expect)
    code, answer = http("POST", "/x-nmos/connection/v1.2/bulk/senders",
                        [{"id": video, "params": {"master_enable": False, "activation": {"mode": "activate_immediate"}, "transport_params": [wrong]}}])
    assert code == 200 and answer[0]["code"] == 400, answer
    assert before == [http("GET", f"{path('senders', video)}/{e}")[1] for e in ("active", "staged")]
    assert flows() == every
    receiver = resource("receivers", "out Video")["id"]
    patch(receiver, True, {"mxl_domain_id": None, "mxl_flow_id": VIDEO}, kind="receivers")
    assert http("GET", path("receivers", receiver) + "/active")[1]["transport_params"][0] == {"mxl_domain_id": DOMAIN_ID, "mxl_flow_id": VIDEO}
    print("ok: null is the own value, a foreign domain is 400 and changes nothing")

    for kind, channel_label in (("senders", "in"), ("receivers", "out")):
        for name in ("Audio", "Audio 2"):
            hint = resource(kind, f"{channel_label} {name}")["tags"]["urn:x-nmos:tag:grouphint/v1.0"]
            assert hint == [f"{channel_label}:{name}"], hint
    print("ok: the second audio flow has a number")

    # A switch for later is not lost when the channel restarts before.
    patch(video, False, mode="activate_scheduled_relative", when="3:0")
    code, answer = http("PUT", "/api/config", {"set": {"CH0_COMMIT_BATCH_HINT": 2}}, port=WEB)
    assert code == 200 and answer["channels_restarted"] == [0], answer
    until("the scheduled switch", lambda: VIDEO not in flows() and metric("video") == 0, 6)
    agree(video, False, VIDEO)
    stop()
    start(BOTH)
    until("the others after a restart", lambda: flows() == every - {VIDEO}, 5)
    agree(video, False, VIDEO)
    print("ok: a scheduled switch survives a channel restart, off survives a restart")

    # Killed while the sender was on, off at the next start: the old flow goes.
    patch(video, True)
    until("on", lambda: flows() == every)
    until("saved", lambda: len(events("sender_enabled")) == 3)
    time.sleep(0.3)
    stop(signal.SIGKILL)
    assert VIDEO in flows()
    file = f"{CONFIG}/state/connections.json"
    state = json.load(open(file))
    state["resources"][video]["active"]["master_enable"] = False
    json.dump(state, open(file, "w"))
    start(BOTH)
    until("the old flow goes", lambda: flows() == every - {VIDEO}, 5)
    stop()
    print("ok: no old flow on the disk after a kill")

    # Off while the format changes, then on with the id of before the change.
    state["resources"] = {}
    json.dump(state, open(file, "w"))
    seen = len(events("format_change_detected"))
    start({**INPUT, "CH0_VIDEO_MODE": "auto"}, MOCK_FORMAT_CHANGE_AFTER_FRAMES=100, MOCK_FORMAT_CHANGE_MODE="HD1080p25")
    until("the format change", lambda: len(events("format_change_detected")) > seen, 30)
    patch(video, False, {"mxl_flow_id": VIDEO})
    until("the new flows", lambda: len(flows()) == 3 and not flows() & every, 10)
    new = resource("senders", "in Video")["flow_id"]
    assert new != VIDEO and new not in flows()
    agree(video, False, new)
    patch(video, True, {"mxl_flow_id": VIDEO})
    until("on with the new id", lambda: new in flows() and len(flows()) == 4)
    until("active shows it", lambda: http("GET", path("senders", video) + "/active")[1]["transport_params"][0]["mxl_flow_id"] == new)
    agree(video, True, new)
    stop()
    print("ok: a switch during a format change")

    # Another video mode set by the user: the new format has a new flow id, everywhere at once.
    with open(f"{CONFIG}/mxl-decklink.json", "w") as f:
        json.dump({k: str(v) for k, v in INPUT.items()}, f)
    start({})
    until("all flows", lambda: flows() == every)
    code, answer = http("PUT", "/api/config", {"set": {"CH0_VIDEO_MODE": "HD1080p25"}}, port=WEB)
    assert code == 200 and answer["channels_restarted"] == [0], answer
    until("the new flows", lambda: len(flows()) == 4 and not flows() & {VIDEO, ANC} and set(AUDIO) < flows())
    new = resource("senders", "in Video")["flow_id"]
    assert new in flows()
    flow = resource("flows", "in Video")
    assert (flow["id"], flow["frame_height"], flow["grain_rate"]["numerator"]) == (new, 1080, 25), flow
    agree(video, True, new)
    after = flows()
    code, answer = http("PUT", "/api/config", {"set": {"CH0_VIDEO_MODE": "HD1080p25"}}, port=WEB)
    assert code == 200 and answer["channels_restarted"] == [], answer
    for _ in range(2):
        code, answer = http("PUT", "/api/config", {"set": {"CH0_VIDEO_MODE": "HD1080p25", "CH0_MXL_VIDEO_FLOW_ID": VIDEO}}, port=WEB)
        assert code == 422 and "had another video mode" in answer["error"], (code, answer)
    assert flows() == after
    stop()
    start({})
    until("the same flows after a restart", lambda: flows() == after)
    agree(video, True, new)
    stop()
    os.remove(f"{CONFIG}/mxl-decklink.json")
    print("ok: a new video mode gives new flow ids")

    start({**INPUT, **channel(1, "output", "in")})
    assert "'in': channels 0, 1" in events("channel_label_duplicate")[-1]["details"]
    stop()
    other = f"{ROOT}/other"
    os.mkdir(other)
    definition = '{"id":"22222222-2222-4222-8222-222222222222"}'
    with open(f"{other}/domain_def.json", "w") as f:
        f.write(definition)
    run_error(78, "domain_id_mismatch", INPUT, MXL_OUTPUT_DOMAIN_DIR=other, MXL_HISTORY_DURATION_NS=500000000)
    assert os.listdir(other) == ["domain_def.json"] and open(f"{other}/domain_def.json").read() == definition
    run_error(78, "NMOS_DNS_SD", INPUT, NMOS_DNS_SD="maybe")
    run_error(78, "LOG_LEVEL", INPUT, LOG_LEVEL="loud")
    run_error(78, "STATE_DIR", INPUT, CONFIG_DIR="/somewhere")
    run_error(78, "MXL_HISTORY_DURATION_NS", INPUT, MXL_HISTORY_DURATION_NS=1000000, MXL_HISTORY_DURATION_MS=2)
    if not os.path.exists("/dev/blackmagic"):
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../docker/entrypoint.sh")
        assert subprocess.run(["bash", script], env={"PATH": os.environ["PATH"]}, capture_output=True).returncode == 75
    print("ok: same labels, start errors")


try:
    main()
except BaseException:
    print("--- log ---\n" + "".join(open(LOG).readlines()[-15:]), file=sys.stderr)
    raise
finally:
    if proc is not None:
        proc.kill()
