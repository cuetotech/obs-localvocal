# Managed ASR runtimes — integrated candidate

Windows x64, Whisper default. No production promotion. This reconciles the managed NeMo installer/supervisor with the native transcribe.cpp worker from the independent ASR branch. Do not mix their model files: the model conversions and checksums differ.

## transcribe.cpp

[Native worker documentation](experimental-transcribe-cpp-asr.md). Exact upstream source 60f6f8598257a6918ca54c8c703817e2b7ea85cf, CPU and Vulkan helper executables compiled separately and bundled with dependency notices and build manifest. Uses private framed stdin/stdout, no listening port, no token, no Python service. Installed-only GGUF selector, Manage Models downloads the publisher-pinned Nemotron 3.5 Q8 model. Explicit device and ordinal. Verify model SHA-256 before loading; worker validates backend, language and revision, discards stale results, restarts after failures and exits on parent death. CUDA worker not built; earlier prebuilt HTTP approach is superseded and unavailable in this candidate. SenseVoice/Qwen withheld pending independent immutable GGUF provenance. Historical setup and HTTP fixtures remain only for reference.

## NeMo-Speech.cpp

Select NeMo and Manage NeMo engine to install, verify or remove the device-specific upstream v0.3.1 package and pinned Nemotron model. Runtime archive digest/size pinned, model revision and SHA-256 pinned, HTTPS redirect allowlist, traversal-safe staged extraction, per-profile file receipts, shared/exclusive package leases. CPU, Vulkan, CUDA. Embedded Python (bundled and checksum-pinned) is for this installer/supervisor only, not transcribe.cpp. Start automatically on the ASR thread, private loopback listener verified by child PID and expected model readiness, no silent fallback. Windows kill-on-close job and stdin stop contain service; existing NeMo external-service mode remains. No automatic downloads, global PATH changes, admin install, compiler or manual PowerShell for ASR operators. Failed/modified packages fail closed. Package file receipts are local checksums, not signatures.

## Narration

Separate CTS-owned application, never started or embedded by LocalVocal; see packaged companion/narration.md and CTS status for exact paired source/CI/artifacts. Preserve opt-in schema-1 finalized cloud audit and F7/F8 semantics. The old narrator's exact build guard must be updated and independently qualified for this candidate. No auto-enabling audit or playback.

## Acceptance

Full exact-source Windows CI, native CPU ABI probe, actual installed ZIP/installer contents, model acquisition, recognition, readiness/retry/disable/backend switching/parent crash, physical F7/F8, provider audit, off-air Korean/English comparison, RTX 4070 shared workload with concurrent NVENC and optional TTS. No model inference, actual OBS runtime or physical headphone qualification inferred from build tests. Keep the prior green combined plugin as rollback.
