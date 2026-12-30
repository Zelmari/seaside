#include "selection_keeper.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <unistd.h>
#include <utility>

extern "C" {
#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>
}

namespace seaside {

namespace {

// Password managers offer this type with a copy they want left out of
// histories. Its value is "secret" in practice, so any copy offering it counts.
constexpr std::string_view sensitive_type = "x-kde-passwordManagerHint";
constexpr std::size_t max_types = 16;

bool text_type(std::string_view type) {
    // X11 apps name their text formats this way, also through the bridge.
    constexpr std::array x11 = {std::string_view{"UTF8_STRING"}, std::string_view{"STRING"},
                                std::string_view{"TEXT"}, std::string_view{"COMPOUND_TEXT"}};
    return type.starts_with("text/") || std::ranges::find(x11, type) != x11.end();
}

} // namespace

std::vector<std::string> kept_selection_types(std::span<const std::string> offered) {
    std::vector<std::string> kept;
    const auto add = [&](const std::string &type) {
        if (kept.size() < max_types && std::ranges::find(kept, type) == kept.end())
            kept.push_back(type);
    };
    for (const auto &type : offered) {
        if (type == sensitive_type)
            return {};
    }
    for (const auto &type : offered) {
        if (text_type(type) || type == "x-special/gnome-copied-files")
            add(type);
    }
    // Apps convert to each image type they offer on request, so one is enough.
    const auto png = std::ranges::find(offered, std::string_view{"image/png"});
    const auto image =
        png != offered.end() ? png : std::ranges::find_if(offered, [](const std::string &type) {
            return type.starts_with("image/");
        });
    if (image != offered.end())
        add(*image);
    return kept;
}

namespace {

using Snapshot = std::vector<std::pair<std::string, std::string>>;

struct ClipboardKind {
    using Source = wlr_data_source;
    static Source *current(wlr_seat *seat) { return seat->selection_source; }
    static std::uint32_t serial(wlr_seat *seat) { return seat->selection_serial; }
    static wl_signal &changed(wlr_seat *seat) { return seat->events.set_selection; }
    static void set(wlr_seat *seat, Source *source, std::uint32_t serial) {
        wlr_seat_set_selection(seat, source, serial);
    }
    static void send(Source *source, const char *type, int fd) {
        wlr_data_source_send(source, type, fd);
    }
};

struct PrimaryKind {
    using Source = wlr_primary_selection_source;
    static Source *current(wlr_seat *seat) { return seat->primary_selection_source; }
    static std::uint32_t serial(wlr_seat *seat) { return seat->primary_selection_serial; }
    static wl_signal &changed(wlr_seat *seat) { return seat->events.set_primary_selection; }
    static void set(wlr_seat *seat, Source *source, std::uint32_t serial) {
        wlr_seat_set_primary_selection(seat, source, serial);
    }
    static void send(Source *source, const char *type, int fd) {
        wlr_primary_selection_source_send(source, type, fd);
    }
};

void remove_source(wl_event_source *&source) noexcept {
    if (source) {
        wl_event_source_remove(source);
        source = nullptr;
    }
}

void close_fd(int &fd) noexcept {
    if (fd >= 0) {
        close(fd);
        fd = -1;
    }
}

int timeout_ms(std::chrono::milliseconds timeout) {
    return static_cast<int>(std::clamp<std::chrono::milliseconds::rep>(timeout.count(), 1, 600000));
}

// Sends one type of a kept copy to a paste.
class Writers {
  public:
    explicit Writers(wl_event_loop *loop) noexcept : loop_(loop) {}
    ~Writers() { clear(); }
    Writers(const Writers &) = delete;
    Writers &operator=(const Writers &) = delete;

    void clear() noexcept {
        for (auto &writer : writers_)
            stop(*writer);
        writers_.clear();
    }

    void send(std::shared_ptr<const Snapshot> snapshot, const char *type, int fd,
              std::chrono::milliseconds timeout) noexcept {
        const auto entry =
            std::ranges::find_if(*snapshot, [&](const auto &kept) { return kept.first == type; });
        if (entry == snapshot->end() || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
            close(fd);
            return;
        }
        auto writer = std::make_unique<Writer>();
        writer->owner = this;
        writer->snapshot = std::move(snapshot);
        writer->data = entry->second;
        writer->fd = fd;
        if (!write_some(*writer))
            return stop(*writer);
        writer->io = wl_event_loop_add_fd(loop_, fd, WL_EVENT_WRITABLE, writable, writer.get());
        writer->timer = wl_event_loop_add_timer(loop_, expired, writer.get());
        if (!writer->io || !writer->timer ||
            wl_event_source_timer_update(writer->timer, timeout_ms(timeout)) < 0)
            return stop(*writer);
        writers_.push_back(std::move(writer));
    }

  private:
    struct Writer {
        Writers *owner;
        std::shared_ptr<const Snapshot> snapshot;
        std::string_view data;
        int fd = -1;
        wl_event_source *io = nullptr;
        wl_event_source *timer = nullptr;
    };

    // False once there is nothing more to write.
    static bool write_some(Writer &writer) noexcept {
        while (!writer.data.empty()) {
            const auto written = write(writer.fd, writer.data.data(), writer.data.size());
            if (written < 0)
                return errno == EAGAIN || errno == EINTR;
            writer.data.remove_prefix(static_cast<std::size_t>(written));
        }
        return false;
    }

    static void stop(Writer &writer) noexcept {
        remove_source(writer.io);
        remove_source(writer.timer);
        close_fd(writer.fd);
    }

    void finish(Writer *writer) noexcept {
        stop(*writer);
        std::erase_if(writers_, [&](const auto &item) { return item.get() == writer; });
    }

    static int writable(int, std::uint32_t mask, void *data) noexcept {
        auto *writer = static_cast<Writer *>(data);
        if ((mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) || !write_some(*writer))
            writer->owner->finish(writer);
        return 0;
    }

    static int expired(void *data) noexcept {
        auto *writer = static_cast<Writer *>(data);
        writer->owner->finish(writer);
        return 0;
    }

    wl_event_loop *loop_;
    std::vector<std::unique_ptr<Writer>> writers_;
};

template <class Kind> struct Tracker;

// What a kept source points to, apart from the wlroots source itself.
template <class Kind> struct OwnData {
    Tracker<Kind> *tracker;
    std::shared_ptr<const Snapshot> snapshot;
};

// Standard layout, so the wlroots source converts back to it.
template <class Kind> struct OwnSource {
    typename Kind::Source base;
    OwnData<Kind> *data;
};

template <class Kind> struct OwnImpl;

template <> struct OwnImpl<ClipboardKind> {
    static void send(wlr_data_source *source, const char *type, int32_t fd);
    static void destroy(wlr_data_source *source);
    static constexpr wlr_data_source_impl impl = {.send = send,
                                                  .accept = nullptr,
                                                  .destroy = destroy,
                                                  .dnd_drop = nullptr,
                                                  .dnd_finish = nullptr,
                                                  .dnd_action = nullptr};
    static void init(wlr_data_source *source) { wlr_data_source_init(source, &impl); }
};

template <> struct OwnImpl<PrimaryKind> {
    static void send(wlr_primary_selection_source *source, const char *type, int fd);
    static void destroy(wlr_primary_selection_source *source);
    static constexpr wlr_primary_selection_source_impl impl = {.send = send, .destroy = destroy};
    static void init(wlr_primary_selection_source *source) {
        wlr_primary_selection_source_init(source, &impl);
    }
};

template <class Kind> struct Tracker {
    struct Read {
        Tracker *tracker;
        std::string type;
        std::string data;
        int fd = -1;
        wl_event_source *io = nullptr;
        bool done = false;
        bool too_big = false;
    };

    Tracker(wl_event_loop *event_loop, wlr_seat *wlr_seat, Writers &all_writers) noexcept
        : loop(event_loop), seat(wlr_seat), writers(all_writers) {
        tracked_destroy.notify = handle_tracked_destroy;
        wl_list_init(&tracked_destroy.link);
        changed.notify = handle_changed;
        wl_signal_add(&Kind::changed(seat), &changed);
    }

    ~Tracker() { detach(); }
    Tracker(const Tracker &) = delete;
    Tracker &operator=(const Tracker &) = delete;

    // Before the seat goes away.
    void detach() noexcept {
        if (!seat)
            return;
        reset();
        wl_list_remove(&changed.link);
        if (own)
            own->data->tracker = nullptr;
        own = nullptr;
        seat = nullptr;
    }

    void set_enabled(bool wanted) noexcept {
        if (wanted == enabled)
            return;
        enabled = wanted;
        reset();
        if (enabled && seat)
            handle_change();
    }

    bool ready() const noexcept { return complete; }

    void reset() noexcept {
        for (auto &read : reads) {
            remove_source(read->io);
            close_fd(read->fd);
        }
        reads.clear();
        remove_source(timer);
        remove_source(idle);
        wl_list_remove(&tracked_destroy.link);
        wl_list_init(&tracked_destroy.link);
        tracked = nullptr;
        snapshot.reset();
        bytes = 0;
        complete = false;
        orphaned = false;
    }

    void handle_change() noexcept {
        auto *source = Kind::current(seat);
        if (own && source == &own->base)
            return;
        if (source && source == tracked)
            return;
        // A source going away clears the selection before telling us. That
        // case is handled once its destroy arrives.
        if (!source && tracked)
            return;
        reset();
        if (source && enabled)
            start(source);
    }

    void start(typename Kind::Source *source) noexcept {
        std::vector<std::string> offered;
        const auto *types_begin = static_cast<char *const *>(source->mime_types.data);
        for (std::size_t i = 0; i < source->mime_types.size / sizeof(char *); ++i)
            offered.emplace_back(types_begin[i]);
        auto types = kept_selection_types(offered);
        if (types.empty())
            return;
        tracked = source;
        serial = Kind::serial(seat);
        wl_signal_add(&source->events.destroy, &tracked_destroy);
        for (auto &kept : types) {
            int fds[2];
            if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) < 0)
                continue;
            auto read = std::make_unique<Read>();
            read->tracker = this;
            read->type = std::move(kept);
            read->fd = fds[0];
            read->io = wl_event_loop_add_fd(loop, fds[0], WL_EVENT_READABLE, readable, read.get());
            if (!read->io) {
                close(fds[0]);
                close(fds[1]);
                continue;
            }
            // The source closes the descriptor once it has passed it on.
            Kind::send(source, read->type.c_str(), fds[1]);
            reads.push_back(std::move(read));
        }
        timer = wl_event_loop_add_timer(loop, expired, this);
        if (!timer || wl_event_source_timer_update(timer, timeout_ms(timeout)) < 0) {
            reset();
            return;
        }
        if (reads.empty())
            reset();
    }

    static int readable(int, std::uint32_t mask, void *data) noexcept {
        auto *read = static_cast<Read *>(data);
        auto *tracker = read->tracker;
        std::array<char, 65536> buffer;
        while (true) {
            const auto got = ::read(read->fd, buffer.data(), buffer.size());
            if (got > 0) {
                const auto size = static_cast<std::size_t>(got);
                tracker->bytes += size;
                if (tracker->bytes > tracker->max_bytes && !read->too_big) {
                    // Keep reading until the app is done, since closing early
                    // could end an app that does not expect it.
                    read->too_big = true;
                    tracker->bytes -= read->data.size() + size;
                    std::string().swap(read->data);
                } else if (read->too_big) {
                    tracker->bytes -= size;
                } else {
                    read->data.append(buffer.data(), size);
                }
                continue;
            }
            if (got < 0 && errno == EINTR)
                continue;
            if (got < 0 && errno == EAGAIN && !(mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)))
                return 0;
            break;
        }
        read->done = true;
        remove_source(read->io);
        close_fd(read->fd);
        tracker->check_complete();
        return 0;
    }

    static int expired(void *data) noexcept {
        auto *tracker = static_cast<Tracker *>(data);
        remove_source(tracker->timer);
        // What did not arrive in time is not kept.
        for (auto &read : tracker->reads) {
            if (!read->done) {
                remove_source(read->io);
                close_fd(read->fd);
                read->done = read->too_big = true;
            }
        }
        tracker->check_complete();
        return 0;
    }

    void check_complete() noexcept {
        if (complete || !std::ranges::all_of(reads, [](const auto &read) { return read->done; }))
            return;
        remove_source(timer);
        auto kept = std::make_shared<Snapshot>();
        for (auto &read : reads) {
            if (!read->too_big && !read->data.empty())
                kept->emplace_back(std::move(read->type), std::move(read->data));
        }
        reads.clear();
        snapshot = std::move(kept);
        complete = true;
        if (orphaned)
            schedule_install();
    }

    void schedule_install() noexcept {
        if (!idle)
            idle = wl_event_loop_add_idle(loop, install, this);
    }

    static void handle_tracked_destroy(wl_listener *listener, void *) noexcept {
        Tracker *tracker = wl_container_of(listener, tracker, tracked_destroy);
        // The seat forgets a source that goes away by itself before we hear
        // of it. One that was replaced or cleared is still current here.
        const bool gone = Kind::current(tracker->seat) == nullptr;
        wl_list_remove(&tracker->tracked_destroy.link);
        wl_list_init(&tracker->tracked_destroy.link);
        if (!gone) {
            tracker->reset();
            return;
        }
        tracker->orphaned = true;
        if (tracker->complete)
            tracker->schedule_install();
    }

    static void install(void *data) noexcept {
        auto *tracker = static_cast<Tracker *>(data);
        tracker->idle = nullptr;
        auto snapshot = std::move(tracker->snapshot);
        const auto kept_serial = tracker->serial;
        tracker->reset();
        if (!snapshot || snapshot->empty() || Kind::current(tracker->seat))
            return;
        auto *own = new OwnSource<Kind>{};
        OwnImpl<Kind>::init(&own->base);
        own->data = new OwnData<Kind>{tracker, snapshot};
        for (const auto &[type, _] : *snapshot) {
            auto **slot = static_cast<char **>(wl_array_add(&own->base.mime_types, sizeof(char *)));
            char *copy = slot ? strdup(type.c_str()) : nullptr;
            if (!copy) {
                if (slot)
                    own->base.mime_types.size -= sizeof(char *);
                continue;
            }
            *slot = copy;
        }
        tracker->own = own;
        // The original serial, so a copy made since then is not refused.
        Kind::set(tracker->seat, &own->base, kept_serial);
    }

    static void handle_changed(wl_listener *listener, void *) noexcept {
        Tracker *tracker = wl_container_of(listener, tracker, changed);
        tracker->handle_change();
    }

    wl_event_loop *loop;
    wlr_seat *seat;
    Writers &writers;
    bool enabled = false;
    std::size_t max_bytes = 0;
    std::chrono::milliseconds timeout{0};
    wl_listener changed;
    wl_listener tracked_destroy;
    typename Kind::Source *tracked = nullptr;
    std::uint32_t serial = 0;
    std::vector<std::unique_ptr<Read>> reads;
    std::size_t bytes = 0;
    std::shared_ptr<Snapshot> snapshot;
    bool complete = false;
    bool orphaned = false;
    wl_event_source *timer = nullptr;
    wl_event_source *idle = nullptr;
    OwnSource<Kind> *own = nullptr;
};

template <class Kind, class Source> void own_send(Source *source, const char *type, int fd) {
    auto *own = reinterpret_cast<OwnSource<Kind> *>(source);
    auto *tracker = own->data->tracker;
    if (!tracker) {
        close(fd);
        return;
    }
    tracker->writers.send(own->data->snapshot, type, fd, tracker->timeout);
}

template <class Kind, class Source> void own_destroy(Source *source) {
    auto *own = reinterpret_cast<OwnSource<Kind> *>(source);
    if (auto *tracker = own->data->tracker; tracker && tracker->own == own)
        tracker->own = nullptr;
    delete own->data;
    delete own;
}

void OwnImpl<ClipboardKind>::send(wlr_data_source *source, const char *type, int32_t fd) {
    own_send<ClipboardKind>(source, type, fd);
}
void OwnImpl<ClipboardKind>::destroy(wlr_data_source *source) {
    own_destroy<ClipboardKind>(source);
}
void OwnImpl<PrimaryKind>::send(wlr_primary_selection_source *source, const char *type, int fd) {
    own_send<PrimaryKind>(source, type, fd);
}
void OwnImpl<PrimaryKind>::destroy(wlr_primary_selection_source *source) {
    own_destroy<PrimaryKind>(source);
}

} // namespace

struct SelectionKeeper::Impl {
    Impl(wl_event_loop *loop, wlr_seat *seat) noexcept
        : writers(loop), clipboard(loop, seat, writers), primary(loop, seat, writers) {
        seat_destroy.notify = handle_seat_destroy;
        wl_signal_add(&seat->events.destroy, &seat_destroy);
    }
    ~Impl() { detach(); }
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    void detach() noexcept {
        if (!attached)
            return;
        attached = false;
        wl_list_remove(&seat_destroy.link);
        clipboard.detach();
        primary.detach();
        writers.clear();
    }

    void apply(const SelectionKeeperOptions &options) noexcept {
        if (!attached)
            return;
        for (auto *limits : {&clipboard.max_bytes, &primary.max_bytes})
            *limits = options.max_bytes;
        clipboard.timeout = primary.timeout = options.timeout;
        clipboard.set_enabled(options.clipboard);
        primary.set_enabled(options.primary);
    }

    static void handle_seat_destroy(wl_listener *listener, void *) noexcept {
        Impl *impl = wl_container_of(listener, impl, seat_destroy);
        impl->detach();
    }

    Writers writers;
    Tracker<ClipboardKind> clipboard;
    Tracker<PrimaryKind> primary;
    wl_listener seat_destroy;
    bool attached = true;
};

std::unique_ptr<SelectionKeeper> SelectionKeeper::create(wl_event_loop *loop, wlr_seat *seat,
                                                         SelectionKeeperOptions options) {
    if (!loop || !seat)
        return nullptr;
    auto keeper =
        std::unique_ptr<SelectionKeeper>(new SelectionKeeper(std::make_unique<Impl>(loop, seat)));
    keeper->set_options(options);
    return keeper;
}

SelectionKeeper::SelectionKeeper(std::unique_ptr<Impl> impl) noexcept : impl_(std::move(impl)) {}

SelectionKeeper::~SelectionKeeper() = default;

void SelectionKeeper::set_options(const SelectionKeeperOptions &options) noexcept {
    impl_->apply(options);
}

bool SelectionKeeper::clipboard_ready() const noexcept {
    return impl_->clipboard.ready();
}

bool SelectionKeeper::primary_ready() const noexcept {
    return impl_->primary.ready();
}

} // namespace seaside
