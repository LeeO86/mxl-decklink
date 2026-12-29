# Conformance

How mxl-decklink meets the contract for MXL media functions. Status: met, gap, or not applicable. § means `SPECIFICATION.md`. "Tested with the image" means by hand with the container image and the mock card, not in CI. Nothing here was tested with a real DeckLink card. A SHOULD that is not met is a gap too, with "SHOULD" in the text.

108 met, 22 gaps, 59 not applicable.

| Id | Status | Evidence |
| --- | --- | --- |
| CON-1 | met | This table. The gaps below are open. |
| CON-2 | met | This table. |
| CON-3 | met | This table: a deviation from a SHOULD is a gap with "SHOULD" in the text. |
| CON-4 | met | This file. |
| CFG-1 | met | §4; one optional JSON file (`MXL_CONFIG_FILE`). |
| CFG-2 | met | `tests/unit/test_store.cpp`, §4.5. |
| CFG-3 | met | Unknown environment variables are ignored. Only names of removed settings are refused (§4.4, §7.1). |
| CFG-4 | met | Exit 78 with the name of the setting. Tested with the image. |
| CFG-5 | gap | §4 has name, default and meaning. Whether a change needs a restart is described by group (§7.5.3), not per setting. |
| CFG-6 | met | `MXL_HISTORY_DURATION_NS` and `STATE_DIR` are read, the older `MXL_HISTORY_DURATION_MS` and `CONFIG_DIR` stay. Both names set and different: exit 78. |
| CFG-7 | not applicable | There are no secrets. |
| CFG-8 | met | Nothing is fetched at start, and no proxy is used. |
| CFG-9 | met | The environment wins over `mxl-decklink.json`. `connections.json` holds routes only. |
| MXL-1 | met | §7.6. Every activation scans again. Two directories with one domain id: the live flow is read, `tests/unit/test_flow_reopen.cpp` "two directories with one domain id". |
| MXL-2 | met | `adoptOutputDomain()` in `src/mxlbridge/domainscan.cpp`; `tests/integration/platform-lifecycle.sh`. |
| MXL-3 | met | Log `domain_id_mismatch`, exit 78, the file stays. Tested with the image, with a set id and with an id from `NMOS_SEED`. |
| MXL-4 | met | Only `MXL_OUTPUT_DOMAIN_DIR` is written. With another id in it the start ends with exit 78. Without a configured id and seed the id in the directory is taken over. |
| MXL-5 | met | `domain_def.json` and `options.json` are only written when they are missing. Same file after a restart, tested with the image. |
| MXL-6 | met | No `hostIPC` in `deploy/`; tested in containers with their own IPC namespace. |
| MXL-7 | met | `video/v210`, `video/v210a`, `audio/float32`, `video/smpte291`. |
| MXL-8 | gap | A format change seen on an `auto` input gives new flow ids (§3.8), and so does another `CHx_VIDEO_MODE` set in the web UI (`tests/integration/senders.py`). Another `CHx_PIXEL_FORMAT` or `CHx_AFn_CHANNEL_COUNT`, or a mode or id set by the environment, keeps the id; the README tells the user to set a new one. |
| MXL-9 | met | `MXL_HISTORY_DURATION_MS`, 200 ms without it (or `MXL_HISTORY_DURATION_NS`). |
| MXL-10 | met | README "What an instance writes and needs". |
| MXL-11 | met | The hint is at least the samples of one frame, the size of a commit (`src/channel/input_channel.cpp`). Video commits whole grains. |
| MXL-12 | gap | `tests/unit/test_flow_reopen.cpp`: the new picture and the new sound within 3 s. 12 cases with containers, see the pull request. During a gap the last picture is held without a time limit, on purpose: the SDI output must not stop. The channel is `degraded` then, and `mxl_decklink_frames_repeated_total` counts. |
| MXL-13 | met | Video: `mxl_decklink_frames_repeated_total{reason}`. Audio: `mxl_decklink_input_missing_samples_total{input}`, stalls in `mxl_decklink_source_stalls_total`. |
| MXL-14 | met | `CHx_READ_OFFSET_GRAINS`. |
| MXL-15 | met | Commit in `docker/Dockerfile` and `.github/workflows/ci.yaml`. |
| MXL-16 | not applicable | A rule for the whole installation; the commit is in the label `io.dmf.mxl.revision`. |
| MXL-17 | met | A change of the commit is an entry of its own in `CHANGELOG.md`. |
| MXL-18 | met | `mxlGarbageCollectFlows` runs on the own domain only. Before the removal the id is read again; a directory with another id, with another domain inside or with a flow that another instance writes stays (`tests/unit/test_domainscan.cpp`). |
| TIM-1 | met | MXL time functions (§3.5). |
| TIM-2 | not applicable | A gateway, see CLS-5. |
| TIM-3 | met | Log `timing_untrusted`, `timing_trusted` in `/readyz` and as metric; the start goes on. Not tested on a host with a wrong offset. |
| TIM-4 | met | One sync group for the video and audio of an output (§2.4); `tests/unit/test_flow_reopen.cpp` checks that both stay in step. |
| TIM-5 | gap | Documented (§2.6). SHOULD: there is no metric for the delay. |
| NMOS-1 | met | nmos-cpp; `tests/integration/nmos-smoke.sh`. The AMWA suites are not part of this repository. |
| NMOS-2 | met | `tests/integration/nmos-smoke.sh`. |
| NMOS-3 | gap | All ids follow from the seed (`tests/unit/test_nmos_routing.cpp`, `nmos-smoke.sh`), except the flow ids: they are settings, and after a format change they are derived from them with a counter that starts again with the process. |
| NMOS-4 | met | The id depends on the number x in `CHx_` and n in `AFn_`, not on the order or the label. |
| NMOS-5 | met | `tests/unit/test_nmos_routing.cpp`. |
| NMOS-6 | met | `NMOS_LABEL`. Tested with the image and a registry. |
| NMOS-7 | met | On node and device. Tested with the image and a registry. |
| NMOS-8 | met | `<group>:Video`, `:Audio`, `:Data`. |
| NMOS-9 | met | README "What an instance writes and needs". |
| NMOS-10 | gap | The labels of one channel are unique (`<label> Audio`, `<label> Audio 2`), also in the group hint. Equal `CHx_LABEL` values are not refused, only warned about. |
| NMOS-11 | gap | A label change in the web UI is in IS-04 at once. SHOULD: the web UI does not warn that planned connections use the label. |
| NMOS-12 | met | `CHx_DIRECTION`, `CHx_VIDEO_MODE`, `CHx_AFn_CHANNEL_COUNT`. |
| NMOS-13 | met | §4.1. |
| NMOS-14 | met | Default `false` (§4.1); no browse, no mDNS, no Avahi or D-Bus. |
| NMOS-15 | met | Registry stopped and back empty: node and all resources return in about 2 s, media goes on. Tested with the image and nmos-cpp-registry; `tests/integration/platform-lifecycle.sh`. |
| NMOS-16 | met | `src/nmos/node.cpp`. All hrefs checked with a registry. |
| NMOS-17 | met | The default is the first non-loopback IPv4. |
| NMOS-18 | not applicable | There are no public browser URLs. |
| NMOS-19 | met | Also after a format change and after a sender is switched off and on. Tested with the image. |
| NMOS-20 | met | `tests/integration/nmos-smoke.sh`. |
| NMOS-21 | met | Tested with containers: off and on without other parameters, moving again after 0.5 s. |
| NMOS-22 | gap | IS-04 and IS-05 agree after IS-05 activations, format changes and changes of flow, active flag and label in the web UI. A channel that is added or removed in the web UI, or its new format, appears in NMOS only after a restart. |
| NMOS-23 | met | A flow that is not there yet is accepted. An unknown domain is refused with 400 and the reason (§7.7). |
| NMOS-24 | met | `state/connections.json`, `tests/integration/nmos-smoke.sh`; also tested after SIGKILL. |
| NMOS-25 | met | It never changes other nodes. |
| NMOS-26 | met | 400 with the reason, `/active` unchanged, `tests/integration/nmos-smoke.sh`. |
| NMOS-27 | met | Answers were immediate in the tests. While the card cannot be opened the API is not up, see HLT-5. |
| NET-1 | met | `WEB_PORT`, `NMOS_PORT`; the NMOS WebSocket port is `NMOS_PORT` + 1 (README). |
| NET-2 | met | Two instances in one network namespace. Tested with the image. |
| NET-3 | met | Exit 75 for `WEB_PORT` and the NMOS ports, `tests/integration/nmos-smoke.sh`; tested with the image. |
| NET-4 | met | `deploy/mxl-decklink.yaml` uses the pod network. |
| NET-5 | not applicable | There are no such listeners. |
| NET-6 | not applicable | There are no internal listeners. |
| NET-7 | gap | One HTML file without external content, no other ports. SHOULD: the API is called with absolute paths, so it does not work under a sub-path. |
| NET-8 | not applicable | There are no uploads. |
| HLT-1 | met | §7.1: housekeeping and card callbacks, 10 s; `tests/unit/test_senders.cpp`. A channel's supervisor thread is not watched here, because a slow card is normal: after 60 s it gives a log line and the state `degraded`. |
| HLT-2 | gap | `/readyz` is 200 when `MXL_HEALTH_MIN_HEALTHY_CHANNELS` channels are set up (default 1; an output always counts), so flows of other inputs can still be missing. |
| HLT-3 | met | `tests/integration/smoke.sh`: 200 without an SDI signal. |
| HLT-4 | gap | The web port is fine with 1200 connections that send nothing. The same on `NMOS_PORT` takes `/livez` away until they close: nmos-cpp has no connection limit. |
| HLT-5 | gap | While the card cannot be opened (up to 10 tries, some minutes) the web server is not up yet, so `/livez` does not answer. |
| HLT-6 | gap | 75, 78 and 143 as in the contract, tested with the image; 75 also when `/dev/blackmagic` is missing. One more code: 2, when another program changes the card profile. |
| SHD-1 | met | 143 after less than 1 s in the lab, node deleted, then the domain removed; `tests/integration/platform-lifecycle.sh`. |
| SHD-2 | met | See MXL-18; the scan root itself is refused (`mxl_cleanup_refused`). |
| SHD-3 | not applicable | There are no child processes or long jobs. |
| SHD-4 | met | Less than 1 s with a registry that does not answer. Tested with the image. |
| SHD-5 | met | SIGKILL and start: same ids, route restored, domain used again. Tested with the image. |
| SHD-6 | met | `strategy: Recreate` in `deploy/`. |
| STA-1 | met | `CONFIG_DIR`, default `/config`. |
| STA-2 | met | Only operator state is written; there is no library and no runtime data. |
| STA-3 | met | README "What an instance writes and needs". |
| STA-4 | met | Settings and routes are read before the channels start. |
| STA-5 | met | `src/util/atomicfile.cpp`. No database. |
| STA-6 | gap | SHOULD: `connections.json` also holds the directory of a route's domain. It is only used while no domain with the id is found. |
| STA-7 | met | The keys are the names of the settings; an unreadable `connections.json` is moved aside, not deleted. |
| STA-8 | not applicable | There is no library. |
| STA-9 | not applicable | There is no library. |
| STA-10 | not applicable | There are no uploads. |
| STA-11 | met | `tests/unit/test_store.cpp`: a write that fails leaves the old file. |
| STA-12 | met | Outputs return to their routes after a restart; `NMOS_RESUME_CONNECTIONS=false` turns it off. |
| STA-13 | not applicable | There are no secrets. |
| EXP-1 | gap | The export has the settings of the configuration file, not the routes in `connections.json` and not settings from the environment. |
| EXP-2 | met | `POST /api/v1/config/import`. |
| EXP-3 | met | README "HTTP API": an import replaces the file and applies at the next start. There are no media files. |
| EXP-4 | not applicable | There are no secrets. |
| EXP-5 | not applicable | There are no media files. |
| API-1 | gap | Documented (§7.5.6), but only export and import are below `/api/v1`; the others are `/api/...`. |
| API-2 | gap | SHOULD: the web UI asks every 2 to 3 s, there is no WebSocket. A slow client does not block others (`tests/integration/slow_client.py`). |
| API-3 | met | The state comes from the server. |
| API-4 | not applicable | There is no token. |
| API-5 | met | `/api/status`, `mxl_decklink_info`. |
| OBS-1 | met | `src/ops/metrics.cpp`. |
| OBS-2 | met | `mxl_decklink_`. |
| OBS-3 | met | §7.3. New names are only added. |
| OBS-4 | met | Card, channel, sub-device and reason. The flow id is a label of one info metric; it changes only with a route or a format. |
| OBS-5 | met | `mxl_decklink_info{version,mxl_version,backend}`. |
| OBS-6 | met | `mxl_decklink_timing_trusted`. |
| OBS-7 | met | `mxl_decklink_realtime_active`. |
| OBS-8 | met | Late, dropped and repeated frames per channel and cause; missing audio samples per input. |
| OBS-9 | met | `/metrics` is made from counters in memory, on the web thread. |
| OBS-10 | met | JSON lines with a level; repeated media errors at most once a second (§2.4). |
| OBS-11 | met | `tests/unit/test_metrics.cpp`. |
| PRV-1 | not applicable | There is no preview. |
| PRV-2 | not applicable | There is no preview. |
| PRV-3 | not applicable | There is no preview. |
| PRV-4 | not applicable | There is no preview. |
| PRV-5 | not applicable | There is no preview. |
| PRV-6 | not applicable | There is no preview. |
| PRV-7 | not applicable | There is no preview. |
| PRV-8 | not applicable | There is no preview. |
| WID-1 | not applicable | There are no widgets. |
| WID-2 | not applicable | There are no widgets. |
| WID-3 | not applicable | There are no widgets. |
| WID-4 | not applicable | There are no widgets. |
| WID-5 | not applicable | There are no widgets. |
| WID-6 | not applicable | There are no widgets. |
| WID-7 | not applicable | There are no widgets. |
| WID-8 | not applicable | There are no widgets. |
| WID-9 | not applicable | There are no widgets. |
| WID-10 | not applicable | There are no widgets. |
| WID-11 | not applicable | There are no widgets. |
| WID-12 | not applicable | There are no widgets. |
| TAL-1 | not applicable | Takes no part in tally. |
| TAL-2 | not applicable | Takes no part in tally. |
| TAL-3 | not applicable | Takes no part in tally. |
| TAL-4 | not applicable | Takes no part in tally. |
| TAL-5 | not applicable | Takes no part in tally. |
| TAL-6 | not applicable | Takes no part in tally. |
| TAL-7 | not applicable | No MXL signal is passed through: receivers feed SDI outputs, senders come from SDI inputs. |
| SEC-1 | met | uid 1000 in the image; tested with uid 12345. The group of `/dev/blackmagic` must be added. |
| SEC-2 | met | No capability is needed (§5.3). Tested with all dropped and `no-new-privileges`, with the mock card. |
| SEC-3 | met | Tested with a read-only root file system and without a writable `/tmp`. |
| SEC-4 | not applicable | It always creates its output domain below the MXL root. |
| SEC-5 | met | There are no file uploads. A request is at most 1 MiB. |
| RES-1 | gap | §6.3 has estimates, not measured values. |
| RES-2 | met | No fixed CPUs; `MXL_CPU_PIN_LIST` is optional. |
| RES-3 | not applicable | There are no memory checks. |
| RES-4 | met | No CPU flags beyond the x86-64 baseline. |
| RES-5 | met | Nothing prevents exclusive CPUs; `deploy/mxl-decklink.yaml` has requests equal to limits. |
| RES-6 | met | README "What an instance writes and needs". |
| RT-1 | met | `RT_SCHED`, default `false`. It stays off: the callbacks that carry the media run on threads of the DeckLink library (RT-5). |
| RT-2 | gap | `MXL_REALTIME_PRIORITY` is 50 by default and may be up to 99. |
| RT-3 | gap | The binary has no file capability, so `SYS_NICE` has no effect. An rtprio limit works (§5.3). |
| RT-4 | met | Log `rt_priority_failed`, `mxl_decklink_realtime_active` 0. Tested with the image. |
| RT-5 | gap | The thread with real-time scheduling supervises the channel: it opens flows and writes log lines. The callbacks that carry the media run on threads of the DeckLink library. |
| GPU-1 | met | No GPU is used (README). |
| GPU-2 | not applicable | No GPU is used. |
| GPU-3 | not applicable | No GPU is used. |
| CLS-1 | met | The device nodes and the group are documented (README, §5.2, §6.1). No host network and no capabilities. |
| CLS-2 | met | Ids and domain stay; readers go on after a restart. `MXL_CLEANUP_ON_EXIT` is `false` by default. |
| CLS-3 | not applicable | This node is for MXL only. The ST 2110 node of an IP card is a separate one, in the card (README). |
| CLS-4 | met | See NMOS-3 and NMOS-4; labels are settings. |
| CLS-5 | met | §3.5: hardware reference clock calibrated against TAI, or the host's TAI clock. |
| CLS-6 | not applicable | Not a replication agent. |
| REL-1 | met | Tags `X.Y.Z` are never pushed twice (`.github/workflows/container.yaml`). `X.Y` and `X` are not published; `nightly-dev` moves. |
| REL-2 | met | `CHANGELOG.md`. |
| REL-3 | met | `docker/Dockerfile`, `.github/workflows/container.yaml`; `.version` has the number from the next release on. |
| REL-4 | met | The integration tests run on every pull request, on `main`, and again before the image of a tag is built. The image build runs the unit tests. |
| REL-5 | met | `tests/integration/platform-lifecycle.sh`; the same ids after a restart in `tests/integration/nmos-smoke.sh`. |
| REL-6 | met | List and texts are written by `docker/licenses.sh` while the image is built. |
| REL-7 | met | Examples use documentation addresses. The history of the repository is not rewritten. |
| REL-8 | gap | The release has tag, image digest and notes. MXL commit, rollback and hardware tests are not listed for every release. |
| REL-9 | met | In `CHANGELOG.md`. |
| PLT-1 | not applicable | For the platform. |
| PLT-2 | not applicable | For the platform. |
| PLT-3 | not applicable | For the platform. |
| PLT-4 | not applicable | For the platform. |
| PLT-5 | not applicable | For the platform. |
| PLT-6 | not applicable | For the platform. |
| PLT-7 | not applicable | For the platform. |
| PLT-8 | not applicable | For the platform. |
| PLT-9 | not applicable | For the platform. |
| PLT-10 | not applicable | For the platform. |
| PLT-11 | not applicable | For the platform. |
