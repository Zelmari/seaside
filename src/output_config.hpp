#ifndef SEASIDE_OUTPUT_CONFIG_HPP
#define SEASIDE_OUTPUT_CONFIG_HPP

#include "config.hpp"
#include "desktop.hpp"
#include "tty_drm.hpp"

namespace seaside {

// True when render.adaptive_sync is the only output-affecting change.
bool adaptive_sync_only_change(const Config &active, const Config &candidate) noexcept;

class OutputConfig {
  public:
    struct Output {
        std::string id, connector, identity, make, model, disabled_reason;
        Resolution preferred;
        int max_refresh_millihz = 0;
        std::int64_t max_pixels = 0;
        wlr_output *handle = nullptr;
        bool enabled = false;
        bool adaptive_sync_requested = false;
        bool adaptive_sync_rejected = false;
        // A fullscreen-mode release waiting out the focus debounce.
        bool adaptive_sync_release = false;
        // The composed retry failed; commit the change on its own.
        bool adaptive_sync_fallback = false;
        // The display rejected a change on a buffer commit and its composed
        // retry. Use the standalone commit until the configuration changes.
        bool adaptive_sync_standalone = false;
        std::optional<bool> adaptive_sync_supported;
        DrmOutputStatus status{};
    };

    // Focus that leaves a fullscreen game and returns within this time
    // leaves adaptive sync on.
    static constexpr int adaptive_sync_release_ms = 500;

    OutputConfig(DrmOutputControl &drm, Desktop &desktop);
    ~OutputConfig();
    OutputConfig(const OutputConfig &) = delete;
    OutputConfig &operator=(const OutputConfig &) = delete;
    void observe(wlr_output *handle, std::string_view connector, std::string_view identity,
                 bool connected, const char *disabled_reason);
    const Output *enabled(wlr_output *handle, bool usable);
    std::expected<void, Diagnostic> apply(const Config &config, bool project_geometry = true);
    // Adaptive-sync changes ride the next buffer commit and never block.
    void sync_fullscreen(const Config &config);
    // Apply a new render.adaptive_sync mode without the output apply path.
    void set_adaptive_sync(AdaptiveSync mode);
    // A live configuration change. True when the output apply path ran and
    // output geometry may have changed; an adaptive-sync-only change does not.
    std::expected<bool, Diagnostic> apply_change(const Config &active, const Config &candidate);
    bool adaptive_sync_pending(const Output &output) const noexcept;
    // Runs outside the frame handler after a deferred change lands or fails.
    void on_adaptive_sync_changed(std::function<void()> notify) { changed_ = std::move(notify); }
    void set_primary();
    void refresh();
    const auto &outputs() const noexcept { return outputs_; }
    const Output *primary() const noexcept { return primary_; }
    wlr_output *admission_preference(const Config &config) const noexcept;

  private:
    Output *connected_output(wlr_output *handle) noexcept;
    void request_adaptive_sync(Output &output, bool enabled);
    bool commit_adaptive_sync(Output &output);
    void defer(wl_event_source *&source, int delay_ms);
    static void adaptive_sync_done(void *data, wlr_output *handle, bool applied) noexcept;
    static int release_adaptive_sync(void *data) noexcept;
    static void settle_adaptive_sync(void *data) noexcept;

    DrmOutputControl &drm_;
    Desktop &desktop_;
    std::map<std::string, Output, std::less<>> outputs_;
    const Output *primary_ = nullptr;
    bool configured_primary_ = false;
    AdaptiveSync adaptive_sync_ = AdaptiveSync::off;
    std::function<void()> changed_;
    wl_event_source *release_ = nullptr;
    wl_event_source *settle_ = nullptr;
};

} // namespace seaside
#endif
