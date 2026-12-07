# Local translation audit (opt-in)

Enable **Save local translation audit** in the Korean sermon/readable captions
group on the filter that performs cloud translation. Works across all providers
using the cloud-caption pipeline, including OpenAI Responses, Gemini via compatible
Chat Completions, and Google Cloud Translation. Independent of OpenAI store=true.
Off by default. Enable only with authorization to retain spoken content.

Files: OBS plugin configuration directory, obs-localvocal/translation-audit/
(typically %APPDATA%\obs-studio\plugin_config\obs-localvocal\translation-audit on
Windows; portable OBS uses its portable configuration). The actual directory
is reported in the OBS log. One JSONL file per plugin process/session, shared
across enabled filters with distinct filter_instance identifiers. First enabled
filter sets retention (default 30 days, 1–90 days); restart OBS to change it.
Retention removes only old matching logger files at the next enabled session start.
Windows inherits the profile directory ACL; files are not encrypted. Do not
upload to public repositories. Disable capture for future submissions by clearing
the checkbox; queued work may record cancellation during the settings change.

Each record has schema version, event, Unix UTC milliseconds, monotonic milliseconds,
filter_instance, sequence and generation (join key is file + filter_instance +
sequence; generation identifies reset boundaries). Submission contains raw Whisper
text, filtered provider input, provider, model/profile when known, languages,
destination, ASR wall time, sample-derived audio duration, and presenter settings.
Completion contains original output text, queue/translation elapsed time, cache flag,
and per-request usage when available (OpenAI counter deltas, compatible usage fields).
No raw request/response bodies, API keys, headers, cache keys, rolling context,
sermon card or provider error bodies are intentionally serialized. Spoken text may
itself contain sensitive information. Text is bounded and truncation is marked.

Presentation records include grouped member sequence IDs, page index/count,
caption text, planned dwell and elapsed presenter wait. page_source_updated means
the OBS source update returned, not that an audience member saw the caption.
page_publication_unconfirmed means no acknowledgement was recorded. Expiry, reset,
queue rejection and translation failure are separate events. Final cloud submissions
only: no capture of speech while cloud submission is paused, fully suppressed text,
local CTranslate2 translation, or unsubmitted ASR segments. Usage and error detail
are provider dependent. Dwell timing measures the presenter wait, not video pixels.

Dedicated writer thread serializes and flushes events. Queue is bounded to 512
events; dropped records are counted and explicit audit_gap events flag loss.
File size is capped at 64 MiB; capture stops at the cap rather than blocking the
translation pipeline. A session_end record marks a clean writer close and reports
loss; a missing footer or loss warning means the data may be incomplete.
Restarting OBS starts a new file. Audit errors do not intentionally stop translation.

For a service review, upload the JSONL file and the usual OBS log privately.
Compare provider/model, caption completion timing, presentation outcomes and
group membership directly. CI includes parser/writer fixture tests; physical OBS
validation is required before treating capture as operational.

### F7/F8 context policy (candidate)

F7 invalidates pending/in-flight cloud work and presentation generation. The
existing rolling source context (at most three prior finalized segments are
sent) can survive a pause shorter than 120 seconds for the same active filter,
provider and discourse. This is a proposed conservative default for Scripture
reading; no new operator control or deliberate waiting. Repeated F7 does not
extend the window. Direction/source enable changes, settings, recording/session
resets and discontinuities invalidate history; extended pauses expire it.
F8 opens the gate after cancelling stale work; captured audio is tagged with a
pause epoch so paused and pre-pause audio cannot be submitted after resume.
Queued PCM is discarded at pause boundaries, but the Whisper model and
microphone remain unchanged. Recognition can continue during the pause.
The 120-second policy requires operator acceptance; it is not a proven fix for
an individual semantic error.

### Runtime diagnostics and provenance

The startup log reports the compiled source revision; the audit session header
includes build_revision. A dirty local tree is explicitly marked; a CI build
requires an exact clean checkout. Filter configuration diagnostics identify
readable mode, grouping enablement and the effective layout/dwell/age values.
Grouping diagnostics report the filter instance and accumulated merges.
Audit submission includes the bounded filter display name and independent
sample-derived and source-span durations. translation_started records worker
start; presentation_id identifies the page by filter/generation/first sequence/
page index. Members identify every grouped translation. page_dwell_cancelled
is distinct from a normal dwell end. Runtime audio_backlog_drop and
audio_timestamp_discontinuity events record event deltas, not transcript text;
translation_paused/resumed and pause_context_expired record context counts.
Runtime events have sequence zero and their generation is the ASR/caption reset
counter, not the cloud pipeline generation. Existing 512-event queue, 64 MiB
cap and opt-in retention remain unchanged. Source-update acknowledgement is
not evidence of visible pixels or a congregation-level dwell measurement.
