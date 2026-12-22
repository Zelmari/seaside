#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <xcb/xcb.h>
#include <xcb/xfixes.h>
#include <xcb/xinput.h>

static constexpr uint32_t pointer_events =
    XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_POINTER_MOTION |
    XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE;

struct Probe {
    xcb_window_t window = XCB_NONE;
    xcb_window_t popup = XCB_NONE;
    uint8_t xinput = 0;
    bool hidden = false;
};

static xcb_atom_t atom(xcb_connection_t *connection, const char *name) {
    const xcb_intern_atom_cookie_t cookie =
        xcb_intern_atom(connection, false, (uint16_t)strlen(name), name);
    xcb_intern_atom_reply_t *reply = xcb_intern_atom_reply(connection, cookie, NULL);
    const xcb_atom_t value = reply ? reply->atom : static_cast<xcb_atom_t>(XCB_ATOM_NONE);
    free(reply);
    return value;
}

static bool succeeded(xcb_connection_t *connection, xcb_void_cookie_t cookie) {
    xcb_generic_error_t *error = xcb_request_check(connection, cookie);
    if (!error) {
        return xcb_connection_has_error(connection) == 0;
    }
    fprintf(stderr, "X11 request failed with error %u\n", error->error_code);
    free(error);
    return false;
}

static bool update_color(xcb_connection_t *connection, const xcb_screen_t *screen,
                         xcb_window_t window, uint32_t rgb) {
    const uint16_t red = ((rgb >> 16) & 255U) * 257U;
    const uint16_t green = ((rgb >> 8) & 255U) * 257U;
    const uint16_t blue = (rgb & 255U) * 257U;
    const xcb_alloc_color_cookie_t cookie =
        xcb_alloc_color(connection, screen->default_colormap, red, green, blue);
    xcb_alloc_color_reply_t *reply = xcb_alloc_color_reply(connection, cookie, NULL);
    if (!reply) {
        return false;
    }
    const uint32_t pixel = reply->pixel;
    free(reply);
    return succeeded(connection, xcb_change_window_attributes_checked(connection, window,
                                                                      XCB_CW_BACK_PIXEL, &pixel)) &&
           succeeded(connection, xcb_clear_area_checked(connection, false, window, 0, 0, 0, 0));
}

static double fixed(xcb_input_fp3232_t value) {
    return value.integral + value.frac / 4294967296.0;
}

// The first two valuators are the relative x and y motion.
static void log_raw_motion(xcb_input_raw_button_press_event_t *event) {
    const uint32_t *mask = xcb_input_raw_button_press_valuator_mask(event);
    const xcb_input_fp3232_t *value = xcb_input_raw_button_press_axisvalues_raw(event);
    double motion[2] = {};
    for (unsigned i = 0; event->valuators_len && i < 2; ++i) {
        if (mask[0] & (1U << i)) {
            motion[i] = fixed(*value++);
        }
    }
    printf("raw-motion %g %g\n", motion[0], motion[1]);
}

static void log_event(xcb_generic_event_t *event, uint8_t type, const Probe &probe) {
    switch (type) {
    case XCB_KEY_PRESS:
    case XCB_KEY_RELEASE: {
        const auto *key = reinterpret_cast<const xcb_key_press_event_t *>(event);
        printf("key %u %s state=%u\n", key->detail, type == XCB_KEY_PRESS ? "press" : "release",
               key->state);
        break;
    }
    case XCB_GE_GENERIC: {
        const auto *generic = reinterpret_cast<const xcb_ge_generic_event_t *>(event);
        if (generic->extension == probe.xinput && generic->event_type == XCB_INPUT_RAW_MOTION) {
            log_raw_motion(reinterpret_cast<xcb_input_raw_button_press_event_t *>(event));
        }
        break;
    }
    case XCB_MAP_NOTIFY:
        puts("map");
        break;
    case XCB_UNMAP_NOTIFY:
        puts("unmap");
        break;
    case XCB_FOCUS_IN:
    case XCB_FOCUS_OUT:
        puts(type == XCB_FOCUS_IN ? "focus-in" : "focus-out");
        break;
    case XCB_ENTER_NOTIFY:
    case XCB_LEAVE_NOTIFY: {
        const auto *crossing = reinterpret_cast<const xcb_enter_notify_event_t *>(event);
        printf("pointer-%s %u %d %d root=%d,%d mode=%u\n",
               type == XCB_ENTER_NOTIFY ? "enter" : "leave", crossing->time, crossing->event_x,
               crossing->event_y, crossing->root_x, crossing->root_y, crossing->mode);
        break;
    }
    case XCB_MOTION_NOTIFY: {
        const auto *motion = reinterpret_cast<const xcb_motion_notify_event_t *>(event);
        printf("pointer-motion %u %d %d root=%d,%d\n", motion->time, motion->event_x,
               motion->event_y, motion->root_x, motion->root_y);
        break;
    }
    case XCB_BUTTON_PRESS:
    case XCB_BUTTON_RELEASE: {
        const auto *button = reinterpret_cast<const xcb_button_press_event_t *>(event);
        printf("pointer-button %u %u %s %d %d%s\n", button->time, button->detail,
               type == XCB_BUTTON_PRESS ? "press" : "release", button->event_x, button->event_y,
               button->event == probe.popup ? " popup" : "");
        break;
    }
    case XCB_CONFIGURE_NOTIFY: {
        const auto *configure = reinterpret_cast<const xcb_configure_notify_event_t *>(event);
        printf("configure %d %d %u %u\n", configure->x, configure->y, configure->width,
               configure->height);
        break;
    }
    default:
        break;
    }
}

static bool done(xcb_connection_t *connection, xcb_atom_t protocols, xcb_atom_t close_atom,
                 const Probe *probe) {
    xcb_generic_event_t *event;
    while ((event = xcb_poll_for_event(connection))) {
        const uint8_t type = event->response_type & 0x7f;
        const xcb_client_message_event_t *message = (const xcb_client_message_event_t *)event;
        const bool close_requested = type == XCB_CLIENT_MESSAGE && message->type == protocols &&
                                     message->format == 32 && message->data.data32[0] == close_atom;
        if (probe) {
            log_event(event, type, *probe);
        }
        free(event);
        if (close_requested) {
            return true;
        }
    }
    return false;
}

static bool set_fullscreen(xcb_connection_t *connection, const xcb_screen_t *screen,
                           xcb_window_t window, bool fullscreen) {
    xcb_client_message_event_t message{};
    message.response_type = XCB_CLIENT_MESSAGE;
    message.format = 32;
    message.window = window;
    message.type = atom(connection, "_NET_WM_STATE");
    message.data.data32[0] = fullscreen ? 1 : 0;
    message.data.data32[1] = atom(connection, "_NET_WM_STATE_FULLSCREEN");
    message.data.data32[3] = 1;
    printf("ewmh-fullscreen %u\n", fullscreen);
    return succeeded(connection, xcb_send_event_checked(connection, false, screen->root,
                                                        XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT |
                                                            XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                                                        reinterpret_cast<const char *>(&message)));
}

static bool hide_cursor(xcb_connection_t *connection, xcb_window_t window) {
    auto *version = xcb_xfixes_query_version_reply(
        connection, xcb_xfixes_query_version(connection, 5, 0), nullptr);
    if (!version || version->major_version < 4) {
        free(version);
        puts("xfixes-hide unsupported");
        return false;
    }
    free(version);
    const bool hidden = succeeded(connection, xcb_xfixes_hide_cursor_checked(connection, window));
    printf("xfixes-hide %s\n", hidden ? "ok" : "failed");
    return hidden;
}

static void center_pointer(xcb_connection_t *connection, xcb_window_t window) {
    auto *geometry =
        xcb_get_geometry_reply(connection, xcb_get_geometry(connection, window), nullptr);
    if (geometry) {
        const auto x = static_cast<int16_t>(geometry->width / 2);
        const auto y = static_cast<int16_t>(geometry->height / 2);
        const bool warped = succeeded(
            connection, xcb_warp_pointer_checked(connection, XCB_NONE, window, 0, 0, 0, 0, x, y));
        printf("warp %s %d %d\n", warped ? "ok" : "failed", x, y);
    }
    free(geometry);
}

static void grab_pointer(xcb_connection_t *connection, xcb_window_t window, bool relative) {
    xcb_generic_error_t *error = nullptr;
    auto *reply = xcb_grab_pointer_reply(connection,
                                         xcb_grab_pointer(connection, true, window, pointer_events,
                                                          XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC,
                                                          window, XCB_NONE, XCB_CURRENT_TIME),
                                         &error);
    printf("grab %s status=%d error=%u\n", relative ? "relative" : "confine",
           reply ? reply->status : -1, error ? error->error_code : 0);
    const bool acquired = reply && reply->status == XCB_GRAB_STATUS_SUCCESS;
    free(reply);
    free(error);
    if (relative && acquired) {
        center_pointer(connection, window);
    }
}

static bool select_raw_motion(xcb_connection_t *connection, xcb_window_t root, Probe &probe) {
    const auto *extension = xcb_get_extension_data(connection, &xcb_input_id);
    // GLFW asks for 2.0. From 2.1 on, the owner of a grab gets each event twice.
    auto *version = xcb_input_xi_query_version_reply(
        connection, xcb_input_xi_query_version(connection, 2, 0), nullptr);
    if (!extension || !extension->present || !version) {
        free(version);
        return false;
    }
    free(version);
    probe.xinput = extension->major_opcode;
    const struct {
        xcb_input_event_mask_t head;
        uint32_t mask;
    } selection{{XCB_INPUT_DEVICE_ALL_MASTER, 1}, XCB_INPUT_XI_EVENT_MASK_RAW_MOTION};
    return succeeded(connection,
                     xcb_input_xi_select_events_checked(connection, root, 1, &selection.head));
}

static bool open_popup(xcb_connection_t *connection, const xcb_screen_t *screen, Probe &probe,
                       int x, int y, unsigned width, unsigned height) {
    auto *origin = xcb_translate_coordinates_reply(
        connection, xcb_translate_coordinates(connection, probe.window, screen->root, 0, 0),
        nullptr);
    if (!origin) {
        return false;
    }
    probe.popup = xcb_generate_id(connection);
    const uint32_t attributes[] = {screen->white_pixel, true, pointer_events};
    xcb_create_window(connection, XCB_COPY_FROM_PARENT, probe.popup, screen->root,
                      (int16_t)(origin->dst_x + x), (int16_t)(origin->dst_y + y), (uint16_t)width,
                      (uint16_t)height, 0, XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                      XCB_CW_BACK_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, attributes);
    free(origin);
    return succeeded(connection, xcb_map_window_checked(connection, probe.popup));
}

// What the client itself can find out about the focus, pointer and keys.
static void print_state(xcb_connection_t *connection, xcb_window_t window) {
    auto *focus = xcb_get_input_focus_reply(connection, xcb_get_input_focus(connection), nullptr);
    auto *pointer =
        xcb_query_pointer_reply(connection, xcb_query_pointer(connection, window), nullptr);
    auto *keymap = xcb_query_keymap_reply(connection, xcb_query_keymap(connection), nullptr);
    if (focus && pointer && keymap) {
        int keys = 0;
        for (const uint8_t bits : keymap->keys) {
            keys += __builtin_popcount(bits);
        }
        printf("state focused=%d pointer=%d,%d mask=%u keys=%d\n", focus->focus == window,
               pointer->win_x, pointer->win_y, pointer->mask, keys);
    }
    free(focus);
    free(pointer);
    free(keymap);
}

static int count_devices(xcb_connection_t *connection) {
    auto *reply = xcb_input_xi_query_device_reply(
        connection, xcb_input_xi_query_device(connection, XCB_INPUT_DEVICE_ALL), nullptr);
    const int count = reply ? reply->num_infos : -1;
    free(reply);
    return count;
}

// An empty cursor of the window's own, as GLFW and SDL use. XFixes instead
// hides the cursor for all windows on the screen.
static bool set_cursor(xcb_connection_t *connection, xcb_window_t window, bool visible) {
    xcb_cursor_t cursor = XCB_NONE;
    if (!visible) {
        const xcb_pixmap_t empty = xcb_generate_id(connection);
        const xcb_gcontext_t context = xcb_generate_id(connection);
        const xcb_rectangle_t whole{0, 0, 1, 1};
        const uint32_t clear = 0;
        cursor = xcb_generate_id(connection);
        xcb_create_pixmap(connection, 1, empty, window, 1, 1);
        xcb_create_gc(connection, context, empty, XCB_GC_FOREGROUND, &clear);
        xcb_poly_fill_rectangle(connection, empty, context, 1, &whole);
        xcb_create_cursor(connection, cursor, empty, empty, 0, 0, 0, 0, 0, 0, 0, 0);
        xcb_free_gc(connection, context);
        xcb_free_pixmap(connection, empty);
    }
    const bool ok =
        succeeded(connection,
                  xcb_change_window_attributes_checked(connection, window, XCB_CW_CURSOR, &cursor));
    if (cursor) {
        xcb_free_cursor(connection, cursor);
    }
    return ok;
}

static bool handle_probe_command(xcb_connection_t *connection, const xcb_screen_t *screen,
                                 Probe &probe, const char *line) {
    const xcb_window_t window = probe.window;
    bool &hidden = probe.hidden;
    int x, y;
    unsigned width, height;
    if (strcmp(line, "grab\n") == 0 || strcmp(line, "relative\n") == 0) {
        const bool relative = strcmp(line, "relative\n") == 0;
        if (!relative || hidden || (hidden = hide_cursor(connection, window))) {
            grab_pointer(connection, window, relative);
        }
    } else if (strcmp(line, "capture\n") == 0) {
        // The order that GLFW uses.
        set_cursor(connection, window, false);
        center_pointer(connection, window);
        grab_pointer(connection, window, false);
    } else if (strcmp(line, "release\n") == 0) {
        xcb_ungrab_pointer(connection, XCB_CURRENT_TIME);
        printf("release %s\n", set_cursor(connection, window, true) ? "ok" : "failed");
    } else if (strcmp(line, "ungrab\n") == 0) {
        const bool ok =
            succeeded(connection, xcb_ungrab_pointer_checked(connection, XCB_CURRENT_TIME));
        printf("ungrab %s\n", ok ? "ok" : "failed");
        if (hidden && succeeded(connection, xcb_xfixes_show_cursor_checked(connection, window))) {
            hidden = false;
            puts("xfixes-show ok");
        }
    } else if (strcmp(line, "raw\n") == 0) {
        printf("raw %s\n", select_raw_motion(connection, screen->root, probe) ? "ok" : "failed");
    } else if (strcmp(line, "state\n") == 0) {
        print_state(connection, window);
    } else if (strcmp(line, "devices\n") == 0) {
        printf("devices %d\n", count_devices(connection));
    } else if (sscanf(line, "popup %d %d %u %u", &x, &y, &width, &height) == 4) {
        const bool ok = open_popup(connection, screen, probe, x, y, width, height);
        printf("popup %s\n", ok ? "ok" : "failed");
    } else if (strcmp(line, "popdown\n") == 0) {
        xcb_destroy_window(connection, probe.popup);
        xcb_flush(connection);
        puts("popdown ok");
    } else if (strcmp(line, "fullscreen\n") == 0 || strcmp(line, "windowed\n") == 0) {
        set_fullscreen(connection, screen, window, strcmp(line, "fullscreen\n") == 0);
    } else {
        return false;
    }
    return true;
}

static bool serve(xcb_connection_t *connection, const xcb_screen_t *screen, xcb_window_t window,
                  xcb_atom_t protocols, xcb_atom_t close_atom, bool pointer_probe) {
    struct pollfd watched[] = {
        {.fd = STDIN_FILENO, .events = POLLIN, .revents = 0},
        {.fd = xcb_get_file_descriptor(connection), .events = POLLIN, .revents = 0}};
    Probe probe{.window = window};
    while (!xcb_connection_has_error(connection)) {
        if (done(connection, protocols, close_atom, pointer_probe ? &probe : nullptr)) {
            return true;
        }
        if (poll(watched, sizeof(watched) / sizeof(watched[0]), -1) < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (watched[1].revents & (POLLERR | POLLHUP | POLLNVAL)) {
            return false;
        }
        if (!(watched[0].revents & (POLLIN | POLLHUP))) {
            continue;
        }
        char line[32];
        if (!fgets(line, sizeof(line), stdin) || strcmp(line, "quit\n") == 0) {
            return true;
        }
        if (pointer_probe && handle_probe_command(connection, screen, probe, line)) {
            continue;
        }
        if (strlen(line) == 13 && line[12] == '\n' && strncmp(line, "color ", 6) == 0 &&
            strspn(line + 6, "0123456789abcdefABCDEF") == 6) {
            const uint32_t rgb = (uint32_t)strtoul(line + 6, NULL, 16);
            if (update_color(connection, screen, window, rgb)) {
                printf("COLOR %06" PRIx32 "\n", rgb);
                fflush(stdout);
                continue;
            }
        }
        fputs("Expected color RRGGBB, grab, relative, ungrab, capture, release, fullscreen, "
              "windowed, raw, state, "
              "devices, popup X Y WIDTH HEIGHT, popdown or quit\n",
              stderr);
        return false;
    }
    return false;
}

int main(int argc, char **argv) {
    const char *title = "Seaside Part 7 X11 capture";
    bool pointer_probe = false;
    bool fullscreen = false;
    unsigned width = 256, height = 144;
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--pointer-probe") == 0) {
            pointer_probe = true;
        } else if (strcmp(argv[i], "--fullscreen") == 0) {
            fullscreen = true;
        } else if (strncmp(argv[i], "--title=", sizeof("--title=") - 1) == 0) {
            title = argv[i] + sizeof("--title=") - 1;
        } else if (sscanf(argv[i], "--size=%ux%u", &width, &height) == 2) {
            continue;
        } else {
            fputs("Usage: seaside-part7-x11-client [--pointer-probe] [--fullscreen] "
                  "[--title=TITLE] [--size=WIDTHxHEIGHT]\n",
                  stderr);
            return EXIT_FAILURE;
        }
    }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    const char window_class[] = "seaside-part7-x11\0SeasidePart7X11";
    int screen_index = 0;
    xcb_connection_t *connection = xcb_connect(NULL, &screen_index);
    if (!connection || xcb_connection_has_error(connection)) {
        fputs("Could not open the session X11 display\n", stderr);
        if (connection) {
            xcb_disconnect(connection);
        }
        return EXIT_FAILURE;
    }

    xcb_screen_iterator_t screens = xcb_setup_roots_iterator(xcb_get_setup(connection));
    for (int index = 0; index < screen_index && screens.rem; ++index) {
        xcb_screen_next(&screens);
    }
    const xcb_screen_t *screen = screens.data;
    if (!screens.rem) {
        xcb_disconnect(connection);
        return EXIT_FAILURE;
    }
    const xcb_window_t window = xcb_generate_id(connection);
    const xcb_atom_t name = atom(connection, "_NET_WM_NAME");
    const xcb_atom_t encoding = atom(connection, "UTF8_STRING");
    const xcb_atom_t protocols = atom(connection, "WM_PROTOCOLS");
    const xcb_atom_t close_atom = atom(connection, "WM_DELETE_WINDOW");
    uint32_t events = XCB_EVENT_MASK_STRUCTURE_NOTIFY;
    if (pointer_probe) {
        events |= pointer_events | XCB_EVENT_MASK_FOCUS_CHANGE | XCB_EVENT_MASK_KEY_PRESS |
                  XCB_EVENT_MASK_KEY_RELEASE;
    }
    const uint32_t attributes[] = {screen->black_pixel, events};
    bool ok =
        name && encoding && protocols && close_atom &&
        succeeded(connection,
                  xcb_create_window_checked(connection, XCB_COPY_FROM_PARENT, window, screen->root,
                                            0, 0, (uint16_t)width, (uint16_t)height, 0,
                                            XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual,
                                            XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK, attributes));
    if (ok) {
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_NAME,
                            XCB_ATOM_STRING, 8, strlen(title), title);
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, window, name, encoding, 8,
                            strlen(title), title);
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, window, XCB_ATOM_WM_CLASS,
                            XCB_ATOM_STRING, 8, sizeof(window_class), window_class);
        xcb_change_property(connection, XCB_PROP_MODE_REPLACE, window, protocols, XCB_ATOM_ATOM, 32,
                            1, &close_atom);
        if (fullscreen) {
            const auto state = atom(connection, "_NET_WM_STATE");
            const auto fullscreen_state = atom(connection, "_NET_WM_STATE_FULLSCREEN");
            ok = state && fullscreen_state &&
                 succeeded(connection, xcb_change_property_checked(
                                           connection, XCB_PROP_MODE_REPLACE, window, state,
                                           XCB_ATOM_ATOM, 32, 1, &fullscreen_state));
        }
        ok = ok && update_color(connection, screen, window, 0x2496D0) &&
             succeeded(connection, xcb_map_window_checked(connection, window));
        if (ok && fullscreen) {
            ok = set_fullscreen(connection, screen, window, true);
        }
    }
    if (ok) {
        // The compositor's mapped-window event is the Wayland-side readiness check.
        printf("READY %" PRIu32 "\n", window);
        fflush(stdout);
        // Keep poll in step with the command stream when several lines arrive together.
        setvbuf(stdin, NULL, _IONBF, 0);
        ok = serve(connection, screen, window, protocols, close_atom, pointer_probe);
        xcb_destroy_window(connection, window);
        xcb_flush(connection);
    }
    xcb_disconnect(connection);
    return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
