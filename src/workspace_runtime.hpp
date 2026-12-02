#ifndef SEASIDE_WORKSPACE_RUNTIME_HPP
#define SEASIDE_WORKSPACE_RUNTIME_HPP

#include <expected>
#include <memory>
#include <string>
#include <string_view>

struct wl_display;

namespace seaside {

// The connection owns this lease; releasing it only queues filesystem work.
class WorkspaceRuntime {
  public:
    static std::expected<WorkspaceRuntime, int> create(wl_display *display, std::string parent);
    std::string_view path() const noexcept;

  private:
    struct Entry;
    struct Retire {
        void operator()(Entry *entry) const noexcept;
    };
    std::unique_ptr<Entry, Retire> entry_;
};

} // namespace seaside
#endif
