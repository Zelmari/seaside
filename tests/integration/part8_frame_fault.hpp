#ifndef SEASIDE_PART8_FRAME_FAULT_H
#define SEASIDE_PART8_FRAME_FAULT_H

struct wlr_output;

// A model of a KMS driver that advertises asynchronous page flips but rejects
// some of them in atomic check, before anything is applied. Only buffer
// commits on `output` are modelled. Accepted asynchronous commits are passed
// on synchronized, because the headless backend has no tearing flips.
struct part8_async_model {
    struct wlr_output *output;
    // Reject the next `reject_next` asynchronous commits whatever their state.
    unsigned reject_next;
    // Reject the next `reject_sync_next` synchronized commits, as for a
    // buffer the plane cannot show at all.
    unsigned reject_sync_next;
    // Reject every asynchronous commit: an unsupported kernel or driver.
    bool reject_all;
    // The kernel rejects an asynchronous flip whose cursor plane properties
    // changed since the last successful commit. Set when the test moves, hides
    // or re-images the cursor; cleared by any successful commit.
    bool cursor_dirty;
    // Every buffer commit attempt, and the asynchronous ones among them.
    unsigned attempts, async_attempts;
    // Successful commits, and the asynchronous ones among them.
    unsigned presented, async_presented;
    unsigned rejected;
};

extern struct part8_async_model part8_async;

#endif
