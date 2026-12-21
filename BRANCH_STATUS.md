# On hold: remaining cursor and pointer work

**Partly merged.** 4 of this branch's 14 commits are in 2.0.0 as cherry-picks:
- `68cb807`: idle fast path
- `3e4b6b0`: stable constraint hits
- `c3ab042`: test for `3e4b6b0`
- `dff8bf5`: test

The other 10 are not merged.

## Why the rest is on hold

- `CursorPacing` (`src/cursor_pacing.cpp`) holds cursor motion whenever a game runs below half the refresh rate. At 360 Hz, that is any game under 180 FPS. It also waits on a 1 ms padded timer capped "for 60 Hz", which adds cursor latency exactly where it hurts.
- The remaining fixes cover cursor callbacks, acquire fences, output membership and DRM cursor qualification. They need rebasing onto 2.0.0's cursor and repaint code, and verifying on real DRM hardware.
- See plan item 1.8 in `plans/responsiveness-and-latency-analysis.md`.

## What would unblock it

Rebase onto `main` without the pacing threshold, or with one that never delays the cursor at high refresh rates. Then verify on AMD hardware at 360 Hz. Drop this file's commit before merging.
