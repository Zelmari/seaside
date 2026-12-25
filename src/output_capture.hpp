#ifndef SEASIDE_OUTPUT_CAPTURE_HPP
#define SEASIDE_OUTPUT_CAPTURE_HPP

#include <expected>
#include <memory>
#include <span>
#include <string_view>
#include <sys/types.h>

struct wl_display;
struct wlr_ext_image_copy_capture_manager_v1;
struct wlr_output;
struct wlr_security_context_manager_v1;

namespace seaside {
namespace detail {
struct OutputCaptureState;
}

enum class OutputCaptureError {
    invalid_display,
    allocation,
    security_context_creation,
    layout_creation,
    source_manager_creation,
    copy_manager_creation,
    legacy_manager_creation,
};

// Installs display-wide output image-source and image-copy globals. All calls
// belong to the display event-loop thread.
class OutputCapture final {
  public:
    static std::expected<OutputCapture, OutputCaptureError> create(wl_display *display) noexcept;
    ~OutputCapture();
    OutputCapture(OutputCapture &&) noexcept;
    OutputCapture &operator=(OutputCapture &&) noexcept;
    OutputCapture(const OutputCapture &) = delete;
    OutputCapture &operator=(const OutputCapture &) = delete;

    // The shared image-copy manager is owned by the display.
    wlr_ext_image_copy_capture_manager_v1 *copy_manager() const noexcept;
    // Knows which clients are sandboxed. The display owns it.
    wlr_security_context_manager_v1 *sandboxes() const noexcept;
    // Removing an output stops its capture sessions. Global bindings survive.
    bool add_output(wlr_output *output, int x, int y) noexcept;
    bool position(wlr_output *output, int x, int y) noexcept;
    void remove_output(wlr_output *output) noexcept;
    // A hardware cursor update may leave the underlying scene undamaged.
    void cursor_changed() noexcept;
    // Forgets frames that wait to be shown. The next frame serves the captures.
    void drop_pending() noexcept;

    // Match a live client with the peer credentials and capture bindings on
    // this display, including an output binding when an output is enabled.
    bool client_ready(pid_t pid, uid_t uid) const noexcept;

  private:
    explicit OutputCapture(std::unique_ptr<detail::OutputCaptureState> state) noexcept;
    std::unique_ptr<detail::OutputCaptureState> state_;
};

// Globals a client launched into an isolated workspace may bind.
std::span<const std::string_view> ordinary_app_globals() noexcept;
// Globals a sandboxed app may bind on top of the ordinary ones.
std::span<const std::string_view> sandboxed_app_globals() noexcept;

} // namespace seaside

#endif
