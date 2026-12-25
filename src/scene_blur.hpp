#ifndef SEASIDE_SCENE_BLUR_H
#define SEASIDE_SCENE_BLUR_H

#include <pixman.h>

struct wlr_box;
struct wlr_output;
struct wlr_scene_buffer;
struct wlr_scene_tree;
struct wlr_surface;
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
// Blurs what is behind the content, but only inside the area. The area and the
// viewport are in layout coordinates. A visible patch refused for synchronization
// reports its blocking surface separately from the return value, which means a
// patch is actually applied.
bool seaside_scene_blur_update(struct seaside_scene_blur **blur, struct wlr_scene_tree *stack,
                               struct wlr_scene_tree *window, struct wlr_scene_tree *content,
                               const pixman_region32_t *area, struct wlr_output *output,
                               const struct wlr_box *viewport, double strength, int passes,
                               struct wlr_surface **blocked_source = nullptr);
void seaside_scene_blur_remove_output(struct seaside_scene_blur *blur, struct wlr_output *output);
void seaside_scene_blur_destroy(struct seaside_scene_blur **blur);

#endif
