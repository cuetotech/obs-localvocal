# LocalVocal Pi bilingual caption appliance

A separate, native HDMI kiosk for **Raspberry Pi 3 Model B**. It does not
run OBS or require a LocalVocal plugin binary, browser, local LLM, or
other computer. Candidate only: offline tests pass; physical Pi, paid API,
and bilingual audio quality are not yet qualified.

## Hardware and OS

* Pi 3B (1 GB RAM), 16+ GB microSD, reliable 5 V / 2.5 A micro-USB power supply,
  HDMI display, USB class-compliant microphone, and internet (Ethernet preferred).
* The Pi's 3.5 mm TRRS port is **audio/composite output**, not a microphone input.
  Use a USB microphone or a USB sound adapter with microphone input. For a
  church PA/mixer, use a suitable isolated USB **line input**, not a speaker or
  amplified signal wired into a mic input.
* Install **Raspberry Pi OS Lite 32-bit** using Raspberry Pi Imager (no desktop).
  ARM64 is also allowed by the installer but not qualified. Select the correct SD
  card; flashing erases it. Prefer a new card and retain the original card.
  Set hostname, administrative account, network and SSH/key access in Imager.
  The kiosk will have its own password-locked service account. It never requires
  an operator login, keyboard, or mouse after initial setup.
* Use a monitor connected before power-up and KMS HDMI configuration from the
  standard Pi OS image. Test late HDMI insertion separately; no hotplug claim.

## One-time setup, then plug and go

From an authorized workstation, copy **this exact directory** from the approved
candidate branch or reviewed patch onto the Pi. Do not copy the OBS build or
a credential file into Git. The isolated candidate is published on `pi-kiosk`; do not merge it into the OBS branch for the auxiliary pilot.

From your one-time SSH session:

```sh
cd ~/pi-kiosk
sudo sh install.sh
sudo systemctl start localvocal-kiosk.service
systemctl status localvocal-kiosk.service --no-pager
```

Fresh installation starts in **offline demo mode** (two original bilingual
sample sentences alternate, and no microphone or API request occurs). It is
enabled for subsequent boots. Confirm both scripts/font directions on HDMI,
then reboot once and verify it opens automatically.

After offline acceptance, provision a restricted, project-specific API key
for the chosen OpenAI API project. Obtain agreement to send speech to the
provider before switching modes. On the Pi, use an authorized SSH session:

```sh
sudoedit /etc/localvocal-kiosk/openai.key
sudo chmod 0600 /etc/localvocal-kiosk/openai.key
sudoedit /etc/localvocal-kiosk/config.json
# Change "demo_mode": true to false
sudo systemctl restart localvocal-kiosk.service
```

Paste only the key into the root-owned key file (no quotes, no shell
assignment). The key is read by systemd as a service credential, never
placed on the command line, and separated from repo and configuration.
Do not expose the device as a public endpoint; no inbound HTTP listener is
installed. Remove remote administration access if no longer required.
The installer preserves an existing configuration and key, refuses an active
display manager, and only enables the kiosk. It is intended for a dedicated Pi.

After provisioning: **plug in USB mic + HDMI + power**. Fullscreen translation
opens automatically without OBS, keyboard, mouse, or login. Cloud inference
requires functioning internet, DNS, a correct device clock, TLS, account
access and billing. Ethernet is more predictable than congested Wi-Fi.

## Architecture and behavior

ALSA captures 16 kHz mono signed PCM through the USB device. The local energy
gate uses 30 ms frames, ~300 ms pre-roll, 120 ms onset, ~540 ms ending silence,
and a 4.5-second maximum segment. It trims long trailing silence and never
uploads overlapping segments. This is a **simple energy gate, not a trained
speech VAD**. Music, crowds and room noise may trigger it; test an actual
mic/mixer feed and adjust `rms_threshold`. A neural VAD could be considered
later if measured false activations justify the added dependency.

1. Send the bounded in-memory WAV to `POST /v1/audio/transcriptions` with
   `gpt-transcribe`, repeated `languages[]=ko` and `languages[]=en`, and a
   bounded terminology hint. It returns original text and detected language(s).
2. Send only that finalized text and optional previous finalized same-language
   lines to `POST /v1/responses` with `gpt-6-luna`, reasoning disabled,
   `store:false`, 384 output tokens, strict JSON schema, no tools. Its job is
   to translate the current utterance only. Korean → English, English → Korean;
   mixed/uncertain detection chooses the predominant language of the current
   utterance when defensible. If neither can be identified, leave translation
   blank rather than guessing. Original and translation appear together only when a valid pair is ready. No word-by-word partial STT or direct live interpretation is
   claimed. Other approved model selection: `gpt-6.1-terra` (quality tradeoff).
3. A Tk/X11 display (Noto Sans CJK KR) uses fixed, equally sized language panes: Korean on top, English below, regardless of translation direction. Both panes show an atomic pair from a single sequence ID. While a new source is being translated the prior pair remains until a valid successor or its hard speech-age deadline; status identifies a pending sequence. Mixed or inferred source language is explicitly labeled when a dominant language is selected; unknown input never enters a language pane.
   No Chromium or window manager is needed. systemd starts a dedicated VT7
   X session; independent UI heartbeat watchdog exits on a stalled UI,
   causing systemd restart. If Xorg cannot establish DRM/logind access on the
   actual Pi, stop and diagnose the exact VT/driver issue; do not broadly grant
   root privileges or change all Xorg users.

**Reused LocalVocal behavior:** `src/translation/cloud-translation/sermon-context.h`
(RollingSpeechContext max three prior finalized lines, 1,200 UTF-8 bytes,
deduplication, no truncation mid-character) is ported into Python and confined
to same-language contiguous utterances. The existing
`docs/openai-responses-sermon-translation.md` stateless Responses design,
terminology restraint, explicit timeouts and no raw logging are retained.
The December audit's bounded queue/stale caption and request deadline rules
are reused; no OBS C++ or DLL dependencies are introduced. Existing OBS files
are unchanged.

## Performance and cost

The Pi is a client only. Network/ASR/translation throughput determines lag.
Audio capture segments are typically capped at 4.5 s, then two sequential
bounded requests (7 s each, total caption-age budget 15 s after estimated last voiced frame, not endpoint silence or queue insertion).
Target p95 translated-display latency ≤8 s after utterance end; actual latency,
drops and Korean accuracy are **not measured**. The pilot target is approximately 95–98% reconstruction of meeting speech/meaning from the chronological displayed captions, not a summary. Compare against a consented bilingual reference and score preserved meaning, missing utterances, names, numbers and negation. Dropped and expired segments count against end-to-end coverage. No raw meeting transcript is stored by default. Tune segment size against
natural speech and measured provider performance rather than assuming instant
translation. A smaller segment increases request rate and sentence splits.

As checked Dec 26, 2026, GPT-Transcribe is **$0.0045/min of audio** (27 cents
per uploaded hour). GPT-6 Luna Standard prices: $0.10/M input, $0.50/M output
tokens. Illustrative continuous speech at 900 four-second uploads/hour,
250 input tokens and 50 output tokens each → $0.045/hr translation plus
$0.27 STT ≈ **$0.315 per hour** (about $0.47 for 90 minutes, under assumptions).
Silence gating may lower billing; frequent shorter chunks, long context,
different model, retries and provider pricing may change actual cost. This is
an estimate, not billed evidence. For other rates count actual provider usage.
The local per-boot attempted-audio guard defaults to 180 minutes and records
only aggregate duration in RAM-backed `/run`; conservatively counts uncertain
uploads and survives service restarts, but resets on a full reboot, is not
an account spending cap, and does not cover token overages. Set independent
project rate/budget limits with the provider.

Legacy `whisper-1`, `gpt-4o-mini-transcribe`, and other 4o transcription
models plus `/v1/audio/translations` are deprecated and scheduled to shut down
Feb 26, 2027. The old audio translation endpoint is also English-only.
Realtime live transcription is a later latency optimization ($0.017/min);
direct realtime translation requires a specified target, not automatic
both directions on one session. Do not assume the two are interchangeable.

**Offline alternatives:** Pi 3B's 1 GB and 1.2 GHz CPU are a poor fit for
large-v3 class Whisper or a robust local multilingual translation model.
Parakeet TDT 0.6B v3 supports 25 European languages, not Korean, so is not a
candidate for this specific appliance. Whisper.cpp tiny or base multilingual
plus a separate translation backend may fit but real-time Korean accuracy,
latency and headroom are unqualified; no offline promise.

Official references:
* [Pi 3B specifications](https://www.raspberrypi.com/products/raspberry-pi-3-model-b/)
* [Getting started and audio hardware](https://www.raspberrypi.com/documentation/computers/getting-started.html)
* [File transcription](https://developers.openai.com/api/docs/guides/speech-to-text)
* [GPT-Transcribe pricing](https://developers.openai.com/api/docs/models/gpt-transcribe)
* [GPT-6 Luna pricing](https://developers.openai.com/api/docs/models/gpt-6-luna)
* [NVIDIA ASR model selection](https://docs.nvidia.com/nemo/speech/nightly/starthere/choosing_a_model.html)

## Reliability / privacy

The capture runs independently of network calls. Queue depth 2 drops old
pending segments rather than showing stale translated captions. The direct API path stays serial. IDs increase at capture finalization and terminal receipts retain only bounded metadata; out-of-order, expired, duplicate and old-generation results cannot overwrite current captions. The latest pending source never appears alongside a prior translation. Both displayed language panes are replaced or expired together. A two-item ready buffer protects a 1.5–6 s dwell at 17 characters/second when freshness allows, drops the oldest waiting caption on overflow, and expires captions against the estimated last voiced frame. Long captions use smaller wrapped text. The screen shows aggregate dropped, expired and failed counts. Frame end is estimated from monotonic read time and buffered PCM length; actual acoustic/display timing still needs physical measurement. TCP orders bytes within a connection; application sequencing does not depend on completion order across separate HTTPS requests. Hard
subprocess deadlines, no automatic resend of ambiguous uploads, bounded
response parser, generation invalidation on outages, and exponential
backoff (2–30 s) avoid reconnect floods and replay. Authentication/config
rejections stop further API submissions until a restart after operator
correction. Audio disconnect invalidates queued/in-flight captions, preserves the last valid translation only until its existing deadline, and periodically rediscovers
the USB device. Uncertain language and API loss show explicit status;
there is no fake/offline transcription. Raw audio lives in memory/anonymous
RAM file descriptors only, not temp WAV files; no transcripts written or
logged by default. OS swap/core dumps can defeat RAM-only data intentions;
core dumps are disabled by the unit; disable persistent swap on this dedicated
device or use RAM-only zram after verifying adequate headroom. The provider
receives audio and text in cloud mode. `store:false` is not a guarantee of
zero provider retention. Review OpenAI data controls and obtain consent.
If privacy or connectivity is unacceptable, keep demo mode or disable service.

## Bench acceptance and operations

Run the tests on workstation or Pi before enabling cloud mode:

```sh
cd appliance/pi-kiosk
PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s tests -v
sh -n install.sh && sh -n launch.sh
```

The path-scoped `.github/workflows/pi-kiosk-ci.yml` runs test code on native
Ubuntu 24.04 x86_64 and ARM64, installs apt dependencies, validates the unit
without activating it, and renders both demo directions in Xvfb. It uses
synthetic fixtures only, with no OpenAI credentials or requests. This tests
Linux ARM64 portability, not Pi OS armhf, HDMI/DRM, USB/audio performance,
or physical cold boot. Physical Pi tests remain required. GitHub Actions
minutes may be billed on private repositories. The initial candidate's [x64 and ARM64 CI passed](https://github.com/cuetotech/obs-localvocal/actions/runs/52040120375); physical Pi verification remains pending.
Existing OBS workflows were not changed (a PR to main may trigger them).

Required physical bench checks (not yet run):

1. Inspect SD image, package versions and config. Boot twice into **offline
   demo**; both directions display all Korean glyphs/readable at viewing
   distance, no GUI/login/keyboard. Measure boot-to-display, RAM peak
   (`free -m`, `systemd-cgtop`) and verify no sustained swap/pressure.
2. Plug USB mic; `arecord -l` must list a capture device. Default auto mode
   chooses only an ALSA device whose sysfs path is USB. If multiple devices,
   set e.g. `"device":"plughw:CARD=Device,DEV=0"` using the actual ALSA ID
   rather than relying on numeric card ordering. Test capture locally with
   `arecord -D plughw:CARD=Device,DEV=0 -f S16_LE -r 16000 -c 1 -d 2 -t raw /dev/null`
   (only on the dedicated Pi with the kiosk stopped, no file saved).
3. With user-authorized test key and audio (not a live church service), prove
   both directions, rapid language switching, code-switches, silence, music
   and background noise, proper names and numeric fidelity. Korean-speaking
   reviewer inspects a private bilingual test script; sample at least 20
   segments/direction and record source-recognition/final-pair p50/p95, missed
   segments, false activation and approximate actual bill. No raw audio or
   transcript evidence goes in Git by default.
4. Pull USB and restore; unplug network and restore; force app restart; ensure
   no old queued audio sent or stale caption displayed, error visible, fresh
   subsequent caption recovered, no duplicate API requests. Test invalid key
   separately and ensure no new calls after rejection. Verify audio-limit guard.
5. Conduct a 60–90 min authorized off-air soak, then one more cold boot with
   HDMI, USB mic and network; physically read the screen. Stop if latency
   or translation quality is unsuitable, sustained memory pressure, any
   stale/replayed segment, or if the system fails to cold-boot.

Diagnostics (safe status only):

```sh
systemctl status localvocal-kiosk.service --no-pager
journalctl -u localvocal-kiosk.service -n 50 --no-pager
arecord -l
free -m
```

Do not paste credentials, raw API traffic, raw speech or transcripts into
an issue. Correct device/config with `sudoedit /etc/localvocal-kiosk/config.json`.
To stop spending, stop the service (hiding a display is not a billing control):
`sudo systemctl stop localvocal-kiosk.service`. To safely power off, use
`sudo poweroff`; sudden loss risks SD corruption. Roll back by
`sudo systemctl disable --now localvocal-kiosk.service` and restore the
retained original SD or previous approved appliance files/config. Revoke the
dedicated API key if no longer used. Existing OBS installations and
configurations are not touched by this appliance.

## Future Work — auxiliary meeting aid

**Scope (owner clarified December 26, 2026):** this appliance supplements the existing
LocalVocal church/OBS workflow for meetings. It is not a replacement; prioritize
understandable Korean ↔ English captions, low latency, low cost, and headless
operation. Full production OBS fidelity or presentation parity is not required.
The existing LocalVocal system remains untouched.

### First meeting pilot (December 27)

- Use the CI-qualified direct OpenAI path from the existing `pi-kiosk` branch.
  Complete the local offline demo/cold-boot, USB capture, and short consented
  bidirectional cloud checks before the meeting. Provision one restricted
  project key locally for the pilot; the gateway is **not** a prerequisite.
- Capture only aggregate timing, error/drop and resource figures; no raw meeting
  audio or transcripts in Git or logs. Treat captions as an aid, not authoritative
  minutes; explain cloud audio processing to participants and obtain consent.
- Record speech-end-to-readable-final p50/p95, source-recognition delay, queue drops,
  names/numbers/negation comprehension, and actual cost. Keep the existing
  LocalVocal workflow as an optional latency reference, not a replacement gate.

### Remote operation after the pilot

- **GitHub CI/CD:** retain path-scoped x64/native ARM64 tests, and add a manually
  approved deployment workflow for an immutable, tested branch commit. Package
  a signed, versioned release manifest and artifact; require checksum/signature
  verification on the Pi. No CI job or GitHub runner while captioning. Set short
  retention and explicit spending controls; no unapproved billable hosting.
- **Headless updating:** provision once; thereafter the Pi pulls approved releases
  using a narrowly scoped device identity over HTTPS, without SSH, keyboard,
  mouse, public inbound listener, or general shell. Install atomically alongside
  the previous version and check application readiness; roll back automatically
  if installation/health checks fail. Do not interrupt a meeting. Prove power-loss
  recovery, failed update rollback and device-credential revocation on hardware.
- **Provider independence and rotation:** evaluate a thin Cloudflare Worker
  (free-tier target) offering a versioned stable caption API, with provider
  credentials in protected GitHub environment secrets deployed into the gateway's
  secret store, not bundled into the Pi. Restrict requests to captioning, enforce
  audio/usage bounds and per-device limits, retain no speech/text logs. Update or
  rotate the provider/model server-side without SSH or Pi software replacement;
  ensure the Pi's own restricted device credential is revocable and rotatable.
  Compare it to direct API calls on identical inputs; adopt only if measured
  overhead and reliability are acceptable. Do not add a third inference call or
  arbitrary proxy. Fail closed on auth or budget exhaustion.
- **Sequencing/readability (implemented, offline tested; physical qualification pending):** speech-end age bounds, ordered capture IDs, bounded metadata and ready buffers, preserved translation, readable dwell, and explicit loss counters. Measure actual speech-end, segmentation, STT, translation and display times in the physical pilot. If the pilot shows bottlenecks, reuse HTTPS connections,
  then overlap bounded STT/translation workers while preserving order. Use a short,
  faithful translation prompt; no reasoning pass. Defer streaming, trained VAD,
  sophisticated OBS caption layout and model experiments unless measurements
  demonstrate a need.

**Acceptance for unattended operation:** two physical cold boots into the kiosk,
USB/HDMI/Wi-Fi recovery, useful intelligible translation in both directions,
acceptable measured meeting latency and drop rate, successful branch promotion
and automatic rollback, and provider secret rotation without accessing the Pi.
Status: sequencing/pacing logic implemented and mock-tested; physical pilot and hardware latency unverified. No gateway, remote updater or CD deployed.
