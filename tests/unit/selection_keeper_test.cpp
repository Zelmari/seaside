#include "selection_keeper.hpp"
#include "test_loop.hpp"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <gtest/gtest.h>
#include <map>
#include <string>
#include <unistd.h>
#include <vector>

extern "C" {
#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>
}

namespace seaside {
namespace {

// Stands in for an app's selection. It answers each request right away, or
// holds on to it until the test answers.
struct AppSource {
    wlr_data_source base;
    std::map<std::string, std::string> *data;
    bool hold;
    std::vector<std::pair<std::string, int>> *held;
};

struct AppPrimary {
    wlr_primary_selection_source base;
    std::map<std::string, std::string> *data;
};

void answer(const std::map<std::string, std::string> &data, const char *type, int fd) {
    if (auto found = data.find(type); found != data.end()) {
        EXPECT_EQ(write(fd, found->second.data(), found->second.size()),
                  static_cast<ssize_t>(found->second.size()));
    }
    close(fd);
}

void app_send(wlr_data_source *source, const char *type, int32_t fd) {
    auto *app = reinterpret_cast<AppSource *>(source);
    if (app->hold)
        app->held->emplace_back(type, fd);
    else
        answer(*app->data, type, fd);
}

void app_destroy(wlr_data_source *source) {
    delete reinterpret_cast<AppSource *>(source);
}

constexpr wlr_data_source_impl app_impl = {.send = app_send,
                                           .accept = nullptr,
                                           .destroy = app_destroy,
                                           .dnd_drop = nullptr,
                                           .dnd_finish = nullptr,
                                           .dnd_action = nullptr};

void primary_send(wlr_primary_selection_source *source, const char *type, int fd) {
    answer(*reinterpret_cast<AppPrimary *>(source)->data, type, fd);
}

void primary_destroy(wlr_primary_selection_source *source) {
    delete reinterpret_cast<AppPrimary *>(source);
}

constexpr wlr_primary_selection_source_impl primary_impl = {.send = primary_send,
                                                            .destroy = primary_destroy};

template <class Source>
void offer(Source &source, const std::map<std::string, std::string> &data,
           const std::vector<std::string> &extra = {}) {
    const auto add = [&](const std::string &type) {
        auto **slot = static_cast<char **>(wl_array_add(&source.mime_types, sizeof(char *)));
        *slot = strdup(type.c_str());
    };
    for (const auto &[type, _] : data)
        add(type);
    for (const auto &type : extra)
        add(type);
}

std::vector<std::string> types_of(const wl_array &array) {
    std::vector<std::string> types;
    for (std::size_t i = 0; i < array.size / sizeof(char *); ++i)
        types.emplace_back(static_cast<char **>(array.data)[i]);
    return types;
}

class SelectionKeeperTest : public testing::Test {
  protected:
    void SetUp() override {
        display_ = wl_display_create();
        ASSERT_NE(display_, nullptr);
        loop_ = wl_display_get_event_loop(display_);
        seat_ = wlr_seat_create(display_, "seat0");
        ASSERT_NE(seat_, nullptr);
    }

    void TearDown() override {
        keeper_.reset();
        wl_display_destroy(display_);
    }

    void keep(SelectionKeeperOptions options = {}) {
        keeper_ = SelectionKeeper::create(loop_, seat_, options);
        ASSERT_NE(keeper_, nullptr);
    }

    template <class Condition> bool run_until(Condition condition) {
        for (int i = 0; i < 2000 && !condition(); ++i) {
            if (wl_event_loop_dispatch(loop_, 10) < 0)
                return false;
        }
        return condition();
    }

    AppSource *copy(std::map<std::string, std::string> data, std::vector<std::string> extra = {},
                    bool hold = false) {
        data_.push_back(std::make_unique<std::map<std::string, std::string>>(std::move(data)));
        auto *source = new AppSource{{}, data_.back().get(), hold, &held_};
        wlr_data_source_init(&source->base, &app_impl);
        offer(source->base, *source->data, extra);
        wlr_seat_set_selection(seat_, &source->base, wl_display_next_serial(display_));
        return source;
    }

    // What a paste of this type receives from the current clipboard.
    std::string paste(const char *type) {
        int fds[2];
        EXPECT_EQ(pipe2(fds, O_CLOEXEC | O_NONBLOCK), 0);
        wlr_data_source_send(seat_->selection_source, type, fds[1]);
        return drain(fds[0]);
    }

    std::string drain(int fd) {
        std::string got;
        bool done = false;
        run_until([&] {
            char buffer[4096];
            while (true) {
                const auto n = read(fd, buffer, sizeof buffer);
                if (n > 0) {
                    got.append(buffer, static_cast<std::size_t>(n));
                    continue;
                }
                done = n == 0;
                return done;
            }
        });
        close(fd);
        EXPECT_TRUE(done);
        return got;
    }

    void flush() {
        for (int i = 0; i < 5; ++i)
            wl_event_loop_dispatch(loop_, 0);
    }

    wl_display *display_ = nullptr;
    wl_event_loop *loop_ = nullptr;
    wlr_seat *seat_ = nullptr;
    std::unique_ptr<SelectionKeeper> keeper_;
    std::vector<std::unique_ptr<std::map<std::string, std::string>>> data_;
    std::vector<std::pair<std::string, int>> held_;
};

TEST(SelectionKeeperTypes, KeepsTextOneImageAndFiles) {
    const std::vector<std::string> offered = {
        "text/html", "image/bmp",    "text/plain;charset=utf-8",     "UTF8_STRING",
        "image/png", "SAVE_TARGETS", "x-special/gnome-copied-files", "application/x-thing",
        "text/html"};
    EXPECT_EQ(kept_selection_types(offered),
              (std::vector<std::string>{"text/html", "text/plain;charset=utf-8", "UTF8_STRING",
                                        "x-special/gnome-copied-files", "image/png"}));
    const std::vector<std::string> jpeg = {"image/jpeg", "image/webp"};
    EXPECT_EQ(kept_selection_types(jpeg), std::vector<std::string>{"image/jpeg"});
    const std::vector<std::string> secret = {"text/plain", "x-kde-passwordManagerHint"};
    EXPECT_TRUE(kept_selection_types(secret).empty());
}

TEST_F(SelectionKeeperTest, OffersTheCopyOnceItsAppCloses) {
    keep();
    auto *app = copy({{"text/plain;charset=utf-8", "hello"}, {"image/png", "PNG"}},
                     {"application/x-unkept"});
    const auto serial = seat_->selection_serial;
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    // Still the app's own selection until it goes away.
    EXPECT_EQ(seat_->selection_source, &app->base);
    wlr_data_source_destroy(&app->base);
    ASSERT_TRUE(run_until([&] { return seat_->selection_source != nullptr; }));
    EXPECT_EQ(seat_->selection_serial, serial);
    EXPECT_EQ(types_of(seat_->selection_source->mime_types),
              (std::vector<std::string>{"text/plain;charset=utf-8", "image/png"}));
    EXPECT_EQ(paste("text/plain;charset=utf-8"), "hello");
    EXPECT_EQ(paste("image/png"), "PNG");
    EXPECT_EQ(paste("application/x-unkept"), "");

    // A new copy replaces the kept one, and is kept in turn.
    auto *next = copy({{"text/plain", "next"}});
    EXPECT_EQ(seat_->selection_source, &next->base);
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    wlr_data_source_destroy(&next->base);
    ASSERT_TRUE(run_until([&] { return seat_->selection_source != nullptr; }));
    EXPECT_EQ(paste("text/plain"), "next");
}

TEST_F(SelectionKeeperTest, WaitsForAnAppThatClosesWhileSending) {
    keep();
    auto *app = copy({{"text/plain", "slow"}}, {}, true);
    ASSERT_TRUE(run_until([&] { return !held_.empty(); }));
    wlr_data_source_destroy(&app->base);
    flush();
    EXPECT_EQ(seat_->selection_source, nullptr);
    auto [type, fd] = held_.front();
    EXPECT_EQ(type, "text/plain");
    answer(*data_.back(), type.c_str(), fd);
    ASSERT_TRUE(run_until([&] { return seat_->selection_source != nullptr; }));
    EXPECT_EQ(paste("text/plain"), "slow");
}

TEST_F(SelectionKeeperTest, LeavesAClearedClipboardEmpty) {
    keep();
    copy({{"text/plain", "gone"}});
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    // The app clears the clipboard itself, as password managers do.
    wlr_seat_set_selection(seat_, nullptr, wl_display_next_serial(display_));
    flush();
    EXPECT_EQ(seat_->selection_source, nullptr);
}

TEST_F(SelectionKeeperTest, LeavesOutSecretsAndLargeCopies) {
    keep({.max_bytes = 8});
    auto *secret = copy({{"text/plain", "hunter2"}}, {"x-kde-passwordManagerHint"});
    flush();
    wlr_data_source_destroy(&secret->base);
    flush();
    EXPECT_EQ(seat_->selection_source, nullptr);

    auto *large = copy({{"text/plain", "more than eight bytes"}});
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    wlr_data_source_destroy(&large->base);
    flush();
    EXPECT_EQ(seat_->selection_source, nullptr);
}

TEST_F(SelectionKeeperTest, GivesUpOnAnAppThatNeverSends) {
    keep({.timeout = std::chrono::milliseconds(50)});
    auto *app = copy({{"text/plain", "never"}}, {}, true);
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    wlr_data_source_destroy(&app->base);
    flush();
    EXPECT_EQ(seat_->selection_source, nullptr);
    for (auto &[_, fd] : held_)
        close(fd);
}

TEST_F(SelectionKeeperTest, OffTurnsKeepingOff) {
    keep({.clipboard = false});
    auto *app = copy({{"text/plain", "off"}});
    flush();
    wlr_data_source_destroy(&app->base);
    flush();
    EXPECT_EQ(seat_->selection_source, nullptr);

    // Turning it on takes a copy of the current clipboard.
    copy({{"text/plain", "on"}});
    keeper_->set_options({});
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    wlr_data_source_destroy(seat_->selection_source);
    ASSERT_TRUE(run_until([&] { return seat_->selection_source != nullptr; }));
    EXPECT_EQ(paste("text/plain"), "on");
}

TEST_F(SelectionKeeperTest, KeepsThePrimarySelectionOnlyWhenAsked) {
    std::map<std::string, std::string> data = {{"text/plain", "primary"}};
    const auto select = [&] {
        auto *source = new AppPrimary{{}, &data};
        wlr_primary_selection_source_init(&source->base, &primary_impl);
        offer(source->base, data);
        wlr_seat_set_primary_selection(seat_, &source->base, wl_display_next_serial(display_));
        return source;
    };
    keep();
    auto *first = select();
    flush();
    EXPECT_FALSE(keeper_->primary_ready());
    wlr_primary_selection_source_destroy(&first->base);
    flush();
    EXPECT_EQ(seat_->primary_selection_source, nullptr);

    keeper_->set_options({.primary = true});
    auto *second = select();
    ASSERT_TRUE(run_until([&] { return keeper_->primary_ready(); }));
    wlr_primary_selection_source_destroy(&second->base);
    ASSERT_TRUE(run_until([&] { return seat_->primary_selection_source != nullptr; }));
    int fds[2];
    ASSERT_EQ(pipe2(fds, O_CLOEXEC | O_NONBLOCK), 0);
    wlr_primary_selection_source_send(seat_->primary_selection_source, "text/plain", fds[1]);
    EXPECT_EQ(drain(fds[0]), "primary");
}

TEST_F(SelectionKeeperTest, StopsWithTheSeat) {
    keep();
    auto *app = copy({{"text/plain", "seat"}});
    ASSERT_TRUE(run_until([&] { return keeper_->clipboard_ready(); }));
    wlr_data_source_destroy(&app->base);
    ASSERT_TRUE(run_until([&] { return seat_->selection_source != nullptr; }));
    // The seat goes first and takes the kept source with it.
    wlr_seat_destroy(seat_);
    keeper_.reset();
}

} // namespace
} // namespace seaside
