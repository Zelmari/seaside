#include "ipc_protocol.hpp"
#include "part3_bridge.hpp"
#include "server.hpp"
#include "session_control.hpp"
#include "test_directory.hpp"
#include "trace.hpp"
#include "wlroots_bridge.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
#include <linux/input-event-codes.h>
#include <map>
#include <memory>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-server-core.h>

namespace seaside {
namespace {

// OutputConfig, the scene and IPC projection use production code. The test
// controls DRM responses so it can exercise rollback and display admission.
struct FixtureDrm final : DrmOutputControl {
    std::map<wlr_output *, DrmOutputDescription> descriptions;
    std::map<wlr_output *, DrmOutputStatus> state;
    std::vector<std::pair<wlr_output *, float>> commits;
    std::vector<wlr_output *> rejected;
    wlr_output *reject_change = nullptr;
    wlr_output *reject_restore = nullptr;
    wlr_output *reject_adaptive_sync = nullptr;

    DrmOutputDescription describe_output(wlr_output &output) const override {
        return descriptions.at(&output);
    }

    bool output_status(wlr_output &output, DrmOutputStatus &status) override {
        status = state.at(&output);
        return true;
    }

    bool select_mode(wlr_output &output, DrmOutputSettings &settings) const override {
        const auto &display = descriptions.at(&output);
        settings.width = display.preferred_width;
        settings.height = display.preferred_height;
        settings.refresh_millihz = 60000;
        return true;
    }

    bool check_settings(wlr_output &, const DrmOutputSettings &) const override { return true; }

    bool apply_settings(wlr_output &output, const DrmOutputSettings &settings) override {
        auto &current = state.at(&output);
        commits.emplace_back(&output, settings.scale);
        if ((&output == reject_change && settings.scale == 2) ||
            (&output == reject_restore && settings.scale == 1) ||
            (&output == reject_adaptive_sync && settings.adaptive_sync)) {
            return false;
        }
        current.settings = settings;
        const bool rotated = settings.rotation == 90 || settings.rotation == 270;
        current.logical_width = static_cast<int>(
            static_cast<float>(rotated ? settings.height : settings.width) / settings.scale);
        current.logical_height = static_cast<int>(
            static_cast<float>(rotated ? settings.width : settings.height) / settings.scale);
        current.adaptive_sync = settings.adaptive_sync;
        return true;
    }

    void set_direct_scanout(wlr_output &, bool) override {}
    void reconcile_cursor() override {}

    void reject_unrestorable(wlr_output &output) override { rejected.push_back(&output); }
};

constexpr DrmOutputDescription standard_display{.make = "Seaside",
                                                .model = "Fixture",
                                                .preferred_width = 160,
                                                .preferred_height = 90,
                                                .max_refresh_millihz = 60000,
                                                .max_pixels = 160 * 90,
                                                .adaptive_sync_supported = false};

using namespace std::chrono_literals;
using FixtureOutput = std::unique_ptr<part3_output, decltype(&part3_output_destroy)>;

class OutputTrial : public testing::Test {
  protected:
    void SetUp() override {
        auto created_server = Server::create();
        ASSERT_TRUE(created_server);
        server = std::move(*created_server);
        auto *display = server->display();
        loop = wl_display_get_event_loop(display);
        auto created_trace = Trace::create(loop, paths.recovery.parent_path());
        ASSERT_TRUE(created_trace);
        trace = std::move(*created_trace);
        auto created_scene = Scene::create(display);
        ASSERT_TRUE(created_scene);
        scene = std::move(*created_scene);
        auto *backend = part3_headless_backend_create(display);
        ASSERT_NE(backend, nullptr);
        auto *renderer = part3_pixman_renderer_create();
        if (!renderer) {
            seaside_wlr_backend_destroy(backend);
            FAIL() << "Cannot create Pixman fixture renderer";
        }
        ASSERT_TRUE(server->start(backend, renderer));
        desktop = std::make_unique<Desktop>(*scene, default_config());
        outputs = std::make_unique<OutputConfig>(drm, *desktop);
        auto live_config = LiveConfig::create(
            loop, store, paths, load_startup_config(store, paths), {},
            [this](const Config &active, const Config &candidate,
                   const LiveConfig::Prepared &) -> std::expected<void, Diagnostic> {
                // As the session does: only some changes reach the outputs.
                if (!config_needs_output_apply(active, candidate))
                    return {};
                ++output_applies;
                return outputs->apply(candidate);
            },
            {});
        ASSERT_TRUE(live_config) << live_config.error();
        live = std::move(*live_config);
        live->session_ready();
        ASSERT_TRUE(wait([this] { return live->transaction().recovery_persisted(); }));
    }

    FixtureOutput make_output() {
        return {part3_output_create(server->display(), server->backend(), server->allocator(),
                                    server->renderer()),
                part3_output_destroy};
    }

    void attach(part3_output *handle, std::string_view name, int x, std::string_view identity = {},
                DrmOutputDescription description = standard_display,
                const char *disabled_reason = nullptr) {
        auto *output = part3_output_handle(handle);
        DrmOutputStatus status{};
        status.settings = {nullptr, 160, 90, 60000, x, 0, 0, 1.0F, false};
        status.logical_width = 160;
        status.logical_height = 90;
        status.cursor = true;
        drm.state.insert_or_assign(output, status);
        drm.descriptions.insert_or_assign(output, description);
        outputs->observe(output, name, identity, true, disabled_reason);
        if (disabled_reason) {
            return;
        }
        const auto *record = outputs->enabled(output, true);
        ASSERT_NE(record, nullptr);
        ASSERT_TRUE(desktop->add_output(output, record->id, {x, 0, 160, 90}));
    }

    void detach(FixtureOutput &handle, std::string_view connector) {
        auto *output = part3_output_handle(handle.get());
        outputs->enabled(output, false);
        desktop->remove_output(output);
        outputs->observe(output, connector, {}, false, nullptr);
        drm.descriptions.erase(output);
        handle.reset();
    }

    const OutputConfig::Output &connected(std::string_view connector) const {
        auto found = std::ranges::find_if(outputs->outputs(), [&](const auto &row) {
            return row.second.handle && row.second.connector == connector;
        });
        if (found == outputs->outputs().end()) {
            throw std::runtime_error("Fixture output is disconnected");
        }
        return found->second;
    }

    bool wait(const std::function<bool()> &condition) {
        const auto deadline = std::chrono::steady_clock::now() + 4s;
        while (!condition() && std::chrono::steady_clock::now() < deadline) {
            if (wl_event_loop_dispatch(loop, 20) < 0) {
                return false;
            }
        }
        return condition();
    }

    void replace(std::string_view config) {
        const auto temporary = paths.user.parent_path() / "editor.tmp";
        ASSERT_TRUE(std::ofstream(temporary) << config);
        std::filesystem::rename(temporary, paths.user);
    }

    test::Directory directory;
    ConfigPaths paths{directory.path() / "config/seaside/config.toml",
                      directory.path() / "state/seaside/last-good-config.toml"};
    ConfigStore store;
    std::unique_ptr<Server> server;
    std::unique_ptr<Scene> scene;
    std::unique_ptr<Desktop> desktop;
    FixtureDrm drm;
    std::unique_ptr<OutputConfig> outputs;
    std::unique_ptr<LiveConfig> live;
    std::unique_ptr<Trace> trace;
    wl_event_loop *loop = nullptr;
    unsigned output_applies = 0;
};

TEST_F(OutputTrial, RestoresAnEarlierOutputWhenASecondCommitFails) {
    auto left = make_output();
    auto right = make_output();
    ASSERT_TRUE(left && right);
    ASSERT_NO_FATAL_FAILURE(attach(left.get(), "left", 0));
    ASSERT_NO_FATAL_FAILURE(attach(right.get(), "right", 160));
    auto *left_handle = part3_output_handle(left.get());
    auto *right_handle = part3_output_handle(right.get());
    drm.reject_change = right_handle;

    ASSERT_NO_FATAL_FAILURE(replace("[monitors]\nscale=2.0\n"));
    ASSERT_TRUE(wait([this] { return live->transaction().diagnostic().has_value(); }));
    EXPECT_EQ(live->transaction().diagnostic()->field, "monitors");
    const std::vector<std::pair<wlr_output *, float>> expected{
        {left_handle, 2}, {right_handle, 2}, {right_handle, 1}, {left_handle, 1}};
    EXPECT_EQ(drm.commits, expected);
    EXPECT_TRUE(drm.rejected.empty());
    EXPECT_EQ(drm.state.at(left_handle).settings.scale, 1);
    EXPECT_EQ(drm.state.at(right_handle).settings.x, 160);
    EXPECT_EQ(desktop->output_bounds(left_handle), (WindowRect{0, 0, 160, 90}));
    EXPECT_EQ(desktop->output_bounds(right_handle), (WindowRect{160, 0, 160, 90}));
    EXPECT_EQ(live->transaction().active().monitors.defaults.scale, 1);
    auto last_good = store.read(paths.recovery, true);
    ASSERT_TRUE(last_good && *last_good);
    EXPECT_EQ(**last_good, default_template());
}

TEST_F(OutputTrial, MarksAnOutputUnusableWhenItsRollbackFails) {
    auto left = make_output();
    auto right = make_output();
    ASSERT_TRUE(left && right);
    ASSERT_NO_FATAL_FAILURE(attach(left.get(), "left", 0));
    ASSERT_NO_FATAL_FAILURE(attach(right.get(), "right", 160));
    auto *left_handle = part3_output_handle(left.get());
    drm.reject_change = part3_output_handle(right.get());
    drm.reject_restore = left_handle;
    ASSERT_NO_FATAL_FAILURE(replace("[monitors]\nscale=2.0\n"));
    ASSERT_TRUE(wait([this] { return live->transaction().diagnostic().has_value(); }));
    EXPECT_EQ(drm.rejected, std::vector{left_handle});
    EXPECT_EQ(live->transaction().active().monitors.defaults.scale, 1);
}

TEST_F(OutputTrial, ReportsNoUsableOutputsAndRecoversTheSameOutputAndWorkspace) {
    auto output = make_output();
    ASSERT_TRUE(output);
    ASSERT_NO_FATAL_FAILURE(attach(output.get(), "monitor", 0));
    SessionControl control(*scene, *desktop, *outputs);
    const char *runtime_env = std::getenv("XDG_RUNTIME_DIR");
    const auto runtime = runtime_env ? std::optional<std::string>(runtime_env) : std::nullopt;
    ASSERT_EQ(setenv("XDG_RUNTIME_DIR", directory.path().c_str(), 1), 0);
    auto ipc_server = IpcServer::create(
        loop, "wayland-6",
        [&](std::string_view method, const IpcJson &) {
            return control.query(method, *live, *trace, paths.user.string(), "ready", nullptr);
        },
        [] {});
    ASSERT_EQ(
        runtime ? setenv("XDG_RUNTIME_DIR", runtime->c_str(), 1) : unsetenv("XDG_RUNTIME_DIR"), 0);
    ASSERT_TRUE(ipc_server) << ipc_server.error();
    const auto address = ipc::address((*ipc_server)->path());
    ASSERT_TRUE(address);
    std::uint64_t watermark = 0;
    const auto query = [&](std::string_view method) -> IpcJson {
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        const auto request =
            IpcJson{{"v", 1}, {"id", 1}, {"method", method}, {"params", IpcJson::object()}}.dump() +
            '\n';
        if (fd < 0 ||
            connect(fd, reinterpret_cast<const sockaddr *>(&*address), sizeof(*address)) ||
            send(fd, request.data(), request.size(), MSG_NOSIGNAL) !=
                static_cast<ssize_t>(request.size())) {
            if (fd >= 0) {
                close(fd);
            }
            ADD_FAILURE() << "Could not send test query " << method;
            return IpcJson::object();
        }
        std::string reply;
        const bool complete = wait([&] {
            std::array<char, 4096> buffer{};
            const auto received = recv(fd, buffer.data(), buffer.size(), 0);
            if (received > 0) {
                reply.append(buffer.data(), static_cast<std::size_t>(received));
            }
            return reply.ends_with('\n');
        });
        close(fd);
        if (!complete) {
            ADD_FAILURE() << "Timed out reading " << method;
            return IpcJson::object();
        }
        auto response = IpcJson::parse(reply);
        EXPECT_EQ(response["ok"], true);
        watermark = response.at("seq").get<std::uint64_t>();
        return response.value("result", IpcJson::object());
    };
    control.publish(**ipc_server);
    const auto first = query("query.outputs")["outputs"].at(0);
    const auto workspace = query("query.focus")["workspace_id"];
    EXPECT_TRUE(first["connected"].get<bool>());
    EXPECT_EQ(first["power_state"], "awake");
    EXPECT_TRUE(workspace.is_number_unsigned());
    const auto initial_watermark = watermark;
    EXPECT_GT(initial_watermark, 0U);
    control.publish(**ipc_server);
    EXPECT_EQ(query("query.outputs")["outputs"].at(0), first);
    EXPECT_EQ(watermark, initial_watermark);

    auto &status = drm.state.at(part3_output_handle(output.get()));
    status.last_mode = {160, 90, 60000};
    status.sleeping = true;
    const auto sleeping = query("query.outputs")["outputs"].at(0);
    EXPECT_EQ(sleeping["power_state"], "asleep");
    EXPECT_EQ(sleeping["enabled"], true);
    EXPECT_EQ(sleeping["mode"], first["mode"]);
    EXPECT_TRUE(sleeping["hardware_cursor"].is_null());
    status.sleeping = false;
    EXPECT_EQ(query("query.outputs")["outputs"].at(0), first);

    detach(output, "monitor");
    control.publish(**ipc_server);
    const auto disconnected = query("query.outputs")["outputs"].at(0);
    EXPECT_EQ(disconnected["id"], first["id"]);
    EXPECT_EQ(disconnected["connected"], false);
    EXPECT_EQ(disconnected["enabled"], false);
    EXPECT_EQ(disconnected["power_state"], "disabled");
    EXPECT_TRUE(query("query.focus")["output_id"].is_null());
    const auto remembered = query("query.workspaces")["workspaces"].at(0);
    EXPECT_EQ(remembered["owner_output_id"], first["id"]);
    EXPECT_TRUE(remembered["output_id"].is_null());
    EXPECT_EQ(remembered["visible"], false);
    const auto detached_watermark = watermark;
    EXPECT_GT(detached_watermark, initial_watermark);

    output = make_output();
    ASSERT_TRUE(output);
    ASSERT_NO_FATAL_FAILURE(attach(output.get(), "monitor", 0));
    control.publish(**ipc_server);
    EXPECT_EQ(query("query.outputs")["outputs"].at(0), first);
    EXPECT_EQ(query("query.focus")["workspace_id"], workspace);
    EXPECT_GT(watermark, detached_watermark);

    // Both hardware notifications can arrive between two IPC publications.
    const auto before_rename = watermark;
    detach(output, "monitor");
    output = make_output();
    ASSERT_TRUE(output);
    const std::string connector = "DisplayPort-Remapped-Connector-0123456789";
    ASSERT_NO_FATAL_FAILURE(attach(output.get(), connector, 0));
    control.publish(**ipc_server);
    const auto renamed = query("query.outputs")["outputs"].at(0);
    EXPECT_EQ(renamed["id"], first["id"]);
    EXPECT_EQ(renamed["connector"], connector);
    EXPECT_EQ(watermark, before_rename + 1);
    control.publish(**ipc_server);
    EXPECT_EQ(query("query.outputs")["outputs"].at(0), renamed);
    EXPECT_EQ(watermark, before_rename + 1);
}

TEST_F(OutputTrial, ReportsScratchpadByNameAndKeepsNumberedWorkspaceQueriesStable) {
    auto left = make_output();
    auto right = make_output();
    ASSERT_TRUE(left && right);
    ASSERT_NO_FATAL_FAILURE(attach(left.get(), "left", 0));
    ASSERT_NO_FATAL_FAILURE(attach(right.get(), "right", 160));
    SessionControl control(*scene, *desktop, *outputs);
    const auto query = [&](std::string_view method) {
        return control.query(method, *live, *trace, paths.user.string(), "ready", nullptr).value();
    };
    const auto initial = query("query.workspaces");
    // Ten for each monitor, numbered 1 to 10 on both.
    ASSERT_EQ(initial["workspaces"].size(), workspace_count * 2);
    EXPECT_EQ(initial["workspaces"][0]["id"], 1);
    EXPECT_EQ(initial["workspaces"][0]["owner_output_id"], "out-1");
    EXPECT_EQ(initial["workspaces"][workspace_count]["id"], 1);
    EXPECT_EQ(initial["workspaces"][workspace_count]["owner_output_id"], "out-2");
    EXPECT_TRUE(initial["workspaces"][workspace_count]["visible"].get<bool>());
    EXPECT_EQ(initial["scratchpad"]["name"], "scratchpad");
    EXPECT_FALSE(initial["scratchpad"]["visible"].get<bool>());
    EXPECT_TRUE(initial["scratchpad"]["output_id"].is_null());
    const auto normal_focus = query("query.focus");
    EXPECT_EQ(normal_focus["workspace_id"], 1);

    const auto toggle = decode_ipc_action("action.scratchpad_toggle", IpcJson::object());
    ASSERT_EQ(toggle.action.kind, ActionKind::toggle_scratchpad);
    ASSERT_TRUE(desktop->dispatch(toggle.action).value_or(false));
    const auto displayed = query("query.workspaces");
    EXPECT_EQ(displayed["workspaces"].size(), workspace_count * 2);
    EXPECT_TRUE(displayed["scratchpad"]["visible"].get<bool>());
    EXPECT_TRUE(displayed["scratchpad"]["focused"].get<bool>());
    EXPECT_EQ(displayed["scratchpad"]["output_id"], normal_focus["output_id"]);
    const auto focused = query("query.focus");
    EXPECT_EQ(focused["workspace_name"], "scratchpad");
    EXPECT_TRUE(focused["workspace_id"].is_null());
    EXPECT_TRUE(focused["window_id"].is_null());
    const auto output_rows = query("query.outputs")["outputs"];
    for (const auto &output : output_rows) {
        if (output["id"] == focused["output_id"]) {
            EXPECT_EQ(output["workspace_name"], "scratchpad");
            EXPECT_TRUE(output["workspace_id"].is_null());
        } else {
            EXPECT_EQ(output["workspace_id"], 1);
        }
    }
    ASSERT_TRUE(desktop->dispatch(toggle.action).value_or(false));
    EXPECT_EQ(query("query.workspaces"), initial);
    EXPECT_EQ(query("query.focus"), normal_focus);

    const auto move = decode_ipc_action("action.window_to_scratchpad", {{"window_id", 42}});
    EXPECT_EQ(move.action.kind, ActionKind::move_to_scratchpad);
    EXPECT_EQ(move.window, 42U);
}

TEST_F(OutputTrial, ReportsOnlyActiveConfigAndShortcutsAcrossReloads) {
    auto output = make_output();
    ASSERT_TRUE(output);
    ASSERT_NO_FATAL_FAILURE(attach(output.get(), "monitor", 0));
    SessionControl control(*scene, *desktop, *outputs);
    const auto query = [&](std::string_view method) {
        auto result = control.query(method, *live, *trace, paths.user.string(), "ready", nullptr);
        EXPECT_TRUE(result);
        return result.value_or(IpcJson::object());
    };
    const auto startup = query("query.status")["config"];
    EXPECT_EQ(startup["active_tiling"], true);
    EXPECT_EQ(startup["active_layout"], "dwindle");
    EXPECT_EQ(query("query.bindings")["bindings"].size(), default_bindings().size());

    ASSERT_NO_FATAL_FAILURE(replace("[window]\ntiling=false\nlayout='scrolling'\n"
                                    "[keybinds]\n'Ctrl+Super+M'='toggle_window_maximize'\n"));
    ASSERT_TRUE(wait([this] { return !live->transaction().active().window.tiling; }));
    const auto active = query("query.status")["config"];
    EXPECT_EQ(active["active_tiling"], false);
    EXPECT_EQ(active["active_layout"], "scrolling");
    const auto accepted = query("query.bindings")["bindings"];
    EXPECT_EQ(accepted, (IpcJson::array(
                            {{{"chord", "Super+Ctrl+M"}, {"action", "toggle_window_maximize"}}})));

    ASSERT_NO_FATAL_FAILURE(replace("[window]\nlayout='invalid'\n[keybinds]\n"));
    ASSERT_TRUE(wait([this] { return live->transaction().diagnostic().has_value(); }));
    EXPECT_EQ(query("query.status")["config"]["active_layout"], "scrolling");
    EXPECT_EQ(query("query.bindings")["bindings"], accepted);

    ASSERT_NO_FATAL_FAILURE(replace("[keybinds]\n"));
    ASSERT_TRUE(wait([this] { return live->transaction().active().keybinds.empty(); }));
    EXPECT_EQ(query("query.bindings")["bindings"], IpcJson::array());
}

TEST_F(OutputTrial, RanksActiveMonitorsAndIgnoresGeometryOnParkedConnectors) {
    auto smaller = make_output();
    auto larger = make_output();
    auto newcomer = make_output();
    ASSERT_TRUE(smaller && larger && newcomer);
    auto small_mode = standard_display;
    small_mode.max_refresh_millihz = 144000;
    auto large_mode = small_mode;
    large_mode.max_pixels = 1920 * 1080;
    auto fastest_mode = standard_display;
    fastest_mode.max_refresh_millihz = 240000;
    ASSERT_NO_FATAL_FAILURE(attach(smaller.get(), "b-smaller", 0, {}, small_mode));
    ASSERT_NO_FATAL_FAILURE(attach(larger.get(), "c-larger", 160, {}, large_mode));

    auto config = default_config();
    ASSERT_TRUE(outputs->apply(config));
    ASSERT_NE(outputs->primary(), nullptr);
    EXPECT_EQ(outputs->primary()->connector, "c-larger");
    EXPECT_EQ(outputs->primary()->status.settings.x, 0);
    EXPECT_EQ(connected("b-smaller").status.settings.x, 160);

    ASSERT_NO_FATAL_FAILURE(
        attach(newcomer.get(), "d-newcomer", 320, {}, fastest_mode, "two-display limit"));
    config.monitors.primary = OutputSelector{SelectorKind::connector, "d-newcomer"};
    MonitorOverride extra{};
    extra.match = *config.monitors.primary;
    extra.resolution = Resolution{1, 1};
    config.monitors.output.push_back(std::move(extra));
    EXPECT_EQ(outputs->admission_preference(config), part3_output_handle(newcomer.get()));
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(outputs->primary()->connector, "c-larger");
    EXPECT_FALSE(connected("d-newcomer").enabled);
    EXPECT_EQ(connected("d-newcomer").disabled_reason, "two-display limit");
    EXPECT_EQ(desktop->windows().state().output_count(), 2U);

    const auto &windows = desktop->windows();
    const auto larger_workspace = *windows.workspace_on(connected("c-larger").id, 10);
    detach(larger, "c-larger");
    // An unplugged monitor keeps its workspaces until it comes back.
    EXPECT_FALSE(windows.workspace_output(larger_workspace));
    EXPECT_EQ(windows.workspace_output(1), connected("b-smaller").id);
    config.monitors.output.clear();
    ASSERT_NO_FATAL_FAILURE(attach(newcomer.get(), "d-newcomer", 160, {}, fastest_mode));
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(outputs->primary()->connector, "d-newcomer");
    EXPECT_TRUE(connected("d-newcomer").disabled_reason.empty());
    const auto newcomer_id = connected("d-newcomer").id;
    EXPECT_EQ(windows.workspace_output(*windows.workspace_on(newcomer_id, 1)), newcomer_id);
    EXPECT_EQ(windows.workspace_output(1), connected("b-smaller").id);
    config.monitors.primary = OutputSelector{SelectorKind::connector, "b-smaller"};
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(outputs->primary()->connector, "b-smaller");
    config.monitors.primary.reset();
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(outputs->primary()->connector, "d-newcomer");
}

TEST_F(OutputTrial, RestoresThePhysicalMonitorAndWorkspaceAcrossConnectorChanges) {
    auto left = make_output();
    auto right = make_output();
    ASSERT_TRUE(left && right);
    ASSERT_NO_FATAL_FAILURE(attach(left.get(), "left", 0, "panel-a"));
    ASSERT_NO_FATAL_FAILURE(attach(right.get(), "right", 160, "panel-b"));
    const auto left_id = connected("left").id;
    const auto right_id = connected("right").id;
    const auto &windows = desktop->windows();
    const auto workspace = windows.state().output(right_id)->shown;
    ASSERT_TRUE(workspace);

    detach(right, "right");
    EXPECT_FALSE(windows.workspace_output(*workspace));
    EXPECT_EQ(windows.workspace_owner(*workspace), right_id);
    EXPECT_EQ(windows.focused_output(), left_id);
    right = make_output();
    ASSERT_TRUE(right);
    ASSERT_NO_FATAL_FAILURE(attach(right.get(), "other-connector", 160, "panel-b"));
    EXPECT_EQ(connected("other-connector").id, right_id);
    EXPECT_EQ(windows.workspace_output(*workspace), right_id);
    EXPECT_EQ(windows.state().output(right_id)->shown, workspace);
    EXPECT_EQ(windows.focused_output(), left_id);
    EXPECT_EQ(outputs->outputs().size(), 2);
}

TEST_F(OutputTrial, UsesModelAndModeHistoryAndKeepsDuplicateSerialsDistinct) {
    auto first = make_output();
    auto second = make_output();
    ASSERT_TRUE(first && second);
    ASSERT_NO_FATAL_FAILURE(attach(first.get(), "left", 0));
    const auto id = connected("left").id;
    detach(first, "left");
    first = make_output();
    ASSERT_TRUE(first);
    ASSERT_NO_FATAL_FAILURE(attach(first.get(), "new-left", 0));
    EXPECT_EQ(connected("new-left").id, id);

    auto different = standard_display;
    different.model = "Other Display";
    detach(first, "new-left");
    first = make_output();
    ASSERT_TRUE(first);
    ASSERT_NO_FATAL_FAILURE(attach(first.get(), "new-left", 0, "duplicate", different));
    const auto first_duplicate = connected("new-left").id;
    EXPECT_NE(first_duplicate, id);
    ASSERT_NO_FATAL_FAILURE(attach(second.get(), "right", 160, "duplicate", different));
    const auto second_duplicate = connected("right").id;
    EXPECT_NE(second_duplicate, first_duplicate);

    auto config = default_config();
    config.monitors.primary = OutputSelector{SelectorKind::identity, "duplicate"};
    const auto invalid = outputs->apply(config);
    ASSERT_FALSE(invalid);
    EXPECT_EQ(invalid.error().field, "monitors.primary");
    config.monitors.left_to_right = std::vector{*config.monitors.primary};
    config.monitors.primary.reset();
    const auto ambiguous_order = outputs->apply(config);
    ASSERT_FALSE(ambiguous_order);
    EXPECT_EQ(ambiguous_order.error().field, "monitors.left_to_right");

    detach(second, "right");
    second = make_output();
    ASSERT_TRUE(second);
    ASSERT_NO_FATAL_FAILURE(attach(second.get(), "right", 160, "duplicate", different));
    EXPECT_EQ(connected("right").id, second_duplicate);
    EXPECT_EQ(outputs->outputs().size(), 3);
}

TEST_F(OutputTrial, PlacesFractionalRotatedOutputsUsingTransformedDimensions) {
    auto left = make_output();
    auto right = make_output();
    ASSERT_TRUE(left && right);
    ASSERT_NO_FATAL_FAILURE(attach(left.get(), "left", 0));
    ASSERT_NO_FATAL_FAILURE(attach(right.get(), "right", 160));
    auto config = default_config();
    auto &settings = config.monitors.defaults;
    settings.scale = 1.25;
    settings.rotation = 90;
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(desktop->output_bounds(part3_output_handle(left.get())), (WindowRect{0, 0, 72, 128}));
    EXPECT_EQ(desktop->output_bounds(part3_output_handle(right.get())),
              (WindowRect{72, 0, 72, 128}));

    settings.scale = 1.5;
    settings.rotation = 180;
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(desktop->output_bounds(part3_output_handle(left.get())), (WindowRect{0, 0, 106, 60}));
    EXPECT_EQ(desktop->output_bounds(part3_output_handle(right.get())),
              (WindowRect{106, 0, 106, 60}));

    settings.rotation = 270;
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(desktop->output_bounds(part3_output_handle(right.get())),
              (WindowRect{60, 0, 60, 106}));
}

TEST_F(OutputTrial, ReloadsRowOrderWithoutChangingPrimaryWorkspaces) {
    auto primary = make_output();
    auto secondary = make_output();
    ASSERT_TRUE(primary && secondary);
    auto secondary_mode = standard_display;
    secondary_mode.preferred_width = 200;
    secondary_mode.preferred_height = 120;
    ASSERT_NO_FATAL_FAILURE(attach(primary.get(), "DP-1", 0, "main"));
    ASSERT_NO_FATAL_FAILURE(attach(secondary.get(), "HDMI-A-1", 160, "side", secondary_mode));
    auto *primary_handle = part3_output_handle(primary.get());
    auto *secondary_handle = part3_output_handle(secondary.get());
    const auto primary_id = connected("DP-1").id;
    const auto secondary_id = connected("HDMI-A-1").id;
    const auto &windows = desktop->windows();
    const auto side_workspace = *windows.workspace_on(secondary_id, 1);
    const std::string header = "[monitors]\nprimary='connector:DP-1'\n";
    const std::string scaled =
        "[[monitors.output]]\nmatch='identity:side'\nscale=1.25\nrotation=90\n";
    const auto reversed = header + "left_to_right=['identity:side','connector:DP-1']\n" + scaled;
    const auto reversed_config = parse_config(reversed);
    ASSERT_TRUE(reversed_config);
    ASSERT_NO_FATAL_FAILURE(replace(reversed));
    ASSERT_TRUE(wait([&] { return desktop->output_bounds(primary_handle).x == 96; }));
    EXPECT_EQ(outputs->primary()->id, primary_id);
    EXPECT_EQ(desktop->output_bounds(secondary_handle), (WindowRect{0, 0, 96, 160}));
    EXPECT_EQ(desktop->output_bounds(primary_handle), (WindowRect{96, 0, 160, 90}));
    EXPECT_EQ(windows.focused_output(), primary_id);
    EXPECT_EQ(windows.workspace_owner(1), primary_id);
    EXPECT_EQ(windows.workspace_owner(side_workspace), secondary_id);

    const auto bounds = [this](wlr_output *handle) {
        const auto rect = desktop->output_bounds(handle);
        return seaside_cursor_box{rect.x, rect.y, rect.width, rect.height};
    };
    const auto left = bounds(secondary_handle);
    const auto right = bounds(primary_handle);
    const auto east = seaside_cursor_route_relative(left, {95, 80}, {97, 80}, &right);
    EXPECT_EQ(east.x, 97);
    EXPECT_EQ(east.y, 45);
    const auto west = seaside_cursor_route_relative(right, east, {95, east.y}, &left);
    EXPECT_EQ(west.x, 95);
    EXPECT_EQ(west.y, 80);
    desktop->button(0, BTN_LEFT, true, 0, west.x, west.y);
    EXPECT_EQ(windows.focused_output(), secondary_id);
    const auto toggle = decode_ipc_action("action.scratchpad_toggle", IpcJson::object());
    // The scratchpad opens on the focused monitor.
    ASSERT_TRUE(desktop->dispatch(toggle.action).value_or(false));
    EXPECT_EQ(windows.focused_output(), secondary_id);
    EXPECT_EQ(windows.focused_workspace(), scratchpad_workspace);
    ASSERT_TRUE(desktop->dispatch(toggle.action).value_or(false));

    for (const auto &invalid :
         {header + "left_to_right=['identity:side','connector:HDMI-A-1']\n" + scaled,
          reversed + "position=[4,8]\n", header + "left_to_right=[]\nposition=[1,0]\n" + scaled}) {
        ASSERT_NO_FATAL_FAILURE(replace(invalid));
        ASSERT_TRUE(wait([this] { return live->transaction().diagnostic().has_value(); }));
        EXPECT_EQ(live->transaction().diagnostic()->field, "monitors.left_to_right");
        EXPECT_EQ(desktop->output_bounds(primary_handle), (WindowRect{96, 0, 160, 90}));
        EXPECT_EQ(desktop->output_bounds(secondary_handle), (WindowRect{0, 0, 96, 160}));
        EXPECT_EQ(live->transaction().active(), *reversed_config);
        ASSERT_NO_FATAL_FAILURE(replace(reversed));
        ASSERT_TRUE(wait([this] { return !live->transaction().diagnostic(); }));
    }

    detach(secondary, "HDMI-A-1");
    ASSERT_TRUE(outputs->apply(live->transaction().active()));
    EXPECT_EQ(desktop->output_bounds(primary_handle).x, 0);
    EXPECT_EQ(windows.workspace_owner(side_workspace), secondary_id);
    EXPECT_FALSE(windows.workspace_output(side_workspace));
    secondary = make_output();
    ASSERT_TRUE(secondary);
    ASSERT_NO_FATAL_FAILURE(attach(secondary.get(), "HDMI-A-2", 160, "side", secondary_mode));
    secondary_handle = part3_output_handle(secondary.get());
    ASSERT_TRUE(outputs->apply(live->transaction().active()));
    EXPECT_EQ(connected("HDMI-A-2").id, secondary_id);
    EXPECT_EQ(windows.workspace_owner(side_workspace), secondary_id);
    EXPECT_EQ(desktop->output_bounds(primary_handle).x, 96);

    const auto primary_first = header + "left_to_right=['connector:DP-1']\n" + scaled;
    ASSERT_NO_FATAL_FAILURE(replace(primary_first));
    ASSERT_TRUE(wait([&] { return desktop->output_bounds(primary_handle).x == 0; }));
    EXPECT_EQ(desktop->output_bounds(secondary_handle).x, 160);
    EXPECT_EQ(outputs->primary()->id, primary_id);
    EXPECT_EQ(windows.workspace_owner(1), primary_id);
    EXPECT_EQ(windows.workspace_owner(side_workspace), secondary_id);

    ASSERT_NO_FATAL_FAILURE(replace(header + scaled + "position=[-96,0]\n"));
    ASSERT_TRUE(wait([&] { return desktop->output_bounds(secondary_handle).x == -96; }));
    EXPECT_EQ(desktop->output_bounds(primary_handle).x, 0);
    EXPECT_FALSE(live->transaction().diagnostic());
}

TEST_F(OutputTrial, PlacesAnArbitraryLengthRowAndAppendsUnlistedOutputsInAutoOrder) {
    auto primary = make_output();
    auto chosen = make_output();
    auto unlisted = make_output();
    ASSERT_TRUE(primary && chosen && unlisted);
    ASSERT_NO_FATAL_FAILURE(attach(primary.get(), "main", 0, "a"));
    ASSERT_NO_FATAL_FAILURE(attach(chosen.get(), "chosen", 160, "b"));
    auto faster_mode = standard_display;
    faster_mode.max_refresh_millihz = 144000;
    ASSERT_NO_FATAL_FAILURE(
        attach(unlisted.get(), "unlisted", 320, "c", faster_mode, "two-display limit"));
    // Use the DRM policy with three synthetic active outputs, without changing
    // desktop admission or projecting a third workspace owner.
    ASSERT_NE(outputs->enabled(part3_output_handle(unlisted.get()), true), nullptr);
    const auto config = parse_config(R"(
[monitors]
primary='identity:a'
left_to_right=['connector:missing', 'identity:b']
position=[12,34]
[[monitors.output]]
match='identity:a'
position='auto'
[[monitors.output]]
match='identity:b'
scale=1.25
rotation=90
position='auto'
[[monitors.output]]
match='identity:c'
position='auto'
)");
    ASSERT_TRUE(config);
    ASSERT_TRUE(outputs->apply(*config, false));
    EXPECT_EQ(outputs->primary()->connector, "main");
    EXPECT_EQ(connected("chosen").status.settings.x, 0);
    EXPECT_EQ(connected("main").status.settings.x, 72);
    EXPECT_EQ(connected("unlisted").status.settings.x, 232);
    EXPECT_EQ(connected("unlisted").status.settings.y, 0);
    EXPECT_EQ(desktop->windows().state().output_count(), 2U);
}

TEST_F(OutputTrial, ReportsTheTearingModeAndSwitchesItWithoutAnOutputApply) {
    auto output = make_output();
    ASSERT_TRUE(output);
    ASSERT_NO_FATAL_FAILURE(attach(output.get(), "monitor", 0));
    SessionControl control(*scene, *desktop, *outputs);
    const auto query = [&](std::string_view method) {
        auto result = control.query(method, *live, *trace, paths.user.string(), "ready", nullptr);
        EXPECT_TRUE(result);
        return result.value_or(IpcJson::object());
    };
    const auto id = connected("monitor").id;
    // A headless output has no asynchronous page flips.
    const IpcJson unsupported{{"supported", false},
                              {"applied", false},
                              {"reason", "backend has no asynchronous page flips"},
                              {"source", nullptr}};
    auto expected_row = unsupported;
    expected_row["output_id"] = id;
    EXPECT_EQ(query("query.tearing"),
              (IpcJson{{"mode", "client"}, {"outputs", IpcJson::array({expected_row})}}));
    const auto settings_render = query("query.settings")["render"];
    EXPECT_EQ(settings_render["tearing"], "client");
    // render.adaptive_sync shares the object; tearing must not replace it.
    EXPECT_TRUE(settings_render.contains("adaptive_sync"));
    EXPECT_EQ(settings_render["overlays_over_fullscreen"], false);
    EXPECT_EQ(settings_render.size(), 3U);
    EXPECT_EQ(query("query.outputs")["outputs"].at(0)["tearing"], unsupported);

    // A settings update of the tearing mode commits without an output apply.
    const auto applies = output_applies;
    const auto commits = drm.commits.size();
    std::optional<LiveConfig::EditResult> edited;
    live->edit({Setting::tearing, std::string("always")},
               [&](LiveConfig::EditResult result) { edited = std::move(result); });
    ASSERT_TRUE(wait([&] {
        return edited && live->transaction().active().render.tearing == TearingMode::always;
    }));
    ASSERT_TRUE(*edited);
    EXPECT_EQ(output_applies, applies);
    EXPECT_EQ(drm.commits.size(), commits);
    EXPECT_EQ(query("query.tearing")["mode"], "always");
    EXPECT_EQ(query("query.settings")["render"]["tearing"], "always");
    // Neither does a change of the overlays above fullscreen windows.
    edited.reset();
    live->edit({Setting::overlays_over_fullscreen, true},
               [&](LiveConfig::EditResult result) { edited = std::move(result); });
    ASSERT_TRUE(wait(
        [&] { return edited && live->transaction().active().render.overlays_over_fullscreen; }));
    ASSERT_TRUE(*edited);
    EXPECT_EQ(output_applies, applies);
    EXPECT_EQ(drm.commits.size(), commits);
    EXPECT_EQ(query("query.settings")["render"]["overlays_over_fullscreen"], true);
    // Another render change still goes through the outputs.
    ASSERT_NO_FATAL_FAILURE(replace("[render]\ntearing='always'\ndirect_scanout=false\n"));
    ASSERT_TRUE(wait([this] { return !live->transaction().active().render.direct_scanout; }));
    EXPECT_EQ(output_applies, applies + 1);

    // The source of applied tearing.
    seaside_scene_render_status render{};
    render.tearing = SEASIDE_OUTPUT_SUPPORTED;
    EXPECT_EQ(ipc_tearing_status(render)["source"], nullptr);
    render.tearing_applied = true;
    EXPECT_EQ(ipc_tearing_status(render)["source"], "client");
    render.tearing_forced = true;
    EXPECT_EQ(
        ipc_tearing_status(render),
        (IpcJson{
            {"supported", true}, {"applied", true}, {"reason", nullptr}, {"source", "forced"}}));
}

TEST_F(OutputTrial, KeepsUsableOutputsWhenAdaptiveSyncIsUnsupportedOrRejected) {
    auto capable = make_output();
    auto fixed = make_output();
    ASSERT_TRUE(capable && fixed);
    auto description = standard_display;
    description.adaptive_sync_supported = true;
    ASSERT_NO_FATAL_FAILURE(attach(capable.get(), "capable", 0, {}, description));
    ASSERT_NO_FATAL_FAILURE(attach(fixed.get(), "fixed", 160));
    auto config = default_config();
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_EQ(connected("capable").adaptive_sync_supported, true);
    EXPECT_EQ(connected("fixed").adaptive_sync_supported, false);
    EXPECT_FALSE(connected("capable").status.adaptive_sync);

    config.render.adaptive_sync = AdaptiveSync::always;
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_TRUE(connected("capable").status.adaptive_sync);
    EXPECT_FALSE(connected("fixed").status.adaptive_sync);

    config.render.adaptive_sync = AdaptiveSync::fullscreen;
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_FALSE(connected("capable").status.adaptive_sync);

    drm.reject_adaptive_sync = part3_output_handle(capable.get());
    config.render.adaptive_sync = AdaptiveSync::always;
    config.monitors.defaults.scale = 2;
    ASSERT_TRUE(outputs->apply(config));
    EXPECT_TRUE(connected("capable").adaptive_sync_rejected);
    EXPECT_TRUE(connected("capable").enabled);
    EXPECT_FALSE(connected("capable").status.adaptive_sync);
    EXPECT_EQ(connected("capable").status.settings.scale, 2);
    EXPECT_FALSE(connected("fixed").adaptive_sync_rejected);
}

} // namespace
} // namespace seaside
