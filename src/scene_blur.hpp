#ifndef SEASIDE_SCENE_BLUR_H
#define SEASIDE_SCENE_BLUR_H

#include "wlr_compat.hpp"

#include <pixman.h>

extern "C" {
#include <wlr/util/box.h>
}

struct wlr_output;
struct wlr_scene_buffer;
struct wlr_scene_tree;
struct seaside_scene_blur;

// A tree that can have blur behind its content, such as a window or a bar.
struct seaside_blur_host {
    struct wlr_scene_tree *content;
    // The window it belongs to, if it is one.
    void *window;
    struct seaside_scene_blur *blur;
};

// Lives as long as the tree. Null without memory, and then it just never blurs.
struct seaside_blur_host *seaside_blur_host_add(struct wlr_scene_tree *tree,
                                                struct wlr_scene_tree *content,
                                                void *window = nullptr);
struct seaside_blur_host *seaside_blur_host_find(struct wlr_scene_tree *tree);

// Call after assigning a compositor-owned immutable image to a scene node,
// or pass false when replacing one with an untracked buffer.
void seaside_scene_blur_mark_image(struct wlr_scene_buffer *node, bool immutable);
// What to blur: whatever the stack shows below the window, where the content
// covers the area. The area and the viewport are in layout coordinates.
struct seaside_blur_request {
    struct wlr_scene_tree *stack, *window, *content;
    const pixman_region32_t *area;
    struct wlr_output *output;
    struct wlr_box viewport;
    double strength;
    int passes;
};

// Brings the blur up to date for the next frame. True if there is any.
bool seaside_scene_blur_update(struct seaside_scene_blur **blur,
                               const struct seaside_blur_request &request);
// True if an update would do something. It changes nothing itself.
bool seaside_scene_blur_outdated(struct seaside_scene_blur *blur,
                                 const struct seaside_blur_request &request);
void seaside_scene_blur_remove_output(struct seaside_scene_blur *blur, struct wlr_output *output);
void seaside_scene_blur_destroy(struct seaside_scene_blur **blur);

#endif
