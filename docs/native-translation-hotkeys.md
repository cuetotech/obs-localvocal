# Native F7/F8 translation and warm ASR pause (portable OBS)

**Candidate: Windows CI and isolated church-hardware validation required.** Uses the existing F7/F8 hotkey IDs and cloud pause epoch. No extra operator control or setting migration.

## Operator behavior

- F7 closes the cloud-translation and ASR admission gates for cloud-enabled LocalVocal filters. The OBS audio callback returns the original audio unchanged instead of copying it into ASR queues. Pending PCM and packet metadata are discarded; worker-owned resampled PCM, speech segmentation, resampler and plugin Whisper prompt history reset on the worker. Existing VAD reset-on-new-segment behavior starts the resumed segment cleanly.
- Already admitted VAD/inference may finish naturally; its stale batch cannot reach cloud submission or be reused after F8. This candidate deliberately does **not** forcibly abort a running CUDA/GGML decode, block the hotkey on the inference mutex, unload Whisper, or stop the worker. If F8 is pressed before an old decode finishes, fresh post-F8 PCM waits behind that decode, subject to the existing bounded queue/overflow policy. No paused-period PCM is queued. A pathological in-flight decode can still delay the first fresh caption.
- F8 reopens admission only after existing cloud cancellation/context reconciliation. First accepted audio in the new epoch starts a new timing/PCM segment; first successful decode in that epoch requests no implicit Whisper decoder history, without changing the stored no_context setting. Existing OpenAI/compatible rolling discourse retention of up to 120 seconds for eligible filters remains independent of PCM and decoder history.
- F7 still cancels pending cloud work, clears configured cloud text and hides selected caption sources; F8 shows them. Previously submitted cloud calls can still be billed. Local-only filters remain active. Any raw/local outputs configured on a cloud-enabled filter share that filter's suspended ASR; use a separate local-only filter if continuous archival transcription is needed.
- No change to microphone mute, audio tracks, mixer, encoder, models, provider credentials, subtitle routing or saved hotkey IDs. Runtime state starts running at OBS restart. Repeated same-state F7/F8 is idempotent.

## Validation (isolated portable clone only)

1. Confirm exact candidate build revision, independent config/model paths, active KO->EN/EN->KO routes, and existing F7/F8 bindings. Keep the accepted hotfix and older fallback untouched.
2. Record continuous microphone speech/music through OBS across F7/F8; verify recorded/stream audio has no change in samples/levels or interruption attributable to the gate. F7 should hide cloud captions immediately and F8 should restore visibility.
3. Pause during active inference, silence, long music, and Scripture. After any already-admitted inference settles, no new ASR stage or cloud submissions should appear while paused; no new backlog drops attributable to paused input. Check the log's ASR admission closed/open and superseded batch discard lines. GPU compute should fall, model allocations should remain resident. An already-started decode may still consume GPU.
4. Use distinctive pre-pause, paused and post-resume spoken markers; verify no paused/pre-pause audio translates after F8, first fresh audio appears within normal segmentation/provider/presentation latency after the old decode settles, and no model load occurs during either transition. Repeat rapid F7/F8, repeated F7, >120s pause, both directions and all supported VAD modes. Check local-only filter independently.
5. Test pause during filter enable/disable, scene collection changes, settings/model changes, and normal shutdown. Preserve existing context retention and F7 cancellation semantics. Verify caption source routing, rendering, and no crashes. CI tests cover policy and compilation; only actual OBS/CUDA recording can establish runtime behavior.

No new forced GPU cancellation path in this candidate. Consider cooperative abort in a separate experiment only after the exact backend's cancellation/reuse behavior is qualified.

## Seamless full-page replacement and fresh VAD follow-up

Readable pages retain their full calculated dwell and two-line layout. If an
unexpired next page for the same destination/language identity and generation
is already ready, replace the entire page directly; do not write empty text
between pages. If there is no eligible successor, clear normally at dwell end.
Never wait extra for the provider, change reading speed, append rolling words,
or preserve a stale page on reset, expiry, failed replacement or destination
change. No changes to cloud requests, prompts, rolling context or translation
models. Source-update callbacks do not guarantee physical frame timing.

F7/F8 continuity reset explicitly clears the Silero recurrent and segmentation
state on the ASR worker along with retained PCM/resampler state, without
destroying the Silero session or Whisper model. A callback that entered in a
superseded epoch is rejected; only callbacks admitted in the new running epoch
can enqueue. No additional warm-up or new pre-roll: normal 32 ms VAD windows,
minimum eight-window (256 ms) batch and existing onset padding/thresholds are
unchanged. The worker waits on the audio-buffer mutex to avoid a missed first
packet wakeup. An already-admitted inference may still finish before fresh
work can start. This gates OBS callback admission, not samples buffered in
hardware/OBS upstream of the callback.

At F8 the log records gate-open epoch and monotonic time. The ASR worker emits
one milestone per epoch and stage: first resampled PCM, first Active VAD
speech detection (not physical acoustic onset), first final segment handed
to inference, first final inference return (may be empty/silence). Each has
filter, epoch, generation, first admitted callback receipt and steady time.
Join subsequent submitted/completed/page-source-updated audit events by
filter, generation and actual sequence; don't infer that the first final
inference necessarily produces a translation. Compare to Dec 13 service and
check initial words using authorized audio/recording; no automatic VAD tuning.

Regression covers same-destination replacement, full dwell, idle clear,
different destinations, reset, expired successors, failed replacement and
per-epoch milestone idempotence. Actual OBS projector frame continuity,
audio integrity, first-caption latency and CUDA residency require off-air
validation before promotion.
