# MusicBrainz and ICY regression fixtures

## Norman Brown — L.A. Chill

Captured on 2026-11-26 by the production ResolverService/JsonRequestQueue,
using Qt 6.12.0, through controlled localhost ICY containing the user-supplied
artist/title and public MusicBrainz / Cover Art Archive. This is not a capture
of the original radio broadcast.

`norman-search.json` and `norman-recording.json` are projections of the HTTP 200
responses: identities, titles, credits, all returned releases/groups, counts
when supplied, dates and version fields are retained. Unrelated aliases/tags/
relationships are omitted. `norman-cover.json` is the received CAA JSON.
`norman-spaced-empty.json` is the actual HTTP 200 empty search response for
`recording:"L. A. Chill"`; its fallback uses the compact title `LA Chill`.

The original bodies and complete Qt trace are retained outside the repository
in the evidence directory documented by the local STAGE7B5.md report.
Search: `recording:"L.A. Chill" AND artist:"Norman Brown" AND NOT video:true AND NOT comment:live`.
Recording: `f05d2073-c9b5-41a0-b1e9-497e7f60354c`.
Release group: `ae259dbd-b97f-4085-9983-be735184f53d` (Let’s Get Away).

Tests use these records on localhost and rewrite artwork URLs to controlled
PNG/error responses. Altered titles/error scenarios are synthetic negative
tests, not evidence of new public API responses. Fixture lookup uses
QFINDTESTDATA and does not depend on the working directory.

## Classic Vinyl

`classic-vinyl-icy.json` was captured on 2026-11-27 by the production StreamReader
from the public Classic Vinyl stream. The current song was Vikki Carr, not the
historical Vic Damone example. The complete observed `Title by Artist - Classic
Vinyl on walmradio.com` payload, including its internal apostrophe, is retained.
No audio is stored. Tests replay that exact metadata through localhost ICY and
the production parser while preserving the original text shown by RadioList.

## Kaśka Sochacka / Kortez

`kaska-search.json` is the unmodified HTTP 200 alternative search response for
Kaśka Sochacka / Kortez — Jak my, captured by the production resolver on
2026-11-27. MusicBrainz names the recording `Jak my - z filmu „Nasza rewolucja”`.
Tests preserve the original credits and search releases, but deliberately omit
releases in the controlled lookup response: that lookup is not a captured API
response and must not establish an album/edition. Modified source credits/live
versions and the second ambiguous candidate are synthetic negative scenarios.
