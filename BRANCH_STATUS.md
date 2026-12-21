# On hold: legacy screencopy into client DMA-BUFs

**Not merged. Predates 2.0.0, and has not been reviewed against current `main`.**

These 4 commits from 2026-12-02 render `wlr-screencopy` captures straight into client DMA-BUFs, fenced with GLES sync objects.

## Why it is on hold

- It conflicts in design with `main`'s idle-lock capture path. It saves capture cost only, with no input or display latency gain.
- The latency plan, `plans/responsiveness-and-latency-analysis.md`, says to rebase it only after item 3.1.
- It needs real GBM and DRM hardware to verify.

## What would unblock it

Finish plan item 3.1, then rebase this branch, review it against the idle-lock design, and bench capture cost on hardware. Drop this file's commit before merging.
