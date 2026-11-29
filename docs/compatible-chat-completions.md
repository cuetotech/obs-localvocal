# OpenAI-Compatible (Chat Completions)

Experimental optional provider. Existing OpenAI Responses, Google Cloud Translation,
credentials, defaults, and audit-storage controls remain unchanged. No automatic fallback.

Select **OpenAI-Compatible (Chat Completions)**, then **Google Gemini Developer API**,
a model, and enter a Gemini Developer API key from Google AI Studio. The first model,
gemini-3.1-flash-lite, is the economy trial; gemini-3.5-flash-lite is the newer comparison.
Both default to minimal thinking. The first explicitly sends reasoning_effort=minimal;
the second uses the provider default. A configurable 768-token cap rejects incomplete
outputs instead of displaying truncated responses. Validate actual endpoint behavior
with the operator's key off-air. No credentials or sermon data are included here.

The OBS plugin config folder receives compatible-models.json (version 1; independent
of openai-models.json). Edit its profiles array to add trusted compatible providers.
Each profile has id, label, full endpoint ending in /chat/completions, and a models
array (id, label, optional reasoning_effort, optional token_field and token_limit).
Omit optional settings if the endpoint doesn't support them. Reopen Filters and Apply
after edits. The first model is the initial choice only when no model is saved;
invalid saved IDs fail closed. Endpoint changes require entering the key again.
HTTPS endpoints use verified TLS and no redirects. HTTP is supported only for keyless
localhost or 127.0.0.1. Keep profiles and saved OBS settings private: masked keys
are not encryption. Do not place secrets in the catalog. Cloud provider data policies
apply; use paid Gemini for church content if authorized (free tier may improve
Google products). Do not assume Responses-style server storage or budget enforcement.

The compatible provider defaults to three previous finalized source segments, with
its own sermon context card. It uses the same F7/F8 gates, bounded queue and adaptive
caption presenter, but sends Chat Completions messages instead of Responses input.
Only final assistant content with finish_reason=stop can reach the presenter.
Per-request token counts are logged when supplied; no OpenAI cost tracker is used.
Provider-independent opt-in local JSONL audit logging is available; see [translation audit](translation-audit.md).

Reference: https://ai.google.dev/gemini-api/docs/openai
Pricing: https://ai.google.dev/gemini-api/docs/pricing
Thinking: https://aistudio.google.com/docs/thinking

Off-air acceptance: verify model/API key selections, both language directions, F7/F8,
long/short captions, provider switching without credential sharing, invalid keys,
timeouts, and provider rates/semantic fidelity before production use.
