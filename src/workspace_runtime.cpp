#include "workspace_runtime.hpp"

#include "storage_fd.hpp"

#include <algorithm>
#include <cerrno>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <linux/openat2.h>
#include <list>
#include <mutex>
#include <optional>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <thread>
#include <vector>
#include <wayland-server-core.h>

namespace seaside {
namespace {
struct CloseDirectory {
    void operator()(DIR *dir) const noexcept { closedir(dir); }
};
using Directory = std::unique_ptr<DIR, CloseDirectory>;

Directory open_directory(int parent, const char *name) noexcept {
    const open_how how{.flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC,
                       .mode = 0,
                       .resolve = RESOLVE_BENEATH | RESOLVE_NO_SYMLINKS | RESOLVE_NO_XDEV};
    const int fd = static_cast<int>(syscall(SYS_openat2, parent, name, &how, sizeof(how)));
    if (fd < 0) {
        return {};
    }
    Directory directory(fdopendir(fd));
    if (!directory) {
        const int error = errno;
        close(fd);
        errno = error;
    }
    return directory;
}

bool still_named(int parent, const char *name, const struct stat &owned) noexcept {
    // Linux has no unlink-by-inode operation. A concurrent rename can race the
    // final empty-directory unlink, but traversal stays on pinned descriptors.
    struct stat current{};
    return fstatat(parent, name, &current, AT_SYMLINK_NOFOLLOW) == 0 &&
           current.st_dev == owned.st_dev && current.st_ino == owned.st_ino;
}

bool still_named(int parent, const char *name, DIR *directory) noexcept {
    struct stat owned{};
    const int fd = dirfd(directory);
    return fd >= 0 && fstat(fd, &owned) == 0 && still_named(parent, name, owned);
}

struct RuntimeDirectory {
    explicit RuntimeDirectory(const std::string &base)
        : path(base + "/launch-XXXXXX"), leaf(base.size() + 1),
          parent(open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW)) {}

    std::string path;
    std::size_t leaf;
    StorageFd parent;
    Directory root;

    bool remove() noexcept try {
        if (!still_named(parent.get(), path.c_str() + leaf, root.get())) {
            return false;
        }
        struct Level {
            std::string name;
            Directory directory;
        };
        std::vector<Level> stack;
        stack.push_back({path.substr(leaf), std::move(root)});
        while (!stack.empty()) {
            auto &level = stack.back();
            const int fd = dirfd(level.directory.get());
            if (fd < 0) {
                return false;
            }
            errno = 0;
            if (const auto *entry = readdir(level.directory.get())) {
                const std::string_view name(entry->d_name);
                if (name == "." || name == ".." || unlinkat(fd, entry->d_name, 0) == 0 ||
                    errno == ENOENT) {
                    continue;
                }
                if (errno != EISDIR && errno != EPERM) {
                    return false;
                }
                auto child = open_directory(fd, entry->d_name);
                if (!child) {
                    return false;
                }
                stack.push_back({entry->d_name, std::move(child)});
                continue;
            }
            if (errno) {
                return false;
            }
            const int enclosing =
                stack.size() == 1 ? parent.get() : dirfd(stack[stack.size() - 2].directory.get());
            if (enclosing < 0 ||
                !still_named(enclosing, level.name.c_str(), level.directory.get()) ||
                unlinkat(enclosing, level.name.c_str(), AT_REMOVEDIR) != 0) {
                return false;
            }
            stack.pop_back();
        }
        return true;
    } catch (...) {
        return false;
    }
};

// WorkQueue may cancel queued jobs on shutdown. Every created runtime instead
// brings its own queue node, which can be transferred even if allocation fails.
class RuntimeCleanup {
  public:
    static RuntimeCleanup &for_display(wl_display *display) {
        if (auto *listener = wl_display_get_destroy_listener(display, destroy)) {
            return *reinterpret_cast<Registration *>(listener)->owner;
        }
        auto *cleanup = new RuntimeCleanup;
        wl_display_add_destroy_listener(display, &cleanup->registration_.listener);
        return *cleanup;
    }

    bool reserve() {
        std::lock_guard lock(mutex_);
        if (outstanding_ >= 64) {
            return false;
        }
        ++outstanding_;
        return true;
    }

    void release() noexcept {
        std::lock_guard lock(mutex_);
        --outstanding_;
    }

    void retire(std::list<RuntimeDirectory> &directory) noexcept {
        {
            std::lock_guard lock(mutex_);
            pending_.splice(pending_.end(), directory);
        }
        ready_.notify_one();
    }

  private:
    struct Registration {
        wl_listener listener;
        RuntimeCleanup *owner;
    } registration_{{.link = {}, .notify = destroy}, this};

    static void destroy(wl_listener *listener, void *) noexcept {
        auto *owner = reinterpret_cast<Registration *>(listener)->owner;
        wl_list_remove(&listener->link);
        delete owner;
    }

    void run(std::stop_token stop) noexcept {
        for (;;) {
            std::list<RuntimeDirectory> next;
            {
                std::unique_lock lock(mutex_);
                ready_.wait(lock, stop, [&] { return !pending_.empty(); });
                if (pending_.empty()) {
                    return;
                }
                next.splice(next.end(), pending_, pending_.begin());
            }
            if (!next.front().remove()) {
                std::fprintf(stderr, "seaside: could not remove private runtime %s\n",
                             next.front().path.c_str());
            }
            next.clear();
            release();
        }
    }

    std::mutex mutex_;
    std::condition_variable_any ready_;
    std::list<RuntimeDirectory> pending_;
    std::size_t outstanding_ = 0; // creation, live connections, queued and running cleanup
    // Display teardown follows wl_display_destroy_clients. jthread's stop
    // wakes the waiter, and run drains all accepted directories before join.
    std::jthread worker_{[this](std::stop_token stop) { run(stop); }};
};

struct CreationRollback {
    RuntimeCleanup &cleanup;
    RuntimeDirectory &directory;
    std::optional<struct stat> identity;
    bool committed = false;

    ~CreationRollback() {
        if (!committed) {
            // No client has received this path. A single rmdir is sufficient,
            // including when the umask prevents opening the new directory.
            const char *name = directory.path.c_str() + directory.leaf;
            if (identity && still_named(directory.parent.get(), name, *identity) &&
                unlinkat(directory.parent.get(), name, AT_REMOVEDIR) < 0 && errno != ENOENT) {
                std::fprintf(stderr, "seaside: could not roll back private runtime %s\n",
                             directory.path.c_str());
            }
            cleanup.release();
        }
    }
};
} // namespace

struct WorkspaceRuntime::Entry {
    RuntimeCleanup &cleanup;
    std::list<RuntimeDirectory> directory;
};

std::expected<WorkspaceRuntime, int> WorkspaceRuntime::create(wl_display *display,
                                                              std::string parent) {
    auto &cleanup = RuntimeCleanup::for_display(display);
    auto entry = std::make_unique<Entry>(cleanup, std::list<RuntimeDirectory>{});
    auto &directory = entry->directory.emplace_back(parent);
    const int parent_fd = directory.parent.get();
    struct stat base{};
    if (parent_fd < 0 || fstat(parent_fd, &base) < 0) {
        return std::unexpected(errno);
    }
    if (base.st_uid != getuid() || (base.st_mode & 0777) != 0700) {
        return std::unexpected(EACCES);
    }
    // Create relative to the pinned parent and expose the normal runtime
    // pathname to the child. Only the generated suffix is copied afterwards.
    auto pattern = "/proc/self/fd/" + std::to_string(parent_fd) + "/launch-XXXXXX";
    if (!cleanup.reserve()) {
        return std::unexpected(EBUSY);
    }
    CreationRollback rollback{cleanup, directory, std::nullopt};
    if (!mkdtemp(pattern.data())) {
        return std::unexpected(errno);
    }
    std::copy_n(pattern.end() - 6, 6, directory.path.end() - 6);
    const char *name = directory.path.c_str() + directory.leaf;
    struct stat created{};
    int result;
    do {
        result = fstatat(parent_fd, name, &created, AT_SYMLINK_NOFOLLOW);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
        const int error = errno;
        if (error != ENOENT) {
            std::fprintf(stderr, "seaside: could not identify private runtime %s\n",
                         directory.path.c_str());
        }
        return std::unexpected(error);
    }
    if (!S_ISDIR(created.st_mode) || created.st_uid != getuid()) {
        return std::unexpected(ESTALE);
    }
    rollback.identity = created;
    if ((created.st_mode & 0777) != 0700) {
        return std::unexpected(EACCES);
    }
    directory.root = open_directory(parent_fd, name);
    if (!directory.root) {
        return std::unexpected(errno);
    }
    struct stat pinned{};
    const int root_fd = dirfd(directory.root.get());
    if (root_fd < 0 || fstat(root_fd, &pinned) < 0 || pinned.st_dev != created.st_dev ||
        pinned.st_ino != created.st_ino || !still_named(AT_FDCWD, directory.path.c_str(), pinned)) {
        return std::unexpected(ESTALE);
    }
    WorkspaceRuntime runtime;
    rollback.committed = true;
    runtime.entry_.reset(entry.release());
    return runtime;
}

std::string_view WorkspaceRuntime::path() const noexcept {
    return entry_ ? std::string_view(entry_->directory.front().path) : std::string_view{};
}

void WorkspaceRuntime::Retire::operator()(Entry *entry) const noexcept {
    entry->cleanup.retire(entry->directory);
    delete entry;
}

} // namespace seaside
