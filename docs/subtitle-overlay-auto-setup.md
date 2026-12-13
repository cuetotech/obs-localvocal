# Subtitle sources are operator-managed

As of the December 13, 2026 hotfix, automatic church subtitle provisioning is removed.
LocalVocal never creates an `English Subtitles` text source, a `Subtitles Overlay` scene,
or attaches either to another scene when creating a filter or loading a scene collection.
Existing sources, scenes, transforms, styles and visibility remain untouched by provisioning.

Create or reuse the required OBS Text (GDI+) or supported text source manually. In
each filter explicitly select Cloud Translation > Output. An unassigned output
stays None; it does not default to English Subtitles or the General transcript
destination. Existing saved explicit destinations remain unchanged. If a
destination is absent, create it manually or select another existing source.
The General transcript output remains independent and defaults to None.

The native F7/F8 behavior for existing configured captions and the shared
overlay is unchanged. Verify both directions and both church scenes off-air.

## Validation
- New collection: add a LocalVocal filter, toggle cloud translation, restart OBS
  and switch collections; no automatic text source or overlay is created.
- Existing collection: source names, style, geometry, scene membership and
  saved output selections are preserved; captions update on real speech.
- An unset cloud output remains unset and never inherits General's output.
- Confirm F7/F8 hides/shows configured caption items without muting audio.

Standalone routing tests cover unset and explicitly selected destinations; the
actual scene lifecycle and rendering require an OBS host smoke test.
