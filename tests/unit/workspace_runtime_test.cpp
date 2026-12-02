#include "storage_fd.hpp"
#include "test_directory.hpp"
#include "workspace_launch.hpp"

#include <chrono>
#include <fstream>
#include <semaphore>
#include <sys/socket.h>
#include <sys/stat.h>
#include <thread>
#include <wayland-server-core.h>

namespace {
using namespace std::chrono_literals;
namespace fs = std::filesystem;

struct CleanupProbe {
    std::thread::id loop_thread = std::this_thread::get_id();
    std::binary_semaphore entered{0};
    std::binary_semaphore resume{0};
    bool on_worker = false;
    bool timed_out = false;
};
CleanupProbe *probe = nullptr;
bool fail_socketpair = false;

void destroy_display(wl_display *display) {
    wl_display_destroy_clients(display);
    wl_display_destroy(display);
}
using Display = std::unique_ptr<wl_display, decltype(&destroy_display)>;
} // namespace

extern "C" int __real_unlinkat(int, const char *, int);
extern "C" int __real_socketpair(int, int, int, int *);
extern "C" int __wrap_socketpair(int domain, int type, int protocol, int *fds) {
    if (std::exchange(fail_socketpair, false)) {
        errno = EMFILE;
        return -1;
    }
    return __real_socketpair(domain, type, protocol, fds);
}

extern "C" int __wrap_unlinkat(int fd, const char *name, int flags) {
    if (probe && std::string_view(name) == "pause-cleanup") {
        probe->on_worker = std::this_thread::get_id() != probe->loop_thread;
        probe->entered.release();
        if (probe->on_worker) {
            probe->timed_out = !probe->resume.try_acquire_for(5s);
        }
    }
    return __real_unlinkat(fd, name, flags);
}

namespace {
TEST(WorkspaceRuntime, DestroyYieldsAndShutdownDrainsOnlyTheReservedDirectories) {
    seaside::test::Directory base;
    CleanupProbe gate;
    probe = &gate;
    struct ResetProbe {
        ~ResetProbe() { probe = nullptr; }
    } reset;
    // Registered before the cleaner: release the worker only when display
    // teardown has started, with other destroyed clients still in its queue.
    wl_listener shutdown{.link = {}, .notify = [](wl_listener *listener, void *) {
                             wl_list_remove(&listener->link);
                             probe->resume.release();
                         }};
    Display display(wl_display_create(), destroy_display);
    ASSERT_TRUE(display);
    wl_display_add_destroy_listener(display.get(), &shutdown);
    auto connect = [&] {
        return seaside::connect_workspace_client(display.get(), 2, base.path().string());
    };
    auto first = connect();
    ASSERT_TRUE(first);
    const seaside::StorageFd first_fd(first->child_fd);
    auto second = connect();
    ASSERT_TRUE(second);
    const seaside::StorageFd second_fd(second->child_fd);
    auto replaced = connect();
    ASSERT_TRUE(replaced);
    const seaside::StorageFd replaced_fd(replaced->child_fd);
    const fs::path active(first->runtime), queued(second->runtime), old_name(replaced->runtime);
    EXPECT_EQ(fs::status(active).permissions(), fs::perms::owner_all);
    EXPECT_NE(active, queued);
    EXPECT_EQ(seaside::workspace_client(first->client), 2);
    ASSERT_TRUE(std::ofstream(active / "pause-cleanup"));
    ASSERT_TRUE(fs::create_directories(queued / "app" / "cache"));
    ASSERT_TRUE(std::ofstream(queued / "app" / "cache" / "payload"));
    const auto sibling = base.path() / "sibling";
    ASSERT_TRUE(fs::create_directory(sibling));
    ASSERT_TRUE(std::ofstream(sibling / "keep"));
    fs::create_directory_symlink(sibling, queued / "app" / "link");

    // Reach the per-display reservation limit with live clients. Closing just
    // their remote fds does not destroy their wl_clients until dispatch.
    for (int i = 3; i < 64; ++i) {
        auto extra = connect();
        ASSERT_TRUE(extra);
        ASSERT_EQ(close(extra->child_fd), 0);
    }
    auto full = connect();
    ASSERT_FALSE(full);
    EXPECT_EQ(full.error(), EBUSY);
    wl_client_destroy(first->client);
    ASSERT_TRUE(gate.entered.try_acquire_for(2s));
    EXPECT_TRUE(gate.on_worker);
    wl_display_destroy_clients(display.get());
    full = connect();
    ASSERT_FALSE(full);
    EXPECT_EQ(full.error(), EBUSY);
    const auto moved = base.path() / "moved";
    fs::rename(old_name, moved);
    ASSERT_TRUE(fs::create_directory(old_name));
    ASSERT_TRUE(std::ofstream(old_name / "keep"));
    EXPECT_TRUE(fs::exists(queued / "app" / "cache" / "payload"));
    display.reset();

    EXPECT_FALSE(gate.timed_out);
    EXPECT_FALSE(fs::exists(active));
    EXPECT_FALSE(fs::exists(queued));
    EXPECT_TRUE(fs::exists(sibling / "keep"));
    EXPECT_TRUE(fs::exists(old_name / "keep"));
    EXPECT_TRUE(fs::is_directory(moved));
}

TEST(WorkspaceRuntime, FailedConnectionReturnsItsPrivateDirectoryForCleanup) {
    seaside::test::Directory base;
    Display display(wl_display_create(), destroy_display);
    ASSERT_TRUE(display);
    fail_socketpair = true;
    auto connection = seaside::connect_workspace_client(display.get(), 2, base.path().string());
    ASSERT_FALSE(connection);
    EXPECT_EQ(connection.error(), EMFILE);
    display.reset();
    EXPECT_TRUE(fs::is_empty(base.path()));
}

TEST(WorkspaceRuntime, RestrictiveUmaskRollsBackTheNewDirectoryAndItsReservation) {
    seaside::test::Directory base;
    Display display(wl_display_create(), destroy_display);
    ASSERT_TRUE(display);
    {
        struct RestoreUmask {
            mode_t previous = umask(0777);
            ~RestoreUmask() { umask(previous); }
        } mask;
        for (int i = 0; i < 65; ++i) {
            auto denied = seaside::connect_workspace_client(display.get(), 2, base.path().string());
            ASSERT_FALSE(denied);
            ASSERT_EQ(denied.error(), EACCES);
        }
    }
    EXPECT_TRUE(fs::is_empty(base.path()));
    auto live = seaside::connect_workspace_client(display.get(), 2, base.path().string());
    ASSERT_TRUE(live);
    const seaside::StorageFd child(live->child_fd);
    display.reset();
    EXPECT_TRUE(fs::is_empty(base.path()));
}
} // namespace
