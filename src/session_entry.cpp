#include "automation.hpp"
#include "background_effect.hpp"
#include "build_info.hpp"
#include "cursor_theme.hpp"
#include "file_limit.hpp"
#include "gamepad_activity.hpp"
#include "idle_policy.hpp"
#include "idle_power.hpp"
#include "ipc_protocol.hpp"
#include "lock_policy.hpp"
#include "media_playback.hpp"
#include "output_capture.hpp"
#include "palette.hpp"
#include "render_assets.hpp"
#include "satellite.hpp"
#include "scene.hpp"
#include "selection_keeper.hpp"
#include "server.hpp"
#include "service_retry.hpp"
#include "session_activation.hpp"
#include "session_browser.hpp"
#include "session_commands.hpp"
#include "session_control.hpp"
#include "session_environment.hpp"
#include "session_idle.hpp"
#include "session_lock.hpp"
#include "session_portal.hpp"
#include "session_preferences.hpp"
#include "session_services.hpp"
#include "session_systemd.hpp"
#include "storage_fd.hpp"
#include "trace.hpp"
#include "tty_drm.hpp"
#include "tty_input.hpp"
#include "window_list.hpp"
#include "wlroots_bridge.hpp"
#include "work_queue.hpp"
#include "workspace_launch.hpp"
#include "workspace_list.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cinttypes>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-server-core.h>
#include <xkbcommon/xkbcommon-keysyms.h>

namespace {
using namespace std::chrono_literals;
using seaside::Action;
using seaside::ActionKind;
using seaside::DesktopActionError;
using seaside::IpcError;
using seaside::IpcJson;
using seaside::IpcResult;
using seaside::LiveConfig;
using seaside::ServiceFailure;
using seaside::ServiceReport;
using seaside::StartupService;

seaside_tearing_mode scene_tearing_mode(seaside::TearingMode mode) noexcept {
    switch (mode) {
    case seaside::TearingMode::off:
        return SEASIDE_TEARING_OFF;
    case seaside::TearingMode::always:
        return SEASIDE_TEARING_ALWAYS;
    case seaside::TearingMode::client:
        break;
    }
    return SEASIDE_TEARING_CLIENT;
}

constexpr auto appearance_timeout = 5s;
constexpr auto probe_timeout = 10s;

std::optional<seaside::LoadedConfig> read_recovery(const seaside::ConfigStore &store,
                                                   const seaside::ConfigPaths &paths,
                                                   const seaside::Diagnostic &error) {
    auto recovery = store.read(paths.recovery, true);
    if (!recovery || !*recovery) {
        return std::nullopt;
    }
    auto candidate = seaside::parse_config(**recovery, paths.recovery.string());
    if (!candidate) {
        return std::nullopt;
    }
    return seaside::LoadedConfig{std::move(*candidate), std::move(**recovery),
                                 seaside::ConfigSource::recovery, error};
}

seaside::LoadedConfig startup_defaults(seaside::Diagnostic error) {
    return {seaside::default_config(), std::string(seaside::default_template()),
            seaside::ConfigSource::defaults, std::move(error)};
}

// What the configuration worker prepares: the decoded wallpaper and, when
// it is needed, its colors.
struct PreparedConfig {
    seaside::Wallpaper wallpaper;
    bool has_palette = false;
    std::shared_ptr<const seaside::Palette> palette;
};

struct Outcome {
    const char *failure_stage = nullptr;
    bool cleanup_failed = false;
};

class Session : public seaside::TtyInputObserver, public seaside::TtyDrmObserver {
  public:
    Session(seaside::Server &server, seaside::Scene &scene, seaside::TtyDrm &drm,
            std::string_view socket, const seaside::ConfigPaths &paths)
        : server_(server), scene_(scene), drm_(drm), socket_(socket),
          loop_(wl_display_get_event_loop(server.display())), paths_(paths),
          desktop_(scene, seaside::default_config()), outputs_(drm, desktop_),
          control_(scene, desktop_, outputs_), power_(loop_, [this] {
              ipc_->event("settings.effective_changed",
                          {{"setting", "power.profile"}, {"status", power_status()}});
          }) {
        desktop_.enable_frame_paced_resize();
    }

    ~Session() noexcept {
        desktop_.on_failure({});
        scene_.set_failure_handler(nullptr, nullptr);
        scene_.set_frame_observer(nullptr, nullptr);
        drm_.set_observer(nullptr);
    }

    bool configure(seaside::LoadedConfig config, const seaside::ConfigStore &store,
                   seaside::Wallpaper wallpaper, std::string_view runtime) {
        wayland_socket_path_ = std::string(runtime) + "/" + std::string(socket_);
        const char *cache = std::getenv("XDG_CACHE_HOME");
        colors_directory_ = cache && cache[0] == '/'
                                ? std::string(cache) + "/seaside/colors"
                                : std::string(std::getenv("HOME")) + "/.cache/seaside/colors";
        auto trace = seaside::Trace::create(loop_, paths_.recovery.parent_path());
        if (!trace) {
            std::fprintf(stderr, "seaside: trace setup: %s\n", trace.error().c_str());
            return false;
        }
        trace_ = std::move(*trace);
        idle_ = seaside::IdlePower::create(
            loop_, server_.display(),
            [this](wlr_output *output, bool on) {
                if (!drm_.set_output_power(output, on)) {
                    return false;
                }
                // Displays change one after the other. Publish them together.
                publish_.set_soon();
                return true;
            },
            [this](wlr_surface *surface) { return scene_.visible_output(surface); },
            [this](wlr_output *output) { return keeps_awake(output); });
        if (!idle_) {
            return false;
        }
        idle_->set_seat(input_->seat());
        selections_ = seaside::SelectionKeeper::create(loop_, input_->seat(),
                                                       selection_options(config.config));
        if (!selections_) {
            return false;
        }
        auto capture = seaside::OutputCapture::create(server_.display());
        if (!capture) {
            return false;
        }
        capture_.emplace(std::move(*capture));
        control_.set_sandboxes(capture_->sandboxes());
        if (!scene_.enable_window_capture(server_.allocator(), server_.renderer(),
                                          capture_->copy_manager())) {
            return false;
        }
        use_cursor(config.config.cursor);
        if (!drm_.enable_pending(server_.allocator(), server_.renderer(),
                                 outputs_.admission_preference(config.config))) {
            return false;
        }
        if (auto applied = outputs_.apply(config.config, false); !applied) {
            auto diagnostic = config.diagnostic.value_or(std::move(applied.error()));
            if (diagnostic.path.empty()) {
                diagnostic.path = paths_.user.string();
            }
            std::optional<seaside::LoadedConfig> recovered;
            if (config.source == seaside::ConfigSource::user) {
                recovered = read_recovery(store, paths_, diagnostic);
            }
            if (recovered) {
                auto decoded = seaside::decode_wallpaper(recovered->config.wallpaper.path);
                if (decoded && outputs_.apply(recovered->config, false)) {
                    config = std::move(*recovered);
                    wallpaper = std::move(*decoded);
                } else {
                    recovered.reset();
                }
            }
            if (!recovered) {
                config = startup_defaults(std::move(diagnostic));
                wallpaper = {};
                if (!outputs_.apply(config.config, false)) {
                    return false;
                }
            }
        }
        autostart_.emplace(loop_, config.config.autostart.commands,
                           [this](const std::string &command) {
                               if (!ending()) {
                                   launch(command);
                               }
                           });
        remember_adaptive_sync(config.config.render.adaptive_sync);
        desktop_.apply_config(config.config);
        use_cursor(config.config.cursor); // Recovery may have replaced the config.
        input_->set_sensitivity(config.config.input.mouse.sensitivity);
        input_->set_inverse_scroll(config.config.input.mouse.scroll_direction ==
                                   seaside::ScrollDirection::inverse);
        input_->set_auto_center_on_lock(config.config.input.mouse.auto_center_on_lock);
        selections_->set_options(selection_options(config.config)); // After any recovery.
        attaching_startup_ = false;
        const auto attach = [this](const seaside::OutputConfig::Output &output) {
            const auto &state = output.status;
            return attach_desktop_output(output, {state.settings.x, state.settings.y,
                                                  state.logical_width, state.logical_height});
        };
        const auto *primary = outputs_.primary();
        if (primary && !attach(*primary)) {
            return false;
        }
        for (const auto &[id, output] : outputs_.outputs()) {
            if (output.enabled && &output != primary && !attach(output)) {
                return false;
            }
        }
        outputs_.set_primary();

        if (config.config.colors.enabled) {
            palette_ = std::make_shared<const seaside::Palette>(
                seaside::wallpaper_palette(wallpaper.get()));
            desktop_.set_palette(palette_);
        }
        auto image = scene_.prepare_wallpaper(std::move(wallpaper));
        if (!image) {
            std::fputs("seaside: could not prepare startup wallpaper buffer\n", stderr);
            return false;
        }
        scene_.set_wallpaper(std::move(*image));
        auto live = LiveConfig::create(
            loop_, store, paths_, std::move(config),
            [path = paths_.user.string()](const seaside::Config &candidate,
                                          const seaside::Config &active)
                -> std::expected<LiveConfig::Prepared, seaside::Diagnostic> {
                const bool wallpaper = candidate.wallpaper != active.wallpaper;
                const bool colors =
                    candidate.colors.enabled && (wallpaper || !active.colors.enabled);
                if (!wallpaper && !colors) {
                    return LiveConfig::Prepared{};
                }
                auto image = seaside::decode_wallpaper(candidate.wallpaper.path);
                if (!image) {
                    auto error = std::move(image.error());
                    error.message += " (" + error.path + ")";
                    error.path = path;
                    return std::unexpected(std::move(error));
                }
                auto prepared = std::make_shared<PreparedConfig>();
                if (colors) {
                    prepared->has_palette = true;
                    prepared->palette = std::make_shared<const seaside::Palette>(
                        seaside::wallpaper_palette(image->get()));
                }
                prepared->wallpaper = *std::move(image);
                return prepared;
            },
            [this](const seaside::Config &active, const seaside::Config &candidate,
                   const LiveConfig::Prepared &prepared) {
                return apply_config(active, candidate, prepared);
            },
            [this](LiveConfig::Change change, const LiveConfig::Prepared &prepared) {
                config_changed(change, prepared);
            });
        if (!live) {
            std::fprintf(stderr, "seaside: configuration watch: %s\n", live.error().c_str());
            return false;
        }
        config_ = std::move(*live);
        // Too slow to offer to every bar without a graphics card.
        const char *renderer = seaside_wlr_renderer_name(server_.renderer());
        if (renderer && renderer == std::string_view("gles2")) {
            background_effect_ = seaside::BackgroundEffect::create(server_.display());
            if (!background_effect_) {
                return false;
            }
        }
        apply_render_policy();
        apply_idle_timeout();
        apply_service_preferences();
        auto ipc = seaside::IpcServer::create(
            loop_, socket_,
            [this](std::string_view method, const IpcJson &params) {
                return request(method, params);
            },
            [this] { stop_requested(); },
            [this](std::string_view method, const IpcJson &params,
                   seaside::IpcServer::Completion done) -> std::optional<IpcResult> {
                if (!ready_ || stopping_ || ipc_exiting_) {
                    return std::unexpected(
                        IpcError{"not_ready", "The session is not accepting actions"});
                }
                if (method == "trace.export")
                    return trace_->export_completed(std::move(done));
                if (method == "action.launch_workspace") {
                    return launch_workspace(params, std::move(done));
                }

                auto edit = method == "action.night_light_set"
                                ? seaside::SettingEdit{seaside::Setting::night_light_enabled,
                                                       params.at("enabled").get<bool>()}
                                : seaside::ipc::decode_setting_edit(params);
                if (!edit)
                    return std::unexpected(std::move(edit.error()));
                if (const auto *sync = std::get_if<seaside::AdaptiveSyncEdit>(&edit->value))
                    edit = adaptive_sync_edit(*sync);
                resolve_tearing_toggle(*edit);
                config_->edit(std::move(*edit), [this, done = std::move(done)](
                                                    LiveConfig::EditResult result) {
                    if (!result) {
                        done(std::unexpected(IpcError{std::move(result.error().code),
                                                      std::move(result.error().message)}));
                        return;
                    }
                    auto reply = seaside::ipc_action_result(*result);
                    reply["revision"] = config_->revision();
                    done(std::move(reply));
                });
                return std::nullopt;
            });
        if (!ipc) {
            std::fprintf(stderr, "seaside: control socket: %s\n", ipc.error().c_str());
            return false;
        }
        ipc_ = std::move(*ipc);
        control_.set_renderer(seaside_wlr_renderer_name(server_.renderer()));
        auto satellite = seaside::Satellite::reserve(loop_, socket_, runtime);
        if (satellite) {
            satellite_ = std::move(*satellite);
            satellite_->set_cursor(cursor_.theme, cursor_.size);
        } else {
            std::fprintf(stderr, "seaside: could not reserve an X11 display: %s\n",
                         std::strerror(satellite.error()));
        }
        scene_.set_xwayland(
            [](void *data, pid_t pid) {
                const auto &satellite = static_cast<decltype(this)>(data)->satellite_;
                return satellite && satellite->is_peer(pid);
            },
            this);
        automation_.emplace(
            server_.display(), desktop_, scene_,
            [this](pid_t pid) { return satellite_ && satellite_->is_peer(pid); }, input_);
        ipc_->on_automation(
            [this](int owner, std::string_view method, const IpcJson &params) -> IpcResult {
                if (!ready_ || stopping_ || ipc_exiting_ || !automation_) {
                    return std::unexpected(
                        IpcError{"not_ready", "The session is not accepting automation actions"});
                }
                return automation_->request(owner, method, params);
            },
            [this](int owner) {
                if (automation_) {
                    automation_->disconnect(owner);
                }
            });
        commands_.emplace(loop_, socket_, ipc_->path(),
                          satellite_ ? satellite_->display_name() : std::string_view{},
                          satellite_ ? satellite_->authority_path() : std::string_view{});
        commands_->set_cursor(cursor_.theme, cursor_.size);
        clipboard_history_.emplace(loop_, *commands_, "exec seaside-clipboard watch");
        browser_store_ = store;
        applications_status_ = seaside::apply_default_applications(
            browser_store_, browser_mimeapps(), config_->transaction().active().applications);
        log_applications_status();
        if (auto queue = seaside::WorkQueue::create(loop_, {.workers = 1, .max_tasks = 2}); queue)
            browser_queue_ = std::move(*queue);
        if (auto queue = seaside::WorkQueue::create(loop_, {.workers = 1, .max_tasks = 4}); queue)
            colors_queue_ = std::move(*queue);
        publish_colors();
        outputs_.on_adaptive_sync_changed([this] { publish(); });
        const auto accepts_requests = [this] { return ready_ && !ending() && !locked(); };
        window_list_ = seaside::WindowList::create(server_.display(), desktop_, accepts_requests);
        workspace_list_ =
            seaside::WorkspaceList::create(server_.display(), desktop_, accepts_requests);
        lock_ = seaside::SessionLock::create(
            server_.display(), scene_, *input_, desktop_,
            {.available = [this] { return ready_ && !ending(); },
             .others_dark = [this] { return drm_.darken_unused(); },
             .blank =
                 [this](wlr_output *output) {
                     const bool dark = drm_.set_output_power(output, false);
                     if (dark && !drm_.set_output_power(output, true)) {
                         idle_->left_off(output);
                     }
                     return dark;
                 },
             .pointer =
                 [this] {
                     std::pair position{0.0, 0.0};
                     (void)drm_.cursor_position(position.first, position.second);
                     return position;
                 },
             .changed = [this](bool locked) { lock_changed(locked); },
             .status_changed = [this] { report_lock(); }});
        if (!window_list_ || !workspace_list_ || !lock_) {
            return false;
        }
        desktop_.on_metadata([this](seaside::WindowId id) {
            window_list_->update_metadata(id);
            // An app ID can name a game.
            idle_->visibility_changed();
            if (ipc_ && !stopping_ && !locked()) {
                control_.publish_metadata(*ipc_, id);
            }
        });
        desktop_.on_projection([this] {
            window_list_->sync();
            workspace_list_->sync();
            if (automation_) {
                automation_->projection_changed();
            }
            idle_->visibility_changed();
            publish();
        });
        desktop_.on_failure([this] { update_.set_soon(); });
        scene_.set_failure_handler(
            [](void *self) { static_cast<Session *>(self)->update_.set_soon(); }, this);
        desktop_.on_attention([this](seaside::WindowId window, seaside::WorkspaceId workspace) {
            attention(window, workspace);
        });
        if (const auto &diagnostic = config_->transaction().diagnostic()) {
            show_config_error(*diagnostic);
        }
        publish();
        return true;
    }

    void observe(seaside::TtyInput *input) noexcept {
        input_ = input;
        desktop_.set_input(input);
        drm_.set_observer(this);
        // Without a monitor, nothing else reports that the session can start.
        update_.set_soon();
    }

    Outcome shut_down() noexcept {
        stopping_ = true;
        automation_.reset();
        update_.clear();
        appearance_deadline_.clear();
        publish_.clear();
        autostart_->cancel();
        portal_retry_.stop();
        pipewire_retry_.stop();
        update_clipboard_history(false);
        browser_queue_.reset();
        colors_queue_.reset();
        scene_.set_frame_observer(nullptr, nullptr);
        idle_->set_active(false);
        portal_.reset();
        systemd_.reset();
        pipewire_.reset();
        media_.reset();
        idle_bus_.reset();
        gamepads_.reset();
        power_.stop();
        if (activation_) {
            // Waiting for the private units also dispatches the Wayland loop.
            // Read-only IPC and already registered callbacks still use the
            // session configuration, diagnostics and X11 reservation here.
            outcome_.cleanup_failed = !activation_->stop();
            activation_.reset();
        }
        settings_.reset();
        // End the bridge and its Xwayland process before closing their Wayland connection.
        satellite_.reset();
        // Disconnect Wayland clients while the seat and surface owners still exist.
        // Destroying the seat first would send data-control device events to
        // clients whose session is already ending.
        wl_display_destroy_clients(server_.display());
        lock_.reset();
        drm_.set_observer(nullptr);
        desktop_.set_input(nullptr);
        commands_->reap();
        ipc_.reset();
        config_.reset();
        trace_.reset();
        if (!clean_exit_ && !ready_ && !outcome_.failure_stage) {
            outcome_.failure_stage = "interrupted-before-ready";
        }
        return outcome_;
    }

    void input_failed() noexcept override { update_.set_soon(); }

    void input_activity(bool) noexcept override {
        if (!idle_ || stopping_ || ipc_exiting_) {
            return;
        }
        idle_->activity();
    }

    static void record_frame(void *data, wlr_output *output,
                             const seaside_scene_frame_observation *observation) noexcept {
        auto &session = *static_cast<Session *>(data);
        if (!session.trace_->running()) {
            session.scene_.set_frame_observer(nullptr, nullptr);
            return;
        }
        try {
            for (const auto &[id, display] : session.outputs_.outputs()) {
                if (display.handle != output) {
                    continue;
                }
                session.trace_->record(
                    {{"event", observation->event},
                     {"output_id", display.id},
                     {"commit_seq", observation->succeeded || observation->commit_seq
                                        ? IpcJson(observation->commit_seq)
                                        : IpcJson(nullptr)},
                     {"succeeded", observation->succeeded},
                     {"presentation_mode", observation->presentation_mode
                                               ? IpcJson(observation->presentation_mode)
                                               : IpcJson(nullptr)},
                     {"tearing", observation->tearing},
                     {"reused", observation->reused},
                     {"presentation_ns", observation->presentation_ns
                                             ? IpcJson(std::to_string(observation->presentation_ns))
                                             : IpcJson(nullptr)}});
                return;
            }
        } catch (...) {
        }
        session.trace_->drop_sample();
    }

    void motion(seaside_pointer_motion kind, double x, double y) noexcept override {
        if (!stopping_ && !ipc_exiting_) {
            drm_.move(kind, x, y);
            track_cursor_motion();
        }
    }

    bool place_pointer(double x, double y) noexcept override {
        if (stopping_ || ipc_exiting_ || !drm_.place_cursor(x, y)) {
            return false;
        }
        track_cursor_motion();
        return true;
    }

    void track_cursor_motion() noexcept {
        if (!ready_) {
            update_.set_soon(); // The pointer may now be on a monitor that shows it.
        }
        if (capture_) {
            capture_->cursor_changed();
        }
        double x, y;
        if (drm_.cursor_position(x, y)) {
            desktop_.motion(x, y);
            scene_.capture_pointer(x, y);
        }
    }

    bool pointer_target(seaside::TtyPointerTarget &target) noexcept override {
        double x, y;
        if (stopping_ || !drm_.cursor_position(x, y)) {
            return false;
        }
        scene_.move_drag_icon(static_cast<int>(x), static_cast<int>(y));
        return pointer_target_at(x, y, target);
    }

    bool pointer_target_at(double x, double y,
                           seaside::TtyPointerTarget &target) noexcept override {
        seaside_scene_target hit{.surface = target.surface,
                                 .id = 0,
                                 .sx = 0,
                                 .sy = 0,
                                 .below_layers = target.below_layers};
        if (!scene_.window_at(x, y, hit)) {
            return false;
        }
        target = {hit.surface, hit.sx, hit.sy, hit.id, x, y};
        return true;
    }

    bool pointer_position(double &x, double &y) noexcept override {
        return !stopping_ && drm_.cursor_position(x, y);
    }

    bool pointer_content(wlr_surface *surface, seaside_pointer_content &content) noexcept override {
        return scene_.pointer_content(surface, content);
    }

    bool pointer_button(std::uint64_t window, std::uint32_t button, bool pressed,
                        std::uint8_t mods) noexcept override {
        double x, y;
        return ready_ && !stopping_ && !ipc_exiting_ && drm_.cursor_position(x, y) &&
               desktop_.button(window, button, pressed, mods, x, y);
    }

    bool pointer_absolute_delta(double x, double y, double &dx, double &dy) noexcept override {
        return drm_.absolute_delta(x, y, dx, dy);
    }

    void pointer_locked(bool locked) noexcept override {
        drm_.set_cursor_visible(!locked);
        cursor_changed();
    }

    void pointer_constraint_changed() noexcept override {
        if (automation_) {
            automation_->projection_changed();
        }
    }

    void cursor_changed() noexcept {
        if (capture_) {
            capture_->cursor_changed();
        }
        double x, y;
        if (drm_.cursor_position(x, y)) {
            scene_.capture_pointer(x, y);
        }
    }

    void cursor_shape(const char *shape) noexcept override {
        if (!stopping_ && drm_.set_cursor_shape(shape)) {
            cursor_changed();
        }
    }

    void cursor_surface(wlr_surface *surface, std::int32_t x, std::int32_t y) noexcept override {
        if (!stopping_ && drm_.set_cursor_surface(surface, x, y)) {
            cursor_changed();
        }
    }

    void cursor_presented(wlr_output *output, const timespec *when) noexcept override {
        if (!stopping_ && input_) {
            input_->cursor_presented(output, when);
        }
    }

    void pointer_cancelled() noexcept override {
        if (!stopping_) {
            desktop_.cancel_drag();
        }
    }

    void drag_icon(wlr_drag_icon *icon) noexcept override { scene_.set_drag_icon(icon); }

    void input_popup(wlr_input_popup_surface_v2 *popup, wlr_surface *focus,
                     const wlr_box *cursor) noexcept override {
        scene_.set_input_popup(popup, focus, cursor);
    }

    void modifiers_changed(std::uint8_t modifiers) noexcept override {
        desktop_.modifiers_changed(modifiers);
    }

    bool shortcut_pressed(uint8_t mods, uint32_t keysym) noexcept override {
        if (stopping_ || ipc_exiting_) {
            return false;
        }
        if (switch_console(keysym)) {
            return true;
        }
        if (!ready_) {
            return false;
        }
        const auto &bindings = config_->transaction().active().keybinds;
        const auto action = bindings.find({mods, seaside::ChordKind::keyboard, keysym});
        if (action == bindings.end()) {
            return false;
        }
        (void)act(action->second, mods);
        return true;
    }

    bool locked_shortcut_pressed(uint32_t keysym) noexcept override {
        return !ending() && switch_console(keysym);
    }

  private:
    bool ending() const noexcept { return stopping_ || ipc_exiting_; }

    bool switch_console(uint32_t keysym) noexcept {
        if (keysym < XKB_KEY_XF86Switch_VT_1 || keysym > XKB_KEY_XF86Switch_VT_12) {
            return false;
        }
        desktop_.cancel_drag();
        if (!drm_.change_vt(keysym - XKB_KEY_XF86Switch_VT_1 + 1)) {
            std::fprintf(stderr, "seaside: VT switch rejected\n");
        }
        return true;
    }

    // True as soon as the desktop is hidden. lock_status() says so only once
    // every monitor has shown it.
    bool locked() const noexcept { return lock_ && lock_->active(); }

    IpcJson lock_status() const {
        const auto status = lock_ ? lock_->status() : seaside::SessionLock::Status{};
        return {{"locked", status.locked}, {"lock_screen", status.lock_screen}};
    }

    void lock_changed(bool locked) {
        ipc_->set_locked(locked);
        window_list_->set_paused(locked);
        if (locked) {
            automation_->release_all();
            capture_->drop_pending();
        }
        idle_->visibility_changed();
    }

    void report_lock() {
        ipc_->event("session.lock_changed", lock_status());
        // The windows may have changed while nothing was sent about them.
        publish();
    }

    std::expected<bool, DesktopActionError>
    act(const Action &action, std::uint8_t modifiers = 0,
        std::optional<seaside::WindowId> window = {}) noexcept {
        if (locked() && !seaside::action_works_while_locked(action.kind)) {
            return std::unexpected(DesktopActionError::locked);
        }
        switch (action.kind) {
        case ActionKind::media_play_pause:
            if (media_)
                media_->invoke(seaside::PlaybackAction::play_pause);
            return true;
        case ActionKind::media_previous:
            if (media_)
                media_->invoke(seaside::PlaybackAction::previous);
            return true;
        case ActionKind::media_next:
            if (media_)
                media_->invoke(seaside::PlaybackAction::next);
            return true;
        case ActionKind::exit:
            desktop_.finish_focus_cycle();
            stop_requested();
            return true;
        case ActionKind::exec:
            desktop_.finish_focus_cycle();
            launch(action.text);
            return true;
        case ActionKind::night_light:
            desktop_.finish_focus_cycle();
            try {
                config_->edit({seaside::Setting::night_light_enabled, action.night_light},
                              [](LiveConfig::EditResult result) {
                                  if (!result)
                                      std::fprintf(stderr, "seaside: night light: %s\n",
                                                   result.error().message.c_str());
                              });
                return true;
            } catch (...) {
                return std::unexpected(DesktopActionError::invalid_state);
            }
        case ActionKind::adaptive_sync:
            desktop_.finish_focus_cycle();
            try {
                config_->edit(adaptive_sync_edit({action.adaptive_sync}),
                              [](LiveConfig::EditResult result) {
                                  if (!result)
                                      std::fprintf(stderr, "seaside: adaptive sync: %s\n",
                                                   result.error().message.c_str());
                              });
                return true;
            } catch (...) {
                return std::unexpected(DesktopActionError::invalid_state);
            }
        default:
            return desktop_.dispatch(action, modifiers, window);
        }
    }

    void stop_requested() noexcept {
        clean_exit_ = true;
        stopping_ = true;
        server_.terminate();
    }

    IpcResult request(std::string_view method, const IpcJson &params) {
        const bool ending = ipc_exiting_ || stopping_;
        if (method == "query.version") {
            return seaside::ipc::version_info(SEASIDE_BUILD_VERSION, SEASIDE_BUILD_REVISION);
        }
        if (method == "query.window_icon") {
            return control_.window_icon(params.at("window_id").get<seaside::WindowId>());
        }
        if (method == "query.window_capture") {
            const auto id = params.at("window_id").get<seaside::WindowId>();
            const auto info = scene_.window_capture_info(id);
            if (!info)
                return std::unexpected(
                    IpcError{"not_found", "The requested window has no mapped capture source"});
            return IpcJson{{"window_id", id},
                           {"display", wayland_socket_path_},
                           {"identifier", info->identifier},
                           {"frame_id", info->frame_id},
                           {"surface_x", info->surface.x},
                           {"surface_y", info->surface.y},
                           {"surface_width", info->surface.width},
                           {"surface_height", info->surface.height},
                           {"width", info->width},
                           {"height", info->height}};
        }
        if (method == "query.colors") {
            return colors_json();
        }
        if (method.starts_with("query.")) {
            publish_before(method);
            auto last_error = last_error_;
            if (const auto &diagnostic = config_->transaction().diagnostic()) {
                last_error = seaside::ipc_diagnostic(*diagnostic);
            }
            auto result = control_.query(method, *config_, *trace_, paths_.user.string(),
                                         ending   ? "stopping"
                                         : ready_ ? "ready"
                                                  : "starting",
                                         last_error);
            if (result && method == "query.status") {
                auto &services = (*result)["integrations"] = IpcJson::object();
                for (std::size_t i = 0; i < integrations_.size(); ++i) {
                    const auto service = static_cast<StartupService>(i);
                    const auto &detail = integrations_[i];
                    auto &status = services[seaside::startup_service_name(service)];
                    if (const auto dependency = blocked_by(service)) {
                        status = {{"state", "unavailable"},
                                  {"reason", "dependency-unavailable"},
                                  {"dependency", seaside::startup_service_name(*dependency)}};
                    } else if (!detail) {
                        status = {{"state", "checking"}};
                    } else if (detail->failure == ServiceFailure::none) {
                        status = {{"state", "available"}};
                    } else {
                        status = {{"state", "unavailable"},
                                  {"reason", seaside::service_result_name(detail->failure)},
                                  {"native_error", detail->native_error}};
                    }
                }
                append_preferences_status(*result);
                result->update(lock_status());
            }
            if (result && method == "query.settings") {
                (*result)["power"] = power_status();
                (*result)["cursor"] = cursor_status();
                (*result)["applications"] = applications_status_json();
            }
            return result;
        }
        if (method == "action.exit") {
            const bool changed = !ending;
            ipc_exiting_ = true;
            return seaside::ipc_action_result(changed);
        }
        if (!ready_ || ending) {
            return std::unexpected(IpcError{"not_ready", "The session is not accepting actions"});
        }
        if (method == "trace.start") {
            auto response = trace_->start();
            if (response) {
                scene_.set_frame_observer(record_frame, this);
            }
            return response;
        }
        if (method == "trace.stop") {
            scene_.set_frame_observer(nullptr, nullptr);
            return trace_->stop();
        }
        if (method == "action.window_focus") {
            return seaside::desktop_action_result(
                desktop_.focus_window(params.at("window_id").get<seaside::WindowId>()));
        }
        if (method == "action.window_move_background") {
            // The number counts on the window's own monitor unless output_id names one.
            const auto window = params.at("window_id").get<seaside::WindowId>();
            const auto output = params.contains("output_id")
                                    ? std::optional<std::string>(params.at("output_id"))
                                    : desktop_.windows().window_output(window).transform(
                                          [](std::string_view id) { return std::string(id); });
            if (!desktop_.windows().state().window(window)) {
                return seaside::desktop_action_result(
                    std::unexpected(seaside::DesktopActionError::not_found));
            }
            const auto workspace =
                output ? desktop_.workspace_on(
                             *output, params.at("workspace_id").get<seaside::WorkspaceId>())
                       : std::nullopt;
            if (!workspace) {
                return seaside::desktop_action_result(
                    std::unexpected(output ? seaside::DesktopActionError::not_found
                                           : seaside::DesktopActionError::invalid_state));
            }
            return seaside::desktop_action_result(
                desktop_.move_background_window(window, *workspace));
        }
        const auto decoded = seaside::decode_ipc_action(method, params);
        return seaside::desktop_action_result(act(decoded.action, 0, decoded.window));
    }

    std::expected<void, seaside::Diagnostic> apply_config(const seaside::Config &active,
                                                          const seaside::Config &candidate,
                                                          const LiveConfig::Prepared &prepared) {
        auto reject = [this](seaside::Diagnostic error) {
            if (error.path.empty()) {
                error.path = paths_.user.string();
            }
            return std::unexpected(std::move(error));
        };
        std::optional<seaside::SceneImage> wallpaper;
        if (candidate.wallpaper != active.wallpaper) {
            auto pending = scene_.prepare_wallpaper(
                std::static_pointer_cast<const PreparedConfig>(prepared)->wallpaper);
            if (!pending) {
                return reject(
                    {{}, 0, 0, "wallpaper.path", "Could not allocate the wallpaper buffer"});
            }
            wallpaper = std::move(*pending);
        }
        applying_config_ = true;
        try {
            const auto applied = outputs_.apply_change(active, candidate);
            applying_config_ = false;
            if (!applied) {
                return reject(applied.error());
            }
            if (*applied) {
                reposition_capture();
                input_->refresh_pointer();
            }
        } catch (...) {
            applying_config_ = false;
            throw;
        }
        if (wallpaper) {
            scene_.set_wallpaper(std::move(*wallpaper));
        }
        input_->set_sensitivity(candidate.input.mouse.sensitivity);
        input_->set_inverse_scroll(candidate.input.mouse.scroll_direction ==
                                   seaside::ScrollDirection::inverse);
        input_->set_auto_center_on_lock(candidate.input.mouse.auto_center_on_lock);
        selections_->set_options(selection_options(candidate));
        return {};
    }

    static seaside::SelectionKeeperOptions selection_options(const seaside::Config &config) {
        return {.clipboard = config.clipboard.persist,
                .primary = config.clipboard.persist_primary,
                .max_bytes = static_cast<std::size_t>(config.clipboard.persist_max_mb) << 20};
    }

    void show_config_error(const seaside::Diagnostic &diagnostic) {
        std::fprintf(stderr, "seaside configuration: %s:%u:%u %s %s\n", diagnostic.path.c_str(),
                     diagnostic.line, diagnostic.column, diagnostic.field.c_str(),
                     diagnostic.message.c_str());
        scene_.set_config_error(diagnostic);
        ipc_->event("config.error",
                    {{"path", diagnostic.path},
                     {"message", diagnostic.message},
                     {"line", diagnostic.line ? IpcJson(diagnostic.line) : IpcJson(nullptr)}});
        config_error_visible_ = true;
    }

    // Toggling from off returns to the mode last in use this session.
    void resolve_tearing_toggle(seaside::SettingEdit &edit) const {
        const auto *value = std::get_if<std::string>(&edit.value);
        if (edit.setting == seaside::Setting::tearing && value && *value == "toggle") {
            edit.value = std::string(seaside::tearing_mode_name(seaside::toggle_tearing_mode(
                config_->transaction().active().render.tearing, last_tearing_on_)));
        }
    }

    void apply_render_policy() {
        const auto &transaction = config_->transaction();
        const auto &config = transaction.active();
        if (config.render.tearing != seaside::TearingMode::off) {
            last_tearing_on_ = config.render.tearing;
        }
        scene_.set_render_policy(config.render.direct_scanout,
                                 scene_tearing_mode(config.render.tearing),
                                 config.night_light.enabled, config.night_light.temperature_kelvin);
        const auto &blur = config.render.blur;
        scene_.set_blur(blur.enabled, blur.strength, blur.passes);
        if (background_effect_) {
            background_effect_->set_blur(blur.enabled && blur.strength > 0);
        }
    }

    void remember_adaptive_sync(seaside::AdaptiveSync mode) noexcept {
        if (mode != seaside::AdaptiveSync::off) {
            adaptive_sync_restore_ = mode;
        }
    }

    // A toggle turns back on the last accepted mode that was not off.
    seaside::SettingEdit adaptive_sync_edit(seaside::AdaptiveSyncEdit edit) noexcept {
        edit.restore = adaptive_sync_restore_;
        return {seaside::Setting::adaptive_sync, edit};
    }

    void apply_idle_timeout() {
        const auto &idle = config_->transaction().active().idle;
        idle_->set_timeout(std::chrono::minutes(idle.display_off_after_minutes));
        if (!idle.gamepad_activity) {
            gamepads_.reset();
        } else if (!gamepads_) {
            gamepads_ = seaside::GamepadActivity::start(loop_, [this] { input_activity(false); });
            if (!gamepads_) {
                std::fputs("seaside: could not watch game controllers\n", stderr);
            }
        }
        idle_->visibility_changed();
    }

    // Whether something on this output keeps the displays on. A hidden game
    // must not keep a locked display on, so nothing here counts while locked.
    bool keeps_awake(wlr_output *output) {
        if (locked()) {
            return false;
        }
        if (desktop_.fullscreen_inhibits_idle(output)) {
            return true;
        }
        const auto &idle = config_->transaction().active().idle;
        if (idle.app_inhibitors && idle_bus_ && idle_bus_->inhibited()) {
            return true;
        }
        std::set<pid_t> playing;
        if (idle.media_keeps_awake && idle_bus_) {
            playing = idle_bus_->playing();
        }
        if (!idle.games_keep_awake && playing.empty()) {
            return false;
        }
        const seaside::IdleRules rules{.games = idle.games_keep_awake,
                                       .game_app_ids = idle.game_app_ids,
                                       .media = !playing.empty(),
                                       .playing = &playing};
        const auto bounds = desktop_.output_bounds(output);
        for (const auto id : desktop_.visible_windows(output)) {
            const auto view = desktop_.windows().view(id);
            const auto metadata = scene_.window_metadata(id);
            const seaside::IdleWindow window{
                .app_id = metadata.app_id ? metadata.app_id : "",
                .pid = playing.empty() ? 0 : scene_.window_pid(id),
                .geometry = view.geometry,
                .fullscreen = view.fullscreen,
                .floating = !view.tiled && !view.maximized,
            };
            if (seaside::window_keeps_awake(rules, window, bounds)) {
                return true;
            }
        }
        return false;
    }

    void use_cursor(const seaside::Config::Cursor &requested) {
        // An unusable theme may have been installed since.
        if (requested == cursor_requested_ && cursor_.message.empty()) {
            return;
        }
        cursor_requested_ = requested;
        const auto previous = std::exchange(
            cursor_, seaside::choose_cursor(requested.theme, requested.size, cursor_environment_));
        if (cursor_.message != previous.message) {
            log_cursor();
        }
        if (cursor_.theme == previous.theme && cursor_.size == previous.size) {
            return;
        }
        if (drm_.set_cursor_theme(cursor_.theme, cursor_.size)) {
            cursor_changed();
        }
        if (commands_) {
            commands_->set_cursor(cursor_.theme, cursor_.size);
        }
        if (satellite_) {
            satellite_->set_cursor(cursor_.theme, cursor_.size);
        }
        if (activation_) {
            activation_->set_cursor(cursor_.theme, cursor_.size);
        }
    }

    void log_cursor() const {
        if (!cursor_.message.empty()) {
            std::fprintf(stderr, "seaside: %s\n", cursor_.message.c_str());
        }
    }

    IpcJson cursor_status() const {
        const auto automatic = [](const auto &value) {
            return value ? IpcJson(*value) : IpcJson("auto");
        };
        return {{"theme",
                 {{"requested", automatic(config_->transaction().active().cursor.theme)},
                  {"effective", cursor_.theme},
                  {"source", cursor_.theme_source}}},
                {"size",
                 {{"requested", automatic(config_->transaction().active().cursor.size)},
                  {"effective", cursor_.size},
                  {"source", cursor_.size_source}}},
                {"message", cursor_.message.empty() ? IpcJson(nullptr) : IpcJson(cursor_.message)}};
    }

    seaside::SessionAppearance appearance() const {
        return {config_->transaction().active().appearance.color_scheme, cursor_.theme,
                cursor_.size};
    }

    void apply_service_preferences() noexcept {
        const auto &active = config_->transaction().active();
        if (pipewire_) {
            pipewire_->set_audio_routes(active.audio.default_output, active.audio.default_input);
        }
        if (settings_) {
            settings_->set(appearance());
        }
        power_.configure(active.power.profile);
    }

    void append_preferences_status(IpcJson &result) const {
        const auto &active = config_->transaction().active();
        const auto route = [&](bool playback, const std::optional<std::string> &requested) {
            const auto status =
                pipewire_ ? pipewire_->audio_route_status(playback) : seaside::AudioRouteStatus{};
            const char *state = !requested                      ? "auto"
                                : !status.metadata_ready        ? "checking"
                                : !status.available             ? "device-unavailable"
                                : status.effective == requested ? "applied"
                                                                : "pending";
            return IpcJson{{"requested", requested ? IpcJson(*requested) : IpcJson("auto")},
                           {"effective", status.effective ? IpcJson(*status.effective) : nullptr},
                           {"state", state}};
        };
        result["audio"] = {{"output", route(true, active.audio.default_output)},
                           {"input", route(false, active.audio.default_input)}};
        result["appearance"] = {
            {"color_scheme",
             active.appearance.color_scheme == seaside::ColorScheme::dark ? "dark" : "light"}};
        result["cursor"] = cursor_status();
        result["applications"] = applications_status_json();
        result["power"] = power_status();
    }

    std::filesystem::path browser_mimeapps() const {
        return paths_.user.parent_path().parent_path() / "seaside-mimeapps.list";
    }

    IpcJson browser_status_json() const {
        const auto &browser = applications_status_.browser;
        auto effective = IpcJson::object();
        for (std::size_t i = 0; i < seaside::browser_mime_types.size(); ++i) {
            const auto &app = browser.effective[i];
            effective[seaside::browser_mime_types[i]] = app ? IpcJson(*app) : nullptr;
        }
        return {{"requested", browser.requested},
                {"state", browser.state},
                {"effective", std::move(effective)},
                {"message", browser.message.empty() ? IpcJson(nullptr) : IpcJson(browser.message)}};
    }

    IpcJson open_with_status_json() const {
        auto result = IpcJson::object();
        for (const auto &item : applications_status_.open_with) {
            result[item.type] = {
                {"requested", item.requested},
                {"state", item.state},
                {"effective", item.effective ? IpcJson(*item.effective) : nullptr},
                {"message", item.message.empty() ? IpcJson(nullptr) : IpcJson(item.message)}};
        }
        return result;
    }

    IpcJson applications_status_json() const {
        return {{"default_browser", browser_status_json()}, {"open_with", open_with_status_json()}};
    }

    void log_applications_status() const {
        const auto &browser = applications_status_.browser;
        if (!browser.message.empty()) {
            std::fprintf(stderr, "seaside: applications.default_browser %s: %s\n",
                         browser.requested.c_str(), browser.message.c_str());
        }
        for (const auto &item : applications_status_.open_with) {
            if (!item.message.empty()) {
                std::fprintf(stderr, "seaside: applications.open_with %s %s: %s\n",
                             item.type.c_str(), item.requested.c_str(), item.message.c_str());
            }
        }
    }

    void update_applications(const seaside::Config::Applications &requested) {
        if (stopping_)
            return;
        // Keep reporting the last known handlers until the update finishes.
        seaside::DefaultApplicationsStatus pending(requested);
        pending.browser.effective = std::move(applications_status_.browser.effective);
        for (auto &item : pending.open_with) {
            const auto last = std::ranges::find(applications_status_.open_with, item.type,
                                                &seaside::FileTypeStatus::type);
            if (last != applications_status_.open_with.end())
                item.effective = std::move(last->effective);
        }
        applications_status_ = std::move(pending);
        if (browser_job_)
            browser_job_->invalidate();
        browser_job_ = std::make_shared<seaside::WorkLifetime>();
        const auto generation = ++browser_generation_;
        const auto report_error = [this] {
            const auto fail = [](auto &item) {
                item.state = "mimeapps-error";
                item.message = "Could not run the default application update";
            };
            fail(applications_status_.browser);
            std::ranges::for_each(applications_status_.open_with, fail);
            log_applications_status();
        };
        if (!browser_queue_ || !browser_queue_->set_generation(generation) ||
            !browser_queue_->submit(
                generation, browser_job_, 64 * 1024 * 1024,
                [store = browser_store_, path = browser_mimeapps(), requested,
                 job = browser_job_](std::stop_token stop) {
                    auto status = std::make_shared<seaside::DefaultApplicationsStatus>(
                        seaside::apply_default_applications(store, path, requested, [&] {
                            return !stop.stop_requested() && job->active();
                        }));
                    return seaside::WorkResult{std::move(status), 4 * seaside::max_config_bytes};
                },
                [this, report_error](seaside::WorkResult result) {
                    if (result.value) {
                        applications_status_ =
                            *std::static_pointer_cast<const seaside::DefaultApplicationsStatus>(
                                result.value);
                        log_applications_status();
                    } else {
                        report_error();
                    }
                    ipc_->event("settings.effective_changed",
                                {{"setting", "applications.default_browser"},
                                 {"status", browser_status_json()}});
                    ipc_->event("settings.effective_changed",
                                {{"setting", "applications.open_with"},
                                 {"status", open_with_status_json()}});
                })) {
            report_error();
        }
    }

    seaside::PaletteSource colors_source() const {
        const auto &active = config_->transaction().active();
        seaside::PaletteSource source;
        source.scheme = active.appearance.color_scheme;
        if (active.wallpaper.path != seaside::Config{}.wallpaper.path) {
            source.wallpaper = active.wallpaper.path;
        }
        return source;
    }

    IpcJson colors_json() const {
        IpcJson result =
            palette_ ? IpcJson::parse(seaside::palette_json_text(*palette_, colors_source()))
                     : IpcJson{{"version", 1},
                               {"wallpaper", nullptr},
                               {"scheme", nullptr},
                               {"colors", nullptr},
                               {"dark", nullptr},
                               {"light", nullptr},
                               {"extracted", IpcJson::array()}};
        result["enabled"] = palette_ != nullptr;
        result["directory"] = colors_directory_;
        return result;
    }

    // Writes the files on a worker and tells subscribers, when anything they
    // show has changed.
    void publish_colors() {
        const auto &active = config_->transaction().active();
        PublishedColors next{palette_, colors_source(), active.colors.templates};
        if (colors_published_ && colors_published_->palette == next.palette &&
            colors_published_->source.wallpaper == next.source.wallpaper &&
            colors_published_->source.scheme == next.source.scheme &&
            colors_published_->templates == next.templates) {
            return;
        }
        colors_published_ = next;
        ipc_->event("colors.changed", colors_json());
        if (!palette_ || !colors_queue_) {
            return;
        }
        const auto generation = ++colors_generation_;
        auto submitted = colors_queue_->set_generation(generation);
        if (submitted) {
            submitted = colors_queue_->submit(
                generation, colors_job_, 4 * 1024 * 1024,
                [directory = colors_directory_, next = std::move(next)](std::stop_token) {
                    for (const auto &problem : seaside::write_palette_files(
                             directory, *next.palette, next.source, next.templates)) {
                        std::fprintf(stderr, "seaside colors: %s\n", problem.c_str());
                    }
                    return seaside::WorkResult{};
                },
                [](seaside::WorkResult) {});
        }
        if (!submitted) {
            std::fputs("seaside colors: could not schedule writing the color files\n", stderr);
        }
    }

    IpcJson power_status() const {
        const auto &profile = config_->transaction().active().power.profile;
        const auto &power = power_.status();
        return {{"requested", profile ? seaside::power_profile_name(*profile) : "system"},
                {"effective", power.effective ? IpcJson(*power.effective) : nullptr},
                {"available", power.available},
                {"state", power.state}};
    }

    void config_changed(LiveConfig::Change change, const LiveConfig::Prepared &prepared) {
        const auto &transaction = config_->transaction();
        if (change == LiveConfig::Change::committed) {
            if (!transaction.active().colors.enabled) {
                palette_.reset();
            } else if (const auto *ready = static_cast<const PreparedConfig *>(prepared.get());
                       ready && ready->has_palette) {
                palette_ = ready->palette;
            }
            desktop_.set_palette(palette_);
            remember_adaptive_sync(transaction.active().render.adaptive_sync);
            apply_render_policy();
            apply_idle_timeout();
            desktop_.apply_config(transaction.active());
            use_cursor(transaction.active().cursor);
            apply_service_preferences();
            update_applications(transaction.active().applications);
            if (ready_ && !ending()) {
                update_clipboard_history(transaction.active().clipboard.history);
            }
            if (std::exchange(config_error_visible_, false)) {
                scene_.set_config_error(std::nullopt);
                ipc_->event("config.recovered", {{"source", "user"}});
            }
            ipc_->event("settings.changed", {{"revision", config_->revision()}});
            publish_colors();
            publish();
        } else if (change == LiveConfig::Change::rejected && transaction.diagnostic()) {
            show_config_error(*transaction.diagnostic());
            publish();
        } else if (change == LiveConfig::Change::persistence) {
            if (const auto &error = transaction.persistence_error()) {
                seaside::Diagnostic diagnostic{error->path.string(), 0, 0, "",
                                               error->error.message()};
                std::fprintf(stderr, "seaside recovery snapshot: %s: %s\n", diagnostic.path.c_str(),
                             diagnostic.message.c_str());
                last_error_ = seaside::ipc_diagnostic(diagnostic, "config.persistence");
            } else {
                last_error_ = nullptr;
            }
        }
    }

    void attention(seaside::WindowId window, seaside::WorkspaceId workspace) noexcept try {
        // The request changes no placement, so no projection reports the new flag.
        workspace_list_->sync();
        ipc_->event("window.attention",
                    seaside::ipc_workspace_reference(workspace, {{"window_id", window}}));
        publish();
    } catch (const std::exception &error) {
        std::fprintf(stderr, "seaside: could not publish attention event: %s\n", error.what());
    }

    void publish() noexcept try {
        if (!applying_config_ && !output_config_pending_ && ipc_ && !stopping_) {
            outputs_.sync_fullscreen(config_->transaction().active());
            outputs_.refresh();
            if (!locked()) {
                control_.publish(*ipc_);
            }
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "seaside: could not publish control state: %s\n", error.what());
    }

    // Unlike publish(), this also runs while monitors are away, such as on
    // another virtual terminal, because queries are answered then too.
    void publish_before(std::string_view query) noexcept try {
        if (ipc_ && !stopping_ && !locked()) {
            control_.publish_before(query, *ipc_);
        }
    } catch (const std::exception &error) {
        std::fprintf(stderr, "seaside: could not publish control state: %s\n", error.what());
    }

    void reposition_capture() noexcept {
        for (const auto &[id, output] : outputs_.outputs()) {
            if (!output.enabled) {
                continue;
            }
            const auto bounds = desktop_.output_bounds(output.handle);
            if (!capture_ || !capture_->position(output.handle, bounds.x, bounds.y)) {
                fail("output-capture-position");
            }
        }
    }

    void fail(const char *stage) noexcept {
        stopping_ = true;
        outcome_.failure_stage = stage;
        server_.terminate();
    }

    std::optional<IpcResult> launch_workspace(const IpcJson &params,
                                              seaside::IpcServer::Completion done) {
        const auto number = params.at("workspace_id").get<seaside::WorkspaceId>();
        const auto error = [](const char *code, std::string message) -> std::optional<IpcResult> {
            return std::unexpected(IpcError{code, std::move(message)});
        };
        // The number counts on the focused monitor unless output_id names one.
        const auto focused = desktop_.windows().focused_output();
        const std::string output = params.contains("output_id")
                                       ? params.at("output_id").get<std::string>()
                                       : std::string(focused.value_or(""));
        const auto found = desktop_.workspace_on(output, number);
        if (!found) {
            return params.contains("output_id")
                       ? error("not_found", "The requested monitor is unavailable")
                       : error("no_target", "There is no monitor");
        }
        const auto workspace = *found;
        if (desktop_.windows().workspace_visible(workspace)) {
            return error("workspace_visible", "The requested workspace is already visible");
        }
        const auto &argv = params.at("argv");
        const auto executable = std::filesystem::path(argv.front().get_ref<const std::string &>());
        if (executable.filename() == "footclient") {
            return error("unsupported_launch",
                         "footclient can reuse an existing server. Use standalone foot instead");
        }
        auto runtime = std::filesystem::path(ipc_->path()).parent_path().string();
        auto connection =
            seaside::connect_workspace_client(server_.display(), workspace, std::move(runtime));
        if (!connection) {
            return error("launch_failed", std::strerror(connection.error()));
        }
        const seaside::StorageFd child_end(connection->child_fd);
        std::unique_ptr<wl_client, decltype(&wl_client_destroy)> client(connection->client,
                                                                        wl_client_destroy);
        auto pid = commands_->launch_workspace(argv, child_end.get(), connection->runtime);
        if (!pid) {
            return error("launch_failed", std::strerror(pid.error()));
        }
        const auto complete = [done = std::move(done), number, output,
                               pid = *pid](seaside::WorkspaceLaunchResult result) {
            if (result) {
                done(IpcJson{{"accepted", true},
                             {"workspace_id", number},
                             {"output_id", output},
                             {"pid", pid},
                             {"window_id", *result}});
            } else if (result.error() == seaside::WorkspaceLaunchError::workspace_visible) {
                done(std::unexpected(IpcError{
                    "workspace_visible", "The workspace became visible before the app mapped"}));
            } else {
                done(std::unexpected(
                    IpcError{"unsupported_launch",
                             "The app did not map a window on its isolated Wayland connection"}));
            }
        };
        if (!seaside::await_workspace_window(client.get(), complete)) {
            return error("launch_failed", "Could not monitor the new Wayland connection");
        }
        (void)client.release();
        return std::nullopt;
    }

    void launch(const std::string &command) noexcept {
        try {
            const auto pid =
                commands_->launch(command, config_->transaction().active().appearance.color_scheme);
            if (!pid) {
                std::fprintf(stderr, "seaside: command launch failed: %s\n",
                             std::strerror(pid.error()));
                return;
            }
        } catch (...) {
            std::fputs("seaside: couldn't prepare command launch\n", stderr);
        }
    }

    void mark_ready(uint32_t cursor_plane) noexcept {
        double x, y;
        if (drm_.cursor_position(x, y)) {
            scene_.capture_pointer(x, y);
        }
        if (satellite_ && !satellite_->enable()) {
            std::fputs("seaside: could not enable X11 listeners\n", stderr);
        }
        ready_ = true;
        if (cursor_plane) {
            std::fprintf(stderr, "seaside READY cursor-plane=%" PRIu32 "\n", cursor_plane);
        } else {
            std::fputs("seaside READY outputs=none\n", stderr);
        }
        config_->session_ready();
        update_clipboard_history(config_->transaction().active().clipboard.history);
        autostart_->ready();
        portal_retry_.start();
        pipewire_retry_.start();
    }

    void update_clipboard_history(bool wanted) noexcept {
        try {
            clipboard_history_->set_wanted(wanted);
        } catch (...) {
            std::fputs("seaside: couldn't start the clipboard history\n", stderr);
        }
    }

    void report_external_fault(StartupService service, ServiceReport detail) noexcept {
        if (stopping_ || ipc_exiting_) {
            return;
        }
        mark_integration_failed(service, detail);
        (service == StartupService::pipewire ? pipewire_retry_ : portal_retry_).fault();
    }

    std::optional<StartupService> blocked_by(StartupService service) const noexcept {
        if (!portal_blocker_ || service == StartupService::systemd_user ||
            service == StartupService::pipewire || service == *portal_blocker_) {
            return {};
        }
        const auto &dependency = integrations_[static_cast<std::size_t>(*portal_blocker_)];
        if (!dependency || dependency->failure == ServiceFailure::none) {
            return {};
        }
        const auto &status = integrations_[static_cast<std::size_t>(service)];
        if (!status || *portal_blocker_ == StartupService::systemd_user ||
            dependency->failure == ServiceFailure::wrong_environment ||
            (*portal_blocker_ == StartupService::portal_frontend &&
             service == StartupService::capture_backend)) {
            return portal_blocker_;
        }
        return {};
    }

    void mark_integration_failed(StartupService service, ServiceReport detail) noexcept {
        if (service != StartupService::pipewire) {
            portal_blocker_ = service;
        }
        auto &current = integrations_[static_cast<std::size_t>(service)];
        const bool changed = !current || current->failure != detail.failure ||
                             current->native_error != detail.native_error;
        current = detail;
        if (!changed) {
            return;
        }
        const auto name = seaside::startup_service_name(service);
        const auto reason = seaside::service_result_name(detail.failure);
        std::fprintf(stderr, "seaside service fault service=%s reason=%s(%d)\n", name, reason,
                     detail.native_error);
        try {
            ipc_->event("integration.failed", {{"name", name}, {"message", reason}});
        } catch (...) {
        }
    }

    void mark_integration_recovered(StartupService service) noexcept {
        const auto before =
            std::exchange(integrations_[static_cast<std::size_t>(service)], ServiceReport{});
        if (!before || before->failure == ServiceFailure::none) {
            return;
        }
        const auto name = seaside::startup_service_name(service);
        std::fprintf(stderr, "seaside service recovered service=%s\n", name);
        try {
            ipc_->event("integration.recovered", {{"name", name}});
        } catch (...) {
        }
    }

    void finish_portal_recovery(StartupService service, ServiceReport detail) noexcept {
        if (stopping_ || ipc_exiting_) {
            return;
        }
        if (detail.failure != ServiceFailure::none) {
            mark_integration_failed(service, detail);
            portal_retry_.failed();
            autostart_->run();
        } else if (service == StartupService::capture_backend) {
            // PortalProbe reports its final success after verifying both pinned
            // owners, backend bindings, and an operational ScreenCast route.
            mark_integration_recovered(StartupService::systemd_user);
            mark_integration_recovered(StartupService::portal_frontend);
            mark_integration_recovered(StartupService::capture_backend);
            mark_integration_recovered(StartupService::gtk_backend);
            portal_blocker_.reset();
            portal_retry_.succeeded();
        }
    }

    void start_portal_probe() noexcept {
        const auto complete = [this](StartupService service, ServiceReport detail) {
            finish_portal_recovery(service, detail);
        };
        auto portal = seaside::PortalProbe::start(
            *bus_, getuid(),
            [this](pid_t pid, uid_t uid) {
                return capture_ && capture_->client_ready(pid, uid) &&
                       scene_.window_capture_client_ready(pid, uid);
            },
            complete, probe_timeout,
            [this](StartupService service, ServiceReport detail) {
                report_external_fault(service, detail);
            },
            seaside::PortalProbe::Sources::monitor_and_window, activation_->gtk_owner());
        if (!portal) {
            complete(StartupService::portal_frontend, portal.error());
        } else {
            portal_ = std::move(*portal);
        }
    }

    void start_activation() noexcept {
        const auto complete = [this](StartupService service, ServiceReport detail) {
            if (stopping_ || ipc_exiting_) {
                return;
            }
            if (detail.failure == ServiceFailure::none) {
                // An autostarted app may request a portal immediately. Publish
                // the session environment and establish our owners first.
                autostart_->run();
                start_portal_probe();
            } else {
                finish_portal_recovery(service, detail);
            }
        };
        if (activation_) {
            if (const auto result = activation_->recover(*bus_, complete, probe_timeout); !result) {
                finish_portal_recovery(StartupService::capture_backend, result.error());
            }
            return;
        }
        auto activation = seaside::PortalActivation::start(
            *bus_, socket_, complete, probe_timeout,
            satellite_ ? satellite_->display_name() : std::string_view{},
            satellite_ ? satellite_->authority_path() : std::string_view{});
        if (activation) {
            activation_ = std::move(*activation);
            activation_->set_cursor(cursor_.theme, cursor_.size);
        } else {
            finish_portal_recovery(StartupService::capture_backend, activation.error());
        }
    }

    void retry_portal() noexcept {
        if (ending()) {
            return;
        }
        portal_.reset();
        systemd_.reset();
        if (!bus_ || bus_->last_error() != seaside::BusError::none) {
            auto replacement = seaside::open_login_bus(loop_, getuid());
            if (!replacement) {
                finish_portal_recovery(StartupService::systemd_user, replacement.error());
                return;
            }
            if (activation_) {
                activation_->replace_bus(**replacement);
            }
            settings_.reset();
            media_.reset();
            idle_bus_.reset();
            bus_ = std::move(*replacement);
            bus_->on_lost([this] {
                report_external_fault(StartupService::systemd_user,
                                      {ServiceFailure::disconnected, -ENOTCONN});
            });
            media_ = seaside::MediaPlayback::start(*bus_);
            idle_bus_ =
                seaside::IdleBus::start(*bus_, {.changed = [this] { idle_->visibility_changed(); },
                                                .activity = [this] { input_activity(false); }});
        }
        if (!settings_) {
            settings_ = seaside::SettingsPortal::start(*bus_, appearance());
        }
        auto systemd = seaside::SystemdUserProbe::start(
            *bus_, getuid(),
            [this](ServiceReport detail) {
                if (stopping_ || ipc_exiting_) {
                    return;
                }
                if (detail.failure == ServiceFailure::none) {
                    mark_integration_recovered(StartupService::systemd_user);
                    start_activation();
                } else {
                    finish_portal_recovery(StartupService::systemd_user, detail);
                }
            },
            probe_timeout);
        if (!systemd) {
            finish_portal_recovery(StartupService::systemd_user, systemd.error());
        } else {
            systemd_ = std::move(*systemd);
        }
    }

    void start_pipewire() noexcept {
        if (ending()) {
            return;
        }
        pipewire_.reset();
        const auto complete = [this](ServiceReport detail) {
            if (stopping_ || ipc_exiting_) {
                return;
            }
            if (detail.failure != ServiceFailure::none) {
                mark_integration_failed(StartupService::pipewire, detail);
                pipewire_retry_.failed();
            } else {
                mark_integration_recovered(StartupService::pipewire);
                pipewire_retry_.succeeded();
            }
        };
        auto probe = seaside::PipeWireProbe::create(
            loop_, {.timeout = probe_timeout, .audio_ownership = audio_ownership_},
            [complete](seaside::PipeWireResult result) {
                complete(seaside::pipewire_service_report(result));
            },
            [this](int error) {
                report_external_fault(
                    StartupService::pipewire,
                    seaside::pipewire_service_report({seaside::PipeWireStatus::failed, error}));
            });
        if (!probe) {
            complete(seaside::pipewire_service_report(probe.error()));
        } else {
            pipewire_ = std::move(*probe);
            const auto &audio = config_->transaction().active().audio;
            pipewire_->set_audio_routes(audio.default_output, audio.default_input);
        }
    }

    bool attach_desktop_output(const seaside::OutputConfig::Output &output,
                               seaside::WindowRect bounds) noexcept {
        if (!desktop_.add_output(output.handle, output.id, bounds)) {
            return false;
        }
        if (!capture_ || !capture_->add_output(output.handle, bounds.x, bounds.y)) {
            desktop_.remove_output(output.handle);
            return false;
        }
        if (!idle_->add(output.handle)) {
            desktop_.remove_output(output.handle);
            capture_->remove_output(output.handle);
            return false;
        }
        return true;
    }

    bool output_added(wlr_output *output, int x, int y, int width, int height) noexcept override {
        const auto *record = outputs_.enabled(output, true);
        if (!record) {
            return false;
        }
        if (attaching_startup_) {
            return true;
        }
        output_config_pending_ = true;
        return attach_desktop_output(*record, {x, y, width, height});
    }

    void output_removed(wlr_output *output) noexcept override {
        output_config_pending_ = !attaching_startup_;
        idle_->remove(output);
        outputs_.enabled(output, false);
        // Capture also withdraws the output's global. Desktop goes first, so
        // taskbars still learn which windows left the output.
        desktop_.remove_output(output);
        if (capture_) {
            capture_->remove_output(output);
        }
    }

    void output_observed(wlr_output *output, const char *connector, const char *identity,
                         bool connected, const char *reason) noexcept override {
        try {
            outputs_.observe(output, connector, identity ? identity : "", connected, reason);
            output_config_pending_ = !attaching_startup_;
        } catch (...) {
            fail("output-status");
        }
    }

    void state_changed() noexcept override { update_.set_soon(); }

    void apply_detected_outputs() noexcept try {
        if (!std::exchange(output_config_pending_, false)) {
            return;
        }
        applying_config_ = true;
        auto result = outputs_.apply(config_->transaction().active());
        applying_config_ = false;
        if (!result) {
            auto error = std::move(result.error());
            error.path = paths_.user.string();
            last_error_ = seaside::ipc_diagnostic(error, "output");
            std::fprintf(stderr, "seaside output settings: %s\n", error.message.c_str());
        }
        reposition_capture();
        publish();
    } catch (...) {
        applying_config_ = false;
        fail("output-settings");
    }

    // Catches up with changes of the seat, the outputs and failures. They are
    // reported from inside callbacks where outputs must not change.
    void update() noexcept {
        if (ending()) {
            return;
        }
        auto display = drm_.observation();
        if (!display.active) {
            desktop_.cancel_drag();
            input_->cancel_drag();
        }
        const auto input = input_->snapshot();
        if (display.failed || input.failed || scene_.snapshot().failed || desktop_.failed()) {
            fail("output-cursor-or-input");
            return;
        }
        if (display.output_pending &&
            !drm_.enable_pending(server_.allocator(), server_.renderer(),
                                 outputs_.admission_preference(config_->transaction().active()))) {
            fail("output-cursor-capture-setup");
            return;
        }
        if (display.active && (display.output_pending || output_config_pending_)) {
            apply_detected_outputs();
            input_->refresh_pointer();
            display = drm_.observation();
        }
        if (!display.active) {
            appearance_deadline_.clear();
        } else if (!ready_) {
            const bool has_output = std::ranges::any_of(
                outputs_.outputs(), [](const auto &entry) { return entry.second.enabled; });
            // With no usable output there is no cursor to present. The seat
            // and Wayland server can still accept clients and probe services.
            if (display.cursor_presented || (!has_output && !display.output_pending)) {
                appearance_deadline_.clear();
                mark_ready(display.cursor_plane_id);
            } else if (has_output && !appearance_deadline_.pending()) {
                appearance_deadline_.set(appearance_timeout);
            }
        }
        if (ready_) {
            power_.set_active(display.active);
        }
        idle_->set_active(ready_ && display.active);
    }

    seaside::Server &server_;
    seaside::Scene &scene_;
    seaside::TtyDrm &drm_;
    std::string_view socket_;
    std::string wayland_socket_path_;
    wl_event_loop *loop_;
    const seaside::ConfigPaths &paths_;
    std::optional<seaside::Autostart> autostart_;
    std::unique_ptr<seaside::Satellite> satellite_;
    std::optional<seaside::SessionCommands> commands_;
    std::optional<seaside::BackgroundCommand> clipboard_history_;
    const seaside::CursorEnvironment cursor_environment_ = seaside::CursorEnvironment::read();
    seaside::CursorChoice cursor_;
    std::optional<seaside::Config::Cursor> cursor_requested_;
    seaside::Desktop desktop_;
    std::unique_ptr<seaside::WindowList> window_list_;
    std::unique_ptr<seaside::WorkspaceList> workspace_list_;
    // Null if Seaside doesn't draw with OpenGL ES.
    std::unique_ptr<seaside::BackgroundEffect> background_effect_;
    std::optional<seaside::Automation> automation_;
    std::unique_ptr<seaside::SessionLock> lock_;
    seaside::OutputConfig outputs_;
    seaside::SessionControl control_;
    std::unique_ptr<LiveConfig> config_;
    std::unique_ptr<seaside::IdlePower> idle_;
    std::unique_ptr<seaside::SelectionKeeper> selections_;
    std::unique_ptr<seaside::Trace> trace_;
    std::unique_ptr<seaside::IpcServer> ipc_;
    seaside::ConfigStore browser_store_;
    seaside::DefaultApplicationsStatus applications_status_;
    std::shared_ptr<seaside::WorkLifetime> browser_job_;
    std::unique_ptr<seaside::WorkQueue> browser_queue_;
    std::uint64_t browser_generation_ = 0;
    // Null while [colors] is off.
    std::shared_ptr<const seaside::Palette> palette_;
    std::unique_ptr<seaside::WorkQueue> colors_queue_;
    std::uint64_t colors_generation_ = 0;
    // What the files and the last colors.changed event show.
    struct PublishedColors {
        std::shared_ptr<const seaside::Palette> palette;
        seaside::PaletteSource source;
        std::vector<seaside::Config::Colors::Template> templates;
    };
    std::optional<PublishedColors> colors_published_;
    std::shared_ptr<seaside::WorkLifetime> colors_job_ = std::make_shared<seaside::WorkLifetime>();
    std::string colors_directory_;
    IpcJson last_error_ = nullptr;
    seaside::TtyInput *input_ = nullptr;
    std::optional<seaside::OutputCapture> capture_;
    std::unique_ptr<seaside::SessionBus> bus_;
    std::unique_ptr<seaside::MediaPlayback> media_;
    std::unique_ptr<seaside::IdleBus> idle_bus_;
    std::unique_ptr<seaside::GamepadActivity> gamepads_;
    std::unique_ptr<seaside::SettingsPortal> settings_;
    seaside::PowerProfiles power_;
    std::unique_ptr<seaside::SystemdUserProbe> systemd_;
    std::shared_ptr<seaside::AudioRouteOwnership> audio_ownership_ =
        std::make_shared<seaside::AudioRouteOwnership>();
    std::unique_ptr<seaside::PipeWireProbe> pipewire_;
    std::unique_ptr<seaside::PortalActivation> activation_;
    std::unique_ptr<seaside::PortalProbe> portal_;
    std::array<std::optional<ServiceReport>, 5> integrations_{};
    std::optional<StartupService> portal_blocker_;
    seaside::ServiceRetry portal_retry_{loop_, [this] { retry_portal(); }};
    seaside::ServiceRetry pipewire_retry_{loop_, [this] { start_pipewire(); }};
    seaside::Deadline appearance_deadline_{loop_, [this] {
                                               drm_.reject_unpresented_cursors();
                                               update_.set_soon();
                                           }};
    seaside::Deadline update_{loop_, [this] { update(); }};
    seaside::Deadline publish_{loop_, [this] { publish(); }};
    Outcome outcome_;
    bool attaching_startup_ = true;
    bool applying_config_ = false;
    seaside::AdaptiveSync adaptive_sync_restore_ = seaside::AdaptiveSync::fullscreen;
    bool output_config_pending_ = false;
    bool config_error_visible_ = false;
    seaside::TearingMode last_tearing_on_ = seaside::TearingMode::client;
    bool ipc_exiting_ = false;
    bool clean_exit_ = false;
    bool ready_ = false;
    bool stopping_ = false;
};

std::expected<Outcome, const char *>
run_session(seaside::LoadedConfig config, seaside::Wallpaper wallpaper, seaside::ConfigStore &store,
            const seaside::ConfigPaths &paths, std::string_view runtime) {
    // The seat owner outlives Server, which releases the backend and its
    // borrowed display resources first.
    std::unique_ptr<seaside::TtyDrm> drm;
    auto server = seaside::Server::create();
    if (!server || !(*server)->install_shutdown_signals()) {
        return std::unexpected("display-or-signals");
    }
    auto scene = seaside::Scene::create((*server)->display());
    const auto socket = (*server)->listen();
    if (!scene || !socket) {
        return std::unexpected("scene-or-wayland-socket");
    }
    auto created_drm = seaside::TtyDrm::create((*server)->display());
    if (!created_drm) {
        return std::unexpected("seat-drm-renderer");
    }
    drm = std::move(*created_drm);
    auto rendering = drm->take_rendering();
    if ((*server)->shutdown_requested()) {
        return std::unexpected("shutdown-during-seat-setup");
    }
    Session session{**server, **scene, *drm, *socket, paths};
    auto input = seaside::TtyInput::create(
        rendering.backend.get(), session,
        {.track_modifiers = true, .pointer_targets = true, .client_cursor = true});
    if (!input || !(*input)->enable_keyboard((*server)->display())) {
        return std::unexpected("input-or-wayland-keyboard");
    }
    (*scene)->set_input_flush((*input)->seat(),
                              [](void *data) noexcept {
                                  static_cast<seaside::TtyInput *>(data)->flush_pending_clients();
                              },
                              input->get());
    session.observe(input->get());
    if (!(*server)->start(rendering.backend.release(), rendering.renderer.release())) {
        return std::unexpected("backend-start");
    }
    (*scene)->watch_surfaces((*server)->compositor());
    (*scene)->set_linux_dmabuf((*server)->dmabuf());
    if (!session.configure(std::move(config), store, std::move(wallpaper), runtime)) {
        return std::unexpected("configuration-or-ipc");
    }
    const bool dispatched = (*server)->run().has_value();
    auto result = session.shut_down();
    if (!dispatched) {
        return std::unexpected("dispatch");
    }
    return result;
}

std::filesystem::path xdg_path(const char *variable, const std::filesystem::path &fallback) {
    const char *value = std::getenv(variable);
    return value && value[0] == '/' ? std::filesystem::path(value) : fallback;
}

int report_exit(const std::expected<Outcome, const char *> &result) noexcept {
    if (!result || result->failure_stage) {
        std::fprintf(stderr, "seaside FAIL stage=%s\n",
                     result ? result->failure_stage : result.error());
    } else if (!result->cleanup_failed) {
        std::fputs("seaside STOP clean\n", stderr);
        return EXIT_SUCCESS;
    }
    if (result && result->cleanup_failed) {
        std::fputs("seaside FAIL portal cleanup incomplete\n", stderr);
    }
    return EXIT_FAILURE;
}
} // namespace

int main(int argc, char **argv) try {
    if (argc == 7 && std::string_view(argv[1]) == "--activation-environment") {
        return seaside::run_session_environment(argv[2], argv[3], argv[4], argv[5], argv[6]);
    }
    if (argc > 2 && std::string_view(argv[1]) == "--browser-query") {
        return seaside::report_browser_information({argv + 2, argv + argc});
    }
    if (argc == 2 && std::string_view(argv[1]) == "--help") {
        std::fputs("Usage: seaside [--help | --version]\n"
                   "Start Seaside as your normal user on the active Linux console.\n"
                   "Run seasidectl --help for session controls.\n",
                   stdout);
        return EXIT_SUCCESS;
    }
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::printf("seaside %s (revision %s)\n", SEASIDE_BUILD_VERSION, SEASIDE_BUILD_REVISION);
        return EXIT_SUCCESS;
    }
    if (argc != 1) {
        std::fputs("Usage: seaside [--help | --version]\n", stderr);
        return EXIT_FAILURE;
    }
    if (!seaside::TtyDrm::active_console()) {
        std::fputs("seaside FAIL: start on the active Linux console as a foreground job\n", stderr);
        return EXIT_FAILURE;
    }
    seaside::raise_file_limit();
    if (setenv("XDG_CURRENT_DESKTOP", "Seaside", 1) != 0) {
        std::perror("seaside: could not set the current desktop");
        return EXIT_FAILURE;
    }
    const std::string runtime = "/run/user/" + std::to_string(getuid());
    const char *runtime_env = std::getenv("XDG_RUNTIME_DIR");
    if (!runtime_env || runtime != runtime_env) {
        std::fputs("seaside FAIL: the login has no standard systemd user runtime directory\n",
                   stderr);
        return EXIT_FAILURE;
    }
    const char *home = std::getenv("HOME");
    if (!home || home[0] != '/') {
        std::fputs("seaside FAIL: the login has no absolute home directory\n", stderr);
        return EXIT_FAILURE;
    }
    const std::filesystem::path home_path(home);
    const seaside::ConfigPaths paths{
        xdg_path("XDG_CONFIG_HOME", home_path / ".config") / "seaside/config.toml",
        xdg_path("XDG_STATE_HOME", home_path / ".local/state") / "seaside/last-good-config.toml"};
    seaside::ConfigStore store;
    auto config = seaside::load_startup_config(store, paths);
    auto wallpaper = seaside::decode_wallpaper(config.config.wallpaper.path);
    if (!wallpaper) {
        auto error = config.diagnostic ? *config.diagnostic : wallpaper.error();
        if (!config.diagnostic) {
            error.message += " (" + error.path + ")";
            error.path = paths.user.string();
        }
        if (config.source == seaside::ConfigSource::user) {
            if (auto recovered = read_recovery(store, paths, error)) {
                wallpaper = seaside::decode_wallpaper(recovered->config.wallpaper.path);
                if (wallpaper) {
                    config = std::move(*recovered);
                }
            }
        }
        if (!wallpaper) {
            config = startup_defaults(std::move(error));
            wallpaper = seaside::Wallpaper{};
        }
    }
    return report_exit(
        run_session(std::move(config), std::move(*wallpaper), store, paths, runtime));
} catch (const std::exception &error) {
    std::fprintf(stderr, "seaside FAIL: %s\n", error.what());
    return EXIT_FAILURE;
}
