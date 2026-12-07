# Experimental ASR — ADR and operator acceptance
Date: 2026-12-06. Status: experimental; no production promotion. Base:
`1a50f3a78489db74fd29f6499a54679a46dc6600`. Branch:
`exp/nemo-speech-asr-20261206`.

## ADR: isolate recognition runtime
Choose persistent loopback HTTP/WebSocket service first. NVIDIA's native C ABI
and CMake SDK offer potentially lower transport overhead and finer control,
but use ggml patches and separate backend/CUDA DLLs. Loading two ggml builds
with overlapping exports into OBS risks symbol resolution, dependency and
allocator ownership conflicts; no native coexistence test has been run.
Service isolation prevents these DLLs from being loaded into OBS, permits a
warm model across sessions, and avoids per-segment process creation.
Qt Network is already supported by the fork's Qt test dependency. The
experimental plugin implements a bounded RFC6455 client (no extensions,
redirects, external hosts or credentials). Network, decoding and resampling
stay outside the real-time audio callback. Revisit SDK only if measured
transport overhead/reliability warrants it, after proving module isolation
and compatible licenses. This is an architectural risk decision, not a
measured latency advantage.

## Immutable inputs
- Runtime: https://github.com/NVIDIA/NeMo-Speech.cpp/tree/abb0523d8c9cd47737ebf0f6cbe389e5537ff0f8
- Model: https://huggingface.co/nvidia/nemotron-3.5-asr-streaming-0.6b/tree/1c8deaecc64b91f034d73e08dd8b64625eb3395d
- Filename: nemotron-3.5-asr-streaming-0.6b.q8_0.gguf; 741548352 bytes;
  SHA-256 a5c435f294eea8f88ce68dd27b8c3bfea7f777cb2fbba04fcd30eaa555f429ae
  (pinned runtime models/index.json).
- Apache-2.0 runtime; OpenMDW 1.1 model. LocalVocal remains GPL. Review
  upstream license and all third-party/CUDA redistribution notices before
  distributing runtime bundles. Neither runtime nor GGUF is redistributed in
  the OBS artifact; explicit local build/download. Full license audit of
  redistributable runtime dependencies is outstanding.
- Nemotron 3.5 bilingual cache-aware FastConformer-RNNT, not English-only
  Nemotron nor European Parakeet TDT. Both ko-KR and en-US supported.
  Punctuation is model-native. Pinned service exposes partial deltas,
  final transcripts, audio_processed seconds, optional word emission times,
  language conditioning, endpointing_ms and session clear/commit.
  It does not report recognized language per event; condition explicitly
  Korean/English; auto and other languages fail visibly. Mixed speech
  recognition quality remains to test. No automatic language switching claim.
- Internal right-context R = 0,1,3,6,13 gives nominal encoder steps
  80,160,320,560,1120 ms (80 ms encoder frames; pinned upstream
  tests/cpp/asr/test_cache_stream_geometry.cpp). Distinct from PCM transport
  chunk sizes 80,160,320,560 ms. Vary transport first holding R=1 constant;
  then vary R at best transport size. Record actual startup geometry.
- Endpointing is OFF upstream by default; service launcher explicitly enables
  token-silence EOU with 800 ms initial threshold. Optional upstream Silero
  GGUF VAD masking/EOU is a separate experiment, not bundled or enabled.
  Whisper VAD and thresholds do not control NeMo. Word timestamps are
  decoder emission positions, not forced alignment or verified speech boundaries.

## Build and install (off-air)
Use a separate portable OBS copy, not production. Preserve existing plugin,
scene collection and config backups. Windows x64, RTX 4070 (Ada, SM89),
compatible NVIDIA driver and CUDA Toolkit >=12.8, VS 2022 C++ Build Tools,
CMake >=3.26, Ninja, Git, upstream prerequisites. See pinned upstream
docs/development/windows-build.md. Runtime build and actual CUDA execution
must still be validated; do not copy its DLLs into OBS or shared PATH.
The experimental plugin CI enables ENABLE_NEMO_ASR=ON only on this branch.
Default CMake build with ENABLE_NEMO_ASR=OFF is Whisper-only.

From this checkout, with a dedicated local runtime directory:
```powershell
.\tools\nemo\setup.ps1 -Action Build -Root C:\Somang\nemo-exp
.\tools\nemo\setup.ps1 -Action Download -Root C:\Somang\nemo-exp
.\tools\nemo\setup.ps1 -Action Serve -Root C:\Somang\nemo-exp
```
Build and download are explicit; Serve checks source revision and weight hash
and starts the verified local file. No OBS startup downloads. Check the
upstream startup log for CUDA backend, R, model name and endpointing; verify
`Invoke-RestMethod http://127.0.0.1:8080/ready` and
`Invoke-RestMethod http://127.0.0.1:8080/v1/models`.
Do not use remote bind, proxy, port forwarding, public listener or API key
with this experiment. Loopback is not authentication against other local
processes. A custom model alias is an operational check, not cryptographic
runtime attestation. Record the runtime executable hash and CUDA versions.

Download the exact successful Windows NVIDIA artifact from GitHub Actions,
verify its SHA256SUMS and BUILDINFO, and apply the portable ZIP only to the
test copy of OBS. If CI is not green, do not install. Select Filters >
Speech recognition backend > NeMo-Speech.cpp (experimental local service).
Use General > Language Korean or English as the existing Stream Deck
direction settings do. Disable Whisper-native translation. Keep provider
independently selected (Terra baseline); configure local port 8080, initial
160 ms PCM chunk, 800 ms endpoint silence, automatic punctuation.
Existing regex replacement, finalized callback and cloud presenter are
reused. F7/F8 only changes the cloud gate; the socket session is invalidated
on pause transitions to reject delayed speech and the model stays warm in
the service. No microphone mute. Partial deltas never reach cloud calls.
There may be short audio loss during settings changes/reconnects; report it
rather than replay stale audio. New NeMo diagnostics avoid credentials and
raw speech; inherited LocalVocal transcript/regex/debug logging may still
contain private text. Keep raw logs local. On failure mic passes through and a warning
is logged; no silent Whisper fallback. Confirm source output and cloud
context after switching; baseline context policy is unchanged.

## Compatible endpoint verification
At base, docs/compatible-chat-completions.md,
src/translation/cloud-translation/chat-compatible.cpp and
chat-compatible-config.h implement configurable text Chat Completions
profiles (compatible-models.json, Gemini defaults, independent credentials,
typed final response validation and bounded HTTP). NeMo uses the separate
binary PCM16 realtime transcription endpoint, not Chat Completions,
OpenAI Responses or OpenAI's complete Realtime protocol. The upstream
/v1/audio/transcriptions endpoint is a complete-audio HTTP subset, not
necessary for a persistent streaming experiment. No generic transcription
adapter added; no change to Responses or existing text providers.
Provider verification is source-level; real Gemini/Terra endpoint execution
requires authorized credentials and is outside the recognition benchmark.

## Acceptance gates
1. Existing Windows regression and Responses/compatible/download fixtures;
   new C++ contract and Qt loopback fixtures. CI compilation is not GPU testing.
2. Both language directions and Stream Deck, F7/F8 (including rapid toggle),
   mute/unmute, source enable/disable, filter destruction, scene switch,
   wrong model, absent service, disconnect, recovery, recording resets.
   Check no stale/duplicate final, mic or output routing change, unbounded
   memory, new startup downloads or unexpected partial cloud requests.
3. Same permissioned source audio, settings and Terra for both ASR engines.
   See benchmarks/nemo/README.md. No production captions configuration changes.
4. One-hour minimum continuous run plus a full-service duration rehearsal.
   Measure GPU/VRAM, CPU, queue drops, final latency, caption latency and
   failures; compare baseline with same workload and separate provider trials.
5. Decide using measured accuracy, tail latency and reliability. A lower
   first-partial time is not sufficient for promotion.

Rollback: select Whisper.cpp and restore saved Large v3 Turbo Q5/CUDA and
language settings; stop NeMo process with Ctrl+C; if required close test OBS
and restore original portable folder. Do not install over the production
OBS copy. Runtime directory can be removed separately after stopping service.
No model/data deletion needed to switch backend.

## Results
No authorized audio/reference corpus, physical RTX 4070 or display capture is
available in the development environment. Accuracy/CER/WER, hallucination,
performance, actual GPU inference, end-to-end latency and stability remain
unmeasured. CI and fixture results must be attached by exact commit/run.
No superiority or promotion recommendation until paired off-air tests.
