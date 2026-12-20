#ifndef SEASIDE_TEARING_MODE_HPP
#define SEASIDE_TEARING_MODE_HPP

// When the top fullscreen window on an output is presented with asynchronous
// page flips. The rest of the tearing test (nothing above the window, an
// unchanged cursor, no rejected flips) applies in every mode.
enum seaside_tearing_mode {
    // Always synchronized.
    SEASIDE_TEARING_OFF,
    // When a surface of the window carries the wp_tearing_control_v1 async hint.
    SEASIDE_TEARING_CLIENT,
    // Without the hint too, unless a surface of the window is video or photo
    // content (wp_content_type_v1) and none asks for async.
    SEASIDE_TEARING_ALWAYS,
};

#endif
