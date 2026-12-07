# Paired, off-air benchmark protocol

Keep all real audio, transcripts, credentials, reference annotations and raw
results outside Git or under ignored private/ and results/ directories.
This harness does not call any cloud API. Use permissioned recordings only.
Record exact OBS/plugin/runtime/model hashes, driver, CPU/GPU, provider,
caption settings, source routing, language, right context and chunk per run.

## Corpus
Create a private manifest JSON, schema 1, with a clips array. Each clip
requires id, wav (relative path), sha256 (lowercase, entire WAV file),
duration_ms (rounded samples/16 kHz), language (ko/en/mixed), category
(sermon/prayer/scripture/music/silence/mixed), reference (human-verified
verbatim transcript), optional terms (reference theological names/terms,
one exact normalized hit per term/clip), reference_utterances (human count).
For single-utterance clips add speech_start_ms and speech_end_ms, measured
from audio start. For mixed clips set condition_language=ko or en; score
separately, no language-detection claim. Include leading/trailing silence
sufficient for EOU, long continuous Korean sermons, English prayers,
Scripture, code switching, worship with/without intelligible speech, and
true silence. Negative controls music/silence mean no intended intelligible
speech; label worship with intelligible lyrics separately as speech.

Use exactly the same 16 kHz mono PCM16 WAV file and hash in each arm.
Keep the original source recordings for OBS replay (or use same converted
WAV in both OBS arms). Do not derive reference text from either ASR output.
Prepare representative clips, with a held-out test set and long-duration
recording. No corpus or ground truth is shipped.

## Standalone NeMo streaming diagnostic
Run the pinned runtime launcher with endpointing enabled, R=1 initially.
Python 3.11+ virtual environment and pinned websockets dependency.
```powershell
py -m venv .venv
.\.venv\Scripts\python -m pip install -r benchmarks/nemo/requirements.txt
.\.venv\Scripts\python benchmarks/nemo/stream.py private/manifest.json --chunk-ms 160 --endpoint-ms 800 --out results/nemo-160.jsonl
```
Output path must not exist. Replay is paced by captured sample count; it
records partial/final receipt times and marks events received after explicit
end-of-file commit (not live EOU). No inferred display latency.
Standalone results are recognition-service diagnostics, not plugin latency
or equivalent Whisper pipeline results. Compare service chunk 80/160/320/560
at R=1, then vary R=0/1/3/6 at fixed chosen transport. Repeat at least three
runs in randomized order, cold and warm separated. Preserve raw data locally.

## Paired OBS test (primary decision)
Use a separate portable OBS copy and one test filter on the same replayed
media source at normal speed. Preserve routing/regex and use the same
permissioned source audio per arm; disable other ASR filters for recognition
isolation, then repeat realistic concurrent full workload. Whisper Large v3
Turbo Q5 CUDA vs Nemotron 3.5 Q8 CUDA. Configure source language identically.
Keep GPT-6.1 Terra, identical sermon card, three preceding finalized source
segments, readable captions, 46 chars/line, 2 lines, 17 chars/s, min 1500 ms,
max 6000 ms, max waiting age 10000 ms, adaptive grouping unchanged. Separate
recognition-only capture and full translation/display pass; never substitute
a faster translation provider in one arm. Do not alter deployed settings.

Save unfiltered source recognition separately if available; otherwise use
identical source regex and label the metric as post-filter CER/WER.
Record source transcript and actual display in both arms using local output
file and synchronized screen/audio recording. Align speech onset/end and
first partial/final receipt to the common media clock; capture caption first
visible time, not just translation response time. For single-utterance clips
measure onset-to-first-partial, speech-end-to-final, speech-end-to-visible
caption. Do not infer these from SRT timestamps or audio_processed; if event
cannot be aligned, leave null. For long recordings annotate boundaries and
match finals manually; keep boundary errors, splits/merges and manual
theological fidelity review with private results. Report unmeasured metrics
as null. A standalone service score must not be compared to an OBS-arm score
as if end-to-end. 
Capture run JSONL with exactly one record per manifest clip and same audio
hash/duration. Each record: id, audio_sha256, duration_ms, status ("ok"),
finals array of objects with text, optional timestamps, optional latency
object {first_partial_ms, final_ms, caption_ms} with externally aligned
milliseconds. Retain raw captures privately; transcribe/convert OBS capture
to this schema without changing text. Failed runs must be retained and
reported separately, not silently omitted. Scorer refuses mismatched
or failed paired runs.

```powershell
py benchmarks/nemo/score.py private/manifest.json results/whisper.jsonl results/nemo.jsonl --out results/paired.json
py -m unittest discover -s benchmarks/nemo -p "test_*.py"
```
Report corpus-weighted Korean CER (NFC, casefold, omit whitespace and
punctuation) and English WER, mixed diagnostic CER, per-category breakdown,
exact annotated term recall, missed speech clips, false positive control
clips/finals per minute, segmentation counts and measured latency p50/p95.
CER/WER may exceed 100% with insertions. Scorer does not score theology,
language detection or timestamp alignment automatically. Require blinded
bilingual review of referents, negation, scriptural terms and omissions.

## Stability and performance
Capture both arms with `tools/nemo/telemetry.ps1 -Out <private.csv>`
in separate terminal. Use matching GPU index; aggregate GPU utilization,
total VRAM MiB (deduplicate timestamp/GPU rows), CPU delta seconds / elapsed
seconds for OBS and NeMo processes and working-set distributions. GPU total
includes OBS rendering; compare same workload. For per-process GPU usage
use appropriate Windows Task Manager/ETW or nvidia-smi process support.
Collect OBS overload/drop/expiration counts and screen publish events from
logs and the parallel agent's validated audit build when available.
Record CPU/GPU baselines and cold-start separately, 1-hour continuous and
full-service duration tests, F7/F8/direction and disconnect fault tests.
Attach raw counts, failures, sample sizes, p50/p95, maximum and qualitative
review; no numerical results without evidence. Recommend promotion only
after agreed accuracy, latency and reliability gates.
