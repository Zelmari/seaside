// Pointer-path benchmark: scene lookups, wl_pointer.frame events and CPU per
// input event or commit, on the headless desktop with real Wayland clients.
// Prints one JSON object per line on stdout and nothing else.

#define SEASIDE_PART4_NO_MAIN
#include "part4.cpp" // NOLINT(bugprone-suspicious-include)

#include <ctime>
extern "C" {
#include <wlr/types/wlr_output.h>
}

namespace {

constexpr unsigned motion_events = 2000;
constexpr unsigned commit_events = 500;
// An 8 kHz mouse delivers about 22 reports per 360 Hz refresh.
constexpr unsigned moves_per_frame = 22;
constexpr unsigned move_frames = 60;

std::uint64_t thread_cpu_ns() {
    timespec now{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
    return static_cast<std::uint64_t>(now.tv_sec) * 1000000000U +
           static_cast<std::uint64_t>(now.tv_nsec);
}

double median(std::vector<std::uint64_t> samples) {
    if (samples.empty()) {
        return 0;
    }
    const auto middle = samples.begin() + static_cast<std::ptrdiff_t>(samples.size() / 2);
    std::ranges::nth_element(samples, middle);
    return static_cast<double>(*middle);
}

void report(const char *metric, double value, const char *unit) {
    std::printf(
        R"({"bench":"pointer-path","metric":"%s","value":%.6g,"unit":"%s","better":"lower"})"
        "\n",
        metric, value, unit);
}

// Counts every scene lookup the input path asks for.
struct BenchSeat : LayerSeat {
    using LayerSeat::LayerSeat;

    bool pointer_target_at(double px, double py,
                           seaside::TtyPointerTarget &target) noexcept override {
        ++lookups;
        return LayerSeat::pointer_target_at(px, py, target);
    }

    unsigned long lookups = 0;
};

// A second wl_pointer per client counts the frames that client receives.
struct FrameCounter {
    explicit FrameCounter(Client &client) : pointer(wl_seat_get_pointer(client.seat)) {
        static const wl_pointer_listener listener = [] {
            wl_pointer_listener events{};
            events.enter = [](void *, wl_pointer *, std::uint32_t, wl_surface *, wl_fixed_t,
                              wl_fixed_t) {};
            events.leave = [](void *, wl_pointer *, std::uint32_t, wl_surface *) {};
            events.motion = [](void *, wl_pointer *, std::uint32_t, wl_fixed_t, wl_fixed_t) {};
            events.button = [](void *, wl_pointer *, std::uint32_t, std::uint32_t, std::uint32_t,
                               std::uint32_t) {};
            events.axis = [](void *, wl_pointer *, std::uint32_t, std::uint32_t, wl_fixed_t) {};
            events.frame = [](void *data, wl_pointer *) {
                ++static_cast<FrameCounter *>(data)->frames;
            };
            events.axis_source = [](void *, wl_pointer *, std::uint32_t) {};
            events.axis_stop = [](void *, wl_pointer *, std::uint32_t, std::uint32_t) {};
            events.axis_discrete = [](void *, wl_pointer *, std::uint32_t, std::int32_t) {};
            return events;
        }();
        wl_pointer_add_listener(pointer, &listener, this);
    }
    ~FrameCounter() { wl_pointer_release(pointer); }
    FrameCounter(const FrameCounter &) = delete;
    FrameCounter &operator=(const FrameCounter &) = delete;

    wl_pointer *pointer;
    unsigned long frames = 0;
};

struct PointerBench {
    BenchSeat &seat;
    Connection &connection;
    Client &passive, &capture;
    FrameCounter &passive_frames, &capture_frames;

    bool settle() { return connection.roundtrip(passive) && connection.roundtrip(capture); }

    unsigned long frames() const { return passive_frames.frames + capture_frames.frames; }

    // Lookups and frames are totals over the case, including the round trips
    // that deliver each event, so work done while dispatching a commit counts.
    template <class Event> bool run(const char *name, unsigned count, bool timed, Event event) {
        REQUIRE(settle());
        const auto lookups = seat.lookups;
        const auto frames_before = frames();
        std::vector<std::uint64_t> cpu;
        cpu.reserve(count);
        for (unsigned index = 0; index < count; ++index) {
            const auto start = thread_cpu_ns();
            event(index);
            cpu.push_back(thread_cpu_ns() - start);
            // Keep client buffers from filling during a long burst.
            if (index % 16 == 15) {
                REQUIRE(settle());
            }
        }
        REQUIRE(settle());
        const std::string prefix(name);
        report((prefix + "_lookups_per_event").c_str(),
               static_cast<double>(seat.lookups - lookups) / count, "count");
        report((prefix + "_frames_per_event").c_str(),
               static_cast<double>(frames() - frames_before) / count, "count");
        if (timed) {
            report((prefix + "_cpu_per_event").c_str(), median(std::move(cpu)), "ns");
        }
        return true;
    }

    void wiggle(unsigned index) const {
        const double dx = index % 2 ? -1 : 1;
        part3_input_relative(seat.devices.get(), dx, 0, dx, 0);
    }

    void commit(unsigned) const { wl_surface_commit(capture.surface); }
};

bool bench_pointer_seat(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto primary = fixture.output();
    auto secondary = fixture.output();
    constexpr WindowRect neighbor{160, 0, 160, 90};
    REQUIRE(primary && secondary);
    REQUIRE(desktop.add_output(part3_output_handle(primary.get()), "main", output_bounds));
    REQUIRE(desktop.add_output(part3_output_handle(secondary.get()), "neighbor", neighbor));
    BenchSeat seat(fixture);
    REQUIRE(seat.start());
    Connection connection(fixture.display);
    Client passive, capture;
    REQUIRE(map_pointer_clients(fixture, connection, passive, capture, 160, 90));
    FrameCounter passive_frames(passive), capture_frames(capture);
    PointerBench bench{seat, connection, passive, capture, passive_frames, capture_frames};

    seat.x = 80;
    seat.y = 45;
    seat.input->refresh_pointer();
    REQUIRE(connection.wait(passive, [&] { return passive.pointer_surface == passive.surface; }));
    REQUIRE(bench.run("unlocked_motion", motion_events, true,
                      [&](unsigned index) { bench.wiggle(index); }));

    using Confine =
        std::unique_ptr<zwp_confined_pointer_v1, decltype(&zwp_confined_pointer_v1_destroy)>;
    Confine confine(zwp_pointer_constraints_v1_confine_pointer(
                        capture.constraints, capture.surface, capture.pointer, nullptr,
                        ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
                    zwp_confined_pointer_v1_destroy);
    REQUIRE(bench.settle());
    REQUIRE(bench.run("unlocked_motion_constraint_object", motion_events, true,
                      [&](unsigned index) { bench.wiggle(index); }));

    part3_input_relative(seat.devices.get(), 160, 0, 160, 0);
    REQUIRE(bench.settle());
    REQUIRE(capture.pointer_surface == capture.surface && seat.input->has_focus_grab() &&
            !seat.locked);
    REQUIRE(bench.run("confined_motion", motion_events, true,
                      [&](unsigned index) { bench.wiggle(index); }));
    REQUIRE(bench.run("fullscreen_commit_constrained", commit_events, false,
                      [&](unsigned index) { bench.commit(index); }));

    confine.reset();
    REQUIRE(bench.settle() && !seat.input->has_focus_grab());
    REQUIRE(bench.run("fullscreen_commit_unconstrained", commit_events, false,
                      [&](unsigned index) { bench.commit(index); }));

    const std::unique_ptr<zwp_locked_pointer_v1, decltype(&zwp_locked_pointer_v1_destroy)> lock(
        zwp_pointer_constraints_v1_lock_pointer(capture.constraints, capture.surface,
                                                capture.pointer, nullptr,
                                                ZWP_POINTER_CONSTRAINTS_V1_LIFETIME_PERSISTENT),
        zwp_locked_pointer_v1_destroy);
    REQUIRE(bench.settle());
    bench.wiggle(0);
    REQUIRE(bench.settle() && seat.locked);
    REQUIRE(bench.run("locked_motion", motion_events, false,
                      [&](unsigned index) { bench.wiggle(index); }));
    return true;
}

// Brackets each output frame handler, so a projection the desktop defers to
// before_frame is charged to the reports that caused it.
struct FrameSpan {
    FrameSpan() {
        begin.notify = [](wl_listener *listener, void *) {
            FrameSpan *span = wl_container_of(listener, span, begin);
            span->start = thread_cpu_ns();
            span->open = true;
        };
        end.notify = [](wl_listener *listener, void *) {
            FrameSpan *span = wl_container_of(listener, span, end);
            span->open = false;
        };
        wl_list_init(&begin.link);
        wl_list_init(&end.link);
    }
    ~FrameSpan() {
        wl_list_remove(&begin.link);
        wl_list_remove(&end.link);
    }
    FrameSpan(const FrameSpan &) = delete;
    FrameSpan &operator=(const FrameSpan &) = delete;

    // A projection that ends inside a frame handler ran from before_frame.
    void projected() {
        if (open) {
            deferred_ns += thread_cpu_ns() - start;
            open = false;
        }
    }

    wl_listener begin{}, end{};
    std::uint64_t start = 0, deferred_ns = 0;
    bool open = false;
};

bool bench_window_move(const Fixture &fixture) {
    auto &desktop = fixture.desktop;
    auto output = fixture.output();
    REQUIRE(output);
    FrameSpan span;
    // The scene's frame listener runs between these two.
    wl_signal_add(&part3_output_handle(output.get())->events.frame, &span.begin);
    REQUIRE(desktop.add_output(part3_output_handle(output.get()), "headless", output_bounds));
    wl_signal_add(&part3_output_handle(output.get())->events.frame, &span.end);
    // The session paces interactive resizes to output frames.
    desktop.enable_frame_paced_resize();
    unsigned long projections = 0;
    desktop.on_projection([&] {
        ++projections;
        span.projected();
    });
    Connection connection(fixture.display);
    Client client;
    REQUIRE(connection.connect(client) && connection.open(client));
    REQUIRE(connection.attach(client, ordinary_width, ordinary_height));
    REQUIRE(connection.wait(client, [&] { return client.configured.activated; }));
    const auto id = desktop.windows().focused_window();
    REQUIRE(id);
    const auto initial = desktop.windows().view(*id).geometry;
    unsigned long commits = 0;
    fixture.scene.set_frame_observer(
        [](void *data, wlr_output *, const seaside_scene_frame_observation *frame) {
            if (std::strcmp(frame->event, "commit") == 0 && frame->succeeded) {
                ++*static_cast<unsigned long *>(data);
            }
        },
        &commits);
    REQUIRE(pump_frames(connection, client));

    double x = initial.x + initial.width / 2.0;
    const double y = initial.y + initial.height / 2.0;
    REQUIRE(begin_drag(fixture, *id, BTN_LEFT, x, y));
    REQUIRE(pump_frames(connection, client));
    const auto projections_before = projections;
    span.deferred_ns = 0;
    std::vector<std::uint64_t> cpu;
    cpu.reserve(static_cast<std::size_t>(move_frames) * moves_per_frame);
    for (unsigned frame = 0; frame < move_frames; ++frame) {
        // Alternate whole bursts right and left so every frame has a net move.
        const double step = frame % 2 ? -1 : 1;
        for (unsigned event = 0; event < moves_per_frame; ++event) {
            x += step;
            const auto start = thread_cpu_ns();
            desktop.motion(x, y);
            cpu.push_back(thread_cpu_ns() - start);
        }
        const auto shown = commits;
        REQUIRE(connection.wait(client, [&] { return commits > shown; }));
    }
    const auto events = static_cast<double>(cpu.size());
    report("window_move_projections_per_event",
           static_cast<double>(projections - projections_before) / events, "count");
    // Total CPU per report: every motion call plus the projections deferred to frames.
    std::uint64_t total = span.deferred_ns;
    for (const auto sample : cpu) {
        total += sample;
    }
    report("window_move_cpu_per_event", static_cast<double>(total) / events, "ns");
    desktop.button(0, BTN_LEFT, false, super, x, y);
    fixture.scene.set_frame_observer(nullptr, nullptr);
    const auto final_geometry = desktop.windows().view(*id).geometry;
    REQUIRE(final_geometry.x == initial.x && final_geometry.y == initial.y);
    return true;
}

} // namespace

int main() {
    auto config = seaside::default_config();
    config.window.tiling = false;
    return run_fixture(config, bench_pointer_seat) && run_fixture(config, bench_window_move)
               ? EXIT_SUCCESS
               : EXIT_FAILURE;
}
