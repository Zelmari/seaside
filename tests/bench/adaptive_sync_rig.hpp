#ifndef SEASIDE_ADAPTIVE_SYNC_RIG_HPP
#define SEASIDE_ADAPTIVE_SYNC_RIG_HPP

#include "desktop.hpp"
#include "output_config.hpp"
#include "server.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>

struct part3_output;

namespace seaside::bench {

// Output commits as the kernel would see them. The headless backend has no
// adaptive sync, so the linker wrap models a capable display around it.
struct CommitCounters {
    std::uint64_t commits = 0;
    std::uint64_t bufferless = 0;
    std::uint64_t sync_on_buffer = 0;
    std::uint64_t sync_bufferless = 0;
    std::uint64_t sync_rejected = 0;
    std::uint64_t sync_tearing = 0;
    std::uint64_t tearing = 0;
};

CommitCounters &commit_counters() noexcept;
// Reject every commit that changes adaptive sync, with or without a buffer.
void reject_adaptive_sync(bool reject) noexcept;
// Reject only buffer commits that carry an adaptive-sync change.
void reject_adaptive_sync_on_buffer(bool reject) noexcept;
// Report the headless output as DRM so the scene considers tearing flips.
void model_drm_output(bool drm) noexcept;

// A DRM control that reads and writes the real headless wlr_output. A
// standalone adaptive-sync change is a commit without a buffer, as on KMS.
struct RigDrm final : DrmOutputControl {
    DrmOutputDescription describe_output(wlr_output &output) const override;
    bool output_status(wlr_output &output, DrmOutputStatus &status) override;
    bool select_mode(wlr_output &output, DrmOutputSettings &settings) const override;
    bool check_settings(wlr_output &output, const DrmOutputSettings &settings) const override;
    bool apply_settings(wlr_output &output, const DrmOutputSettings &settings) override;
    void set_direct_scanout(wlr_output &, bool) override {}
    void reject_unrestorable(wlr_output &) override {}
    void reconcile_cursor() override {}

    std::uint64_t standalone_applies = 0;
    // Fail every output commit, as a transaction that cannot be applied.
    bool fail_apply = false;
    int x = 0, y = 0;
};

struct RigClient;

// One headless output, a production Desktop, Scene and OutputConfig, and
// two real xdg-shell clients: a game and a second ordinary window.
class AdaptiveSyncRig {
  public:
    AdaptiveSyncRig();
    ~AdaptiveSyncRig();
    AdaptiveSyncRig(const AdaptiveSyncRig &) = delete;
    AdaptiveSyncRig &operator=(const AdaptiveSyncRig &) = delete;

    bool start(AdaptiveSync mode);
    // Runs the compositor and both clients for at least the given time.
    bool pump(std::chrono::milliseconds duration);
    template <class Predicate>
    bool wait(Predicate ready, std::chrono::milliseconds limit = std::chrono::seconds(3)) {
        const auto deadline = std::chrono::steady_clock::now() + limit;
        while (!ready()) {
            if (std::chrono::steady_clock::now() >= deadline || !pump(std::chrono::milliseconds(1)))
                return false;
        }
        return true;
    }

    bool set_game_fullscreen(bool fullscreen);
    // Ask for asynchronous presentation on the game, as a vsync-off game does.
    bool request_game_tearing();
    // Damage the game so the scene composes or scans out a new frame.
    bool repaint_game();
    bool focus_game(bool game);
    bool has_fullscreen() const;
    bool adaptive_sync_applied();
    const OutputConfig::Output &output() const;

    Config &config() noexcept { return config_; }
    OutputConfig &outputs() noexcept { return *outputs_; }
    Desktop &desktop() noexcept { return *desktop_; }
    Scene &scene() noexcept { return *scene_; }
    RigDrm &drm() noexcept { return drm_; }
    wlr_output *handle() const noexcept;
    std::uint64_t projections = 0;
    std::uint64_t sync_calls = 0;

  private:
    bool open(RigClient &client, WindowId &id);
    void publish();

    std::unique_ptr<Server> server_;
    std::unique_ptr<Scene> scene_;
    std::unique_ptr<Desktop> desktop_;
    RigDrm drm_;
    std::unique_ptr<OutputConfig> outputs_;
    std::unique_ptr<part3_output, void (*)(part3_output *)> output_;
    std::unique_ptr<RigClient> game_, other_;
    Config config_;
    WindowId game_id_ = 0, other_id_ = 0;
};

} // namespace seaside::bench
#endif
