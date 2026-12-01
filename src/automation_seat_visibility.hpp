#ifndef SEASIDE_AUTOMATION_SEAT_VISIBILITY_HPP
#define SEASIDE_AUTOMATION_SEAT_VISIBILITY_HPP

#include <optional>
#include <wayland-server-core.h>
#include <wayland-server-protocol.h>

namespace seaside {

// Wayland advertises a global inside wl_global_create, before wlroots returns
// the new seat. Insert the owner first, then record the exact global.
class AutomationSeatVisibility final {
  public:
    explicit AutomationSeatVisibility(wl_client *owner) noexcept : owner_(owner), next_(first_) {
        first_ = this;
    }
    ~AutomationSeatVisibility() {
        auto **link = &first_;
        while (*link != this) {
            link = &(*link)->next_;
        }
        *link = next_;
    }
    AutomationSeatVisibility(const AutomationSeatVisibility &) = delete;
    AutomationSeatVisibility &operator=(const AutomationSeatVisibility &) = delete;

    void set_global(wl_global *global) noexcept { global_ = global; }

    static std::optional<bool> visible(const wl_client *client, const wl_global *global) noexcept {
        if (wl_global_get_interface(global) == &wl_seat_interface) {
            for (auto *entry = first_; entry; entry = entry->next_) {
                if (!entry->global_ || entry->global_ == global) {
                    return client == entry->owner_;
                }
            }
        }
        return {};
    }

    static bool private_global(const wl_global *global) noexcept {
        for (auto *entry = first_; global && entry; entry = entry->next_) {
            if (entry->global_ == global) {
                return true;
            }
        }
        return false;
    }

  private:
    static inline thread_local AutomationSeatVisibility *first_ = nullptr;
    wl_client *owner_;
    wl_global *global_ = nullptr;
    AutomationSeatVisibility *next_;
};

} // namespace seaside
#endif
