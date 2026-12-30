#ifndef SEASIDE_SELECTION_KEEPER_HPP
#define SEASIDE_SELECTION_KEEPER_HPP

#include <chrono>
#include <cstddef>
#include <memory>
#include <span>
#include <string>
#include <vector>

struct wl_event_loop;
struct wlr_seat;

namespace seaside {

struct SelectionKeeperOptions {
    bool clipboard = true;
    bool primary = false;
    // For all the types of one copy together.
    std::size_t max_bytes = 16 * 1024 * 1024;
    // Gives up on an app that does not finish sending, or a paste that does
    // not finish reading.
    std::chrono::milliseconds timeout{10000};
    bool operator==(const SelectionKeeperOptions &) const = default;
};

// The types worth keeping from a selection that offers these, best first:
// text, one image and copied files. None for a password manager's copy.
std::vector<std::string> kept_selection_types(std::span<const std::string> offered);

// Copies each clipboard (and, if wanted, primary selection) as it is set,
// without blocking. When the app that set it goes away while it is still the
// selection, offers the copy instead, so it can still be pasted. A new
// selection, or a client clearing it, drops the copy.
class SelectionKeeper {
  public:
    // The seat must outlive the keeper, or the keeper stops with it.
    static std::unique_ptr<SelectionKeeper> create(wl_event_loop *loop, wlr_seat *seat,
                                                   SelectionKeeperOptions options = {});
    ~SelectionKeeper();
    SelectionKeeper(const SelectionKeeper &) = delete;
    SelectionKeeper &operator=(const SelectionKeeper &) = delete;

    // Turning a selection off drops its copy, but leaves one already offered.
    void set_options(const SelectionKeeperOptions &options) noexcept;
    // For tests: whether a copy of the current selection is complete.
    bool clipboard_ready() const noexcept;
    bool primary_ready() const noexcept;

    struct Impl;

  private:
    explicit SelectionKeeper(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace seaside

#endif
