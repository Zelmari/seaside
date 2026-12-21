# On hold: FIFO and commit-timing protocols

**Not merged. Has a known bug.**

These 6 commits from 2026-12-02, about 2,450 lines, add FIFO barriers and presentation-clock commit timing (`src/surface_fifo.cpp`, `src/commit_timing.cpp`, `src/subsurface_snapshot.cpp`). They are meant for Vulkan FIFO pacing.

## Why it is on hold

- **Known bug:** a waiting commit is released from an idle callback that runs after the frame handler. A vsynced game can drop to half its frame rate while a visible cursor moves (`src/surface_fifo.cpp:41-48`, `:374-382`).
- Its changes to `commit_frame` predate 2.0.0's idle repaint, tearing fallback and front-buffer reuse. They must be redone against that code.
- See plan item 3.3 in `plans/responsiveness-and-latency-analysis.md`.

## What would unblock it

Release FIFO waits from the frame path, not from a later idle callback. Rebase onto `main`'s `output_repaint` and `commit_frame`, then measure vsynced Vulkan games with the cursor moving on real hardware. Drop this file's commit before merging.
