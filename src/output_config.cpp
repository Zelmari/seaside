#include "output_config.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <tuple>
#include <utility>
#include <wayland-server-core.h>

namespace seaside {
namespace {
struct Change {
    OutputConfig::Output *output;
    std::string_view connector;
    MonitorSettings settings;
    DrmOutputSettings previous, next;
    bool adaptive_sync_rejected;
    bool adaptive_sync_requested;
    int width, height;
};

bool matches(const OutputSelector &selector, const std::string &identity,
             std::string_view connector) {
    return selector.value == (selector.kind == SelectorKind::connector ? connector : identity);
}

std::unexpected<Diagnostic> failure(std::string field, std::string message) {
    return std::unexpected(
        Diagnostic{.path = {}, .field = std::move(field), .message = std::move(message)});
}

bool intersects(const Change &a, const Change &b) {
    return std::int64_t{a.next.x} < std::int64_t{b.next.x} + b.width &&
           std::int64_t{b.next.x} < std::int64_t{a.next.x} + a.width &&
           std::int64_t{a.next.y} < std::int64_t{b.next.y} + b.height &&
           std::int64_t{b.next.y} < std::int64_t{a.next.y} + a.height;
}

bool fits(const Change &change) {
    constexpr auto limit = std::numeric_limits<int>::max();
    return change.width > 0 && change.height > 0 && change.next.x <= limit - change.width &&
           change.next.y <= limit - change.height;
}

auto rank(const OutputConfig::Output &output) {
    return std::tuple{-output.max_refresh_millihz, -output.max_pixels,
                      std::string_view(output.connector)};
}

std::expected<void, Diagnostic> place_row(std::vector<Change> &changes,
                                          const std::vector<OutputSelector> &selectors) {
    constexpr auto field = "monitors.left_to_right";
    std::vector<Change *> row;
    row.reserve(changes.size());
    for (const auto &selector : selectors) {
        Change *matched = nullptr;
        for (auto &change : changes) {
            if (!matches(selector, change.output->identity, change.connector)) {
                continue;
            }
            if (matched) {
                return failure(field, "Ambiguous output selector");
            }
            matched = &change;
        }
        if (matched) {
            if (std::ranges::find(row, matched) != row.end()) {
                return failure(field, "Multiple selectors match the same active output");
            }
            row.push_back(matched);
        }
    }
    for (auto &change : changes) {
        if (std::ranges::find(row, &change) == row.end()) {
            row.push_back(&change);
        }
    }

    int x = 0;
    for (auto *change : row) {
        if (change->settings.position) {
            return failure(field, "Output order conflicts with the position for " +
                                      std::string(change->connector));
        }
        change->next.x = x;
        if (!fits(*change)) {
            return failure(field, "Automatic output arrangement is out of range");
        }
        x += change->width;
    }
    return {};
}

std::expected<void, Diagnostic> place_coordinates(std::vector<Change> &changes) {
    std::vector<const Change *> placed;
    for (auto &change : changes) {
        if (const auto position = change.settings.position) {
            change.next.x = position->x;
            change.next.y = position->y;
            if (!fits(change) || std::ranges::any_of(placed, [&](const Change *other) {
                    return intersects(change, *other);
                })) {
                return failure("monitors.position", "Invalid or overlapping position for " +
                                                        std::string(change.connector));
            }
            placed.push_back(&change);
        }
    }
    int next_x = 0;
    for (auto &change : changes) {
        if (!change.settings.position) {
            change.next.x = next_x;
            for (std::size_t pass = 0; pass < placed.size(); ++pass) {
                for (const auto *other : placed) {
                    if (intersects(change, *other)) {
                        change.next.x = other->next.x + other->width;
                    }
                }
            }
            if (!fits(change)) {
                return failure("monitors.position", "Automatic output arrangement is out of range");
            }
            next_x = change.next.x + change.width;
            placed.push_back(&change);
        }
    }
    return {};
}
} // namespace

bool adaptive_sync_only_change(const Config &active, const Config &candidate) noexcept {
    if (active.render.adaptive_sync == candidate.render.adaptive_sync ||
        active.monitors != candidate.monitors) {
        return false;
    }
    auto render = candidate.render;
    render.adaptive_sync = active.render.adaptive_sync;
    // The render policy applies a tearing mode change on the next frame.
    render.tearing = active.render.tearing;
    return render == active.render;
}

OutputConfig::OutputConfig(DrmOutputControl &drm, Desktop &desktop) : drm_(drm), desktop_(desktop) {
    desktop_.scene().set_adaptive_sync_handler(adaptive_sync_done, this);
}

OutputConfig::~OutputConfig() {
    desktop_.scene().set_adaptive_sync_handler(nullptr, nullptr);
    if (release_) {
        wl_event_source_remove(release_);
    }
    if (settle_) {
        wl_event_source_remove(settle_);
    }
}

void OutputConfig::observe(wlr_output *handle, std::string_view connector,
                           std::string_view identity, bool connected, const char *disabled_reason) {
    auto *output = connected_output(handle);
    if (!connected) {
        if (output) {
            output->handle = nullptr;
            output->enabled = false;
            output->status.settings.mode = nullptr;
        }
        return;
    }
    if (!output) {
        const auto description = drm_.describe_output(*handle);
        const std::string_view make = description.make ? description.make : "";
        const std::string_view model = description.model ? description.model : "";
        const Resolution preferred{description.preferred_width, description.preferred_height};
        const auto remembered = [&](auto same_display) -> Output * {
            Output *detached = nullptr;
            Output *same_connector = nullptr;
            std::size_t matches = 0, connector_matches = 0;
            for (auto &[id, existing] : outputs_) {
                if (!same_display(existing)) {
                    continue;
                }
                ++matches;
                if (!existing.handle) {
                    detached = &existing;
                    if (existing.connector == connector) {
                        ++connector_matches;
                        same_connector = &existing;
                    }
                }
            }
            // Duplicate serials and identical models are disambiguated only
            // by a unique remembered connector. Never reuse a live record.
            return matches == 1 ? detached : connector_matches == 1 ? same_connector : nullptr;
        };
        if (!identity.empty()) {
            output =
                remembered([&](const Output &existing) { return existing.identity == identity; });
        }
        if (!output) {
            output = remembered([&](const Output &existing) {
                if (!identity.empty() && !existing.identity.empty()) {
                    return false;
                }
                const bool exact_model = make == existing.make && model == existing.model;
                const bool exact_mode = preferred == existing.preferred;
                if (existing.connector != connector) {
                    return !model.empty() && exact_model && preferred.width > 0 && exact_mode;
                }
                return (exact_model || model.empty() || existing.model.empty()) &&
                       (exact_mode || !preferred.width || !existing.preferred.width);
            });
        }
        if (!output) {
            auto id = "out-" + std::to_string(outputs_.size() + 1);
            output = &outputs_.try_emplace(id).first->second;
            output->id = std::move(id);
        }
        output->connector = connector;
        if (!identity.empty()) {
            output->identity = identity;
        }
        output->make = make;
        output->model = model;
        output->preferred = preferred;
        output->max_refresh_millihz = description.max_refresh_millihz;
        output->max_pixels = description.max_pixels;
        output->adaptive_sync_requested = false;
        output->adaptive_sync_rejected = false;
        output->adaptive_sync_standalone = false;
        output->adaptive_sync_supported = description.adaptive_sync_supported;
        output->handle = handle;
    }
    output->disabled_reason = disabled_reason ? disabled_reason : "";
}

const OutputConfig::Output *OutputConfig::enabled(wlr_output *handle, bool usable) {
    auto *output = connected_output(handle);
    if (output) {
        output->enabled = usable;
        if (usable) {
            output->disabled_reason.clear();
            drm_.output_status(*handle, output->status);
        }
    }
    return output;
}

OutputConfig::Output *OutputConfig::connected_output(wlr_output *handle) noexcept {
    if (!handle) {
        return nullptr;
    }
    for (auto &[id, output] : outputs_) {
        if (output.handle == handle) {
            return &output;
        }
    }
    return nullptr;
}

wlr_output *OutputConfig::admission_preference(const Config &config) const noexcept {
    if (!config.monitors.primary) {
        return nullptr;
    }
    wlr_output *preferred = nullptr;
    for (const auto &[id, output] : outputs_) {
        if (output.handle && matches(*config.monitors.primary, output.identity, output.connector)) {
            if (preferred) {
                return nullptr;
            }
            preferred = output.handle;
        }
    }
    return preferred;
}

void OutputConfig::refresh() {
    for (auto &[id, output] : outputs_) {
        if (output.enabled) {
            drm_.output_status(*output.handle, output.status);
        }
    }
}

std::expected<void, Diagnostic> OutputConfig::apply(const Config &config, bool project_geometry) {
    std::vector<LiveOutputIdentity> connected;
    for (const auto &[id, output] : outputs_) {
        if (output.enabled) {
            connected.push_back({output.identity, output.connector});
        }
    }
    if (auto valid = validate_monitor_matches(config, connected); !valid) {
        return valid;
    }
    refresh();
    std::vector<Change> changes;
    for (auto &[id, output] : outputs_) {
        if (!output.enabled) {
            continue;
        }
        const auto &connector = output.connector;
        auto settings = config.monitors.defaults;
        for (const auto &entry : config.monitors.output) {
            if (matches(entry.match, output.identity, connector)) {
                settings = effective_monitor_settings(settings, entry);
                break;
            }
        }
        const auto refresh = settings.refresh_rate.value_or(0) * 1000;
        if (refresh > std::numeric_limits<int>::max() || (refresh > 0 && refresh < .5)) {
            return failure("monitors.refresh_rate", "Unsupported refresh rate for " + connector);
        }
        const auto size = settings.resolution.value_or(Resolution{});
        DrmOutputSettings next{.mode = nullptr,
                               .width = size.width,
                               .height = size.height,
                               .refresh_millihz = static_cast<int>(std::lround(refresh)),
                               .x = 0,
                               .y = 0,
                               .rotation = settings.rotation,
                               .scale = static_cast<float>(settings.scale),
                               .adaptive_sync = false};
        if (!drm_.select_mode(*output.handle, next)) {
            auto automatic = next;
            automatic.refresh_millihz = 0;
            if (next.refresh_millihz && drm_.select_mode(*output.handle, automatic)) {
                return failure("monitors.refresh_rate",
                               "Unsupported refresh rate for " + connector + " at " +
                                   std::to_string(automatic.width) + "x" +
                                   std::to_string(automatic.height) +
                                   ". Use auto or select a supported rate for this output");
            }
            return failure("monitors.resolution", "Unsupported resolution for " + connector);
        }
        if (!drm_.check_settings(*output.handle, next)) {
            return failure("monitors",
                           "Output test rejected mode, scale or rotation for " + connector);
        }
        const bool should_enable = config.render.adaptive_sync == AdaptiveSync::always ||
                                   (config.render.adaptive_sync == AdaptiveSync::fullscreen &&
                                    desktop_.windows().has_fullscreen(id));
        bool sync_rejected = false;
        if (should_enable && output.adaptive_sync_supported.value_or(false)) {
            next.adaptive_sync = true;
            if (!drm_.check_settings(*output.handle, next)) {
                next.adaptive_sync = false;
                sync_rejected = true;
            }
        }
        const bool rotated = settings.rotation == 90 || settings.rotation == 270;
        const auto width =
            static_cast<int>(static_cast<float>(rotated ? next.height : next.width) / next.scale);
        const auto height =
            static_cast<int>(static_cast<float>(rotated ? next.width : next.height) / next.scale);
        changes.push_back({&output, connector, settings, output.status.settings, next,
                           sync_rejected, should_enable, width, height});
    }
    const auto configured = std::ranges::find_if(changes, [&](const auto &change) {
        return config.monitors.primary &&
               matches(*config.monitors.primary, change.output->identity, change.connector);
    });
    const Output *preferred = configured == changes.end() ? nullptr : configured->output;
    if (!preferred && primary_ && (config.monitors.primary || !configured_primary_)) {
        // Keep the primary stable across hotplug, including when the only
        // remaining monitor already took the primary workspace range.
        const auto remembered = primary_->enabled ? std::string_view(primary_->id)
                                                  : desktop_.windows().primary_output();
        const auto previous = std::ranges::find_if(
            changes, [&](const auto &change) { return change.output->id == remembered; });
        if (previous != changes.end()) {
            preferred = previous->output;
        }
    }
    const auto auto_order = [preferred](const Change &change) {
        return std::tuple{change.output != preferred, rank(*change.output)};
    };
    std::ranges::sort(
        changes, [&](const Change &a, const Change &b) { return auto_order(a) < auto_order(b); });
    // Keep primary selection and commit order independent of the row order.
    const auto placement = config.monitors.left_to_right
                               ? place_row(changes, *config.monitors.left_to_right)
                               : place_coordinates(changes);
    if (!placement) {
        return placement;
    }

    std::size_t applied = 0;
    for (auto &change : changes) {
        bool committed = drm_.apply_settings(*change.output->handle, change.next);
        if (!committed && change.next.adaptive_sync) {
            // Adaptive sync is optional for a usable monitor. Retry the same
            // transaction with the fixed-refresh state already tested above.
            change.next.adaptive_sync = false;
            change.adaptive_sync_rejected = true;
            committed = drm_.apply_settings(*change.output->handle, change.next);
        }
        if (!committed) {
            const bool failed = !drm_.apply_settings(*change.output->handle, change.previous);
            if (failed) {
                drm_.reject_unrestorable(*change.output->handle);
            }
            while (applied) {
                const auto &prior = changes[--applied];
                if (!drm_.apply_settings(*prior.output->handle, prior.previous)) {
                    drm_.reject_unrestorable(*prior.output->handle);
                }
            }
            drm_.reconcile_cursor();
            return failure("monitors", "Output commit failed for " + std::string(change.connector));
        }
        ++applied;
    }
    drm_.reconcile_cursor();
    primary_ = changes.empty() ? nullptr : changes.front().output;
    configured_primary_ = config.monitors.primary.has_value();
    adaptive_sync_ = config.render.adaptive_sync;
    refresh();
    for (const auto &change : changes) {
        auto &output = *change.output;
        const auto &status = output.status;
        // This transaction decided adaptive sync. Drop deferred changes only
        // now: a failed transaction restores the old state, still pending.
        desktop_.scene().cancel_adaptive_sync(output.handle);
        output.adaptive_sync_release = output.adaptive_sync_fallback = false;
        // A new configuration may accept the change on a buffer commit.
        output.adaptive_sync_standalone = false;
        output.adaptive_sync_rejected = change.adaptive_sync_rejected;
        output.adaptive_sync_requested = change.adaptive_sync_requested;
        drm_.set_direct_scanout(*output.handle, config.render.direct_scanout);
        const WindowRect bounds{status.settings.x, status.settings.y, status.logical_width,
                                status.logical_height};
        if (project_geometry && bounds != desktop_.output_bounds(output.handle)) {
            desktop_.update_output(output.handle, bounds);
        }
    }
    if (project_geometry) {
        set_primary();
    }
    return {};
}

void OutputConfig::set_primary() {
    if (primary_) {
        desktop_.set_primary_output(primary_->id);
    }
}

void OutputConfig::sync_fullscreen(const Config &config) {
    adaptive_sync_ = config.render.adaptive_sync;
    if (adaptive_sync_ != AdaptiveSync::fullscreen) {
        return;
    }
    bool release = false;
    for (auto &[id, output] : outputs_) {
        if (!output.enabled) {
            continue;
        }
        const bool desired = desktop_.windows().has_fullscreen(id);
        if (desired) {
            output.adaptive_sync_release = false;
        }
        if (desired == output.adaptive_sync_requested) {
            continue;
        }
        if (!desired) {
            // Focus often leaves a game briefly: a notification, a launcher
            // or an alt-tab. Keep adaptive sync until the change has held.
            release |= !std::exchange(output.adaptive_sync_release, true);
            continue;
        }
        request_adaptive_sync(output, desired);
    }
    if (release) {
        defer(release_, adaptive_sync_release_ms);
    }
}

void OutputConfig::set_adaptive_sync(AdaptiveSync mode) {
    adaptive_sync_ = mode;
    for (auto &[id, output] : outputs_) {
        if (output.enabled) {
            request_adaptive_sync(output, mode == AdaptiveSync::always ||
                                              (mode == AdaptiveSync::fullscreen &&
                                               desktop_.windows().has_fullscreen(id)));
        }
    }
}

std::expected<bool, Diagnostic> OutputConfig::apply_change(const Config &active,
                                                           const Config &candidate) {
    if (adaptive_sync_only_change(active, candidate)) {
        // Rides the next buffer commit of each output; nothing blocks here.
        set_adaptive_sync(candidate.render.adaptive_sync);
        return false;
    }
    // A tearing mode change alone needs no output commit; the render policy
    // applies it to the next frame.
    if (candidate.monitors == active.monitors &&
        !render_needs_output_apply(active.render, candidate.render)) {
        return false;
    }
    if (auto applied = apply(candidate); !applied) {
        return std::unexpected(std::move(applied.error()));
    }
    return true;
}

bool OutputConfig::adaptive_sync_pending(const Output &output) const noexcept {
    return output.enabled && (output.adaptive_sync_release || output.adaptive_sync_fallback ||
                              desktop_.scene().adaptive_sync_pending(output.handle));
}

void OutputConfig::request_adaptive_sync(Output &output, bool enabled) {
    output.adaptive_sync_requested = enabled;
    output.adaptive_sync_rejected = false;
    output.adaptive_sync_release = output.adaptive_sync_fallback = false;
    auto &scene = desktop_.scene();
    if (!output.adaptive_sync_supported.value_or(false) ||
        !drm_.output_status(*output.handle, output.status)) {
        scene.cancel_adaptive_sync(output.handle);
        return;
    }
    if (output.status.settings.adaptive_sync == enabled) {
        scene.cancel_adaptive_sync(output.handle);
        return;
    }
    // A sleeping output keeps the setting for its wake without a commit.
    if (!output.status.sleeping && !output.adaptive_sync_standalone &&
        scene.request_adaptive_sync(output.handle, enabled)) {
        return;
    }
    commit_adaptive_sync(output);
}

// A commit without a buffer blocks on KMS. Only the fallback uses it.
bool OutputConfig::commit_adaptive_sync(Output &output) {
    desktop_.scene().cancel_adaptive_sync(output.handle);
    if (!drm_.output_status(*output.handle, output.status)) {
        return false;
    }
    auto settings = output.status.settings;
    if (settings.adaptive_sync == output.adaptive_sync_requested) {
        return true;
    }
    settings.adaptive_sync = output.adaptive_sync_requested;
    if (drm_.check_settings(*output.handle, settings) &&
        drm_.apply_settings(*output.handle, settings)) {
        drm_.output_status(*output.handle, output.status);
        return true;
    }
    output.adaptive_sync_rejected = true;
    return false;
}

void OutputConfig::defer(wl_event_source *&source, int delay_ms) {
    auto *loop = desktop_.scene().event_loop();
    if (delay_ms) {
        if (!source && loop) {
            source = wl_event_loop_add_timer(loop, release_adaptive_sync, this);
        }
        if (source && wl_event_source_timer_update(source, delay_ms) == 0) {
            return;
        }
        release_adaptive_sync(this);
    } else if (!source) {
        source = loop ? wl_event_loop_add_idle(loop, settle_adaptive_sync, this) : nullptr;
        if (!source) {
            settle_adaptive_sync(this);
        }
    }
}

int OutputConfig::release_adaptive_sync(void *data) noexcept {
    auto &self = *static_cast<OutputConfig *>(data);
    for (auto &[id, output] : self.outputs_) {
        if (!std::exchange(output.adaptive_sync_release, false) || !output.enabled) {
            continue;
        }
        if (self.adaptive_sync_ == AdaptiveSync::fullscreen &&
            !self.desktop_.windows().has_fullscreen(id)) {
            self.request_adaptive_sync(output, false);
        }
    }
    return 0;
}

void OutputConfig::adaptive_sync_done(void *data, wlr_output *handle, bool applied) noexcept {
    auto &self = *static_cast<OutputConfig *>(data);
    if (auto *output = self.connected_output(handle); output && !applied) {
        output->adaptive_sync_fallback = true;
        // Both buffer commits were rejected. Skip them on later changes
        // rather than drop two frames on every transition.
        output->adaptive_sync_standalone = true;
    }
    // The frame handler is still committing; finish outside it.
    self.defer(self.settle_, 0);
}

void OutputConfig::settle_adaptive_sync(void *data) noexcept {
    auto &self = *static_cast<OutputConfig *>(data);
    self.settle_ = nullptr;
    for (auto &[id, output] : self.outputs_) {
        if (std::exchange(output.adaptive_sync_fallback, false) && output.enabled) {
            self.commit_adaptive_sync(output);
        }
    }
    if (self.changed_) {
        try {
            self.changed_();
        } catch (...) {
            std::fputs("seaside: adaptive sync observer failed\n", stderr);
        }
    }
}

} // namespace seaside
