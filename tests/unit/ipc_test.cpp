#include "ipc.hpp"
#include "ipc_protocol.hpp"
#include "test_directory.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <gtest/gtest.h>
#include <limits>
#include <map>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <wayland-server-core.h>

namespace seaside {
namespace {

std::string request(std::uint64_t id, std::string_view method = "query.status",
                    IpcJson params = IpcJson::object()) {
    return IpcJson{{"v", 1}, {"id", id}, {"method", method}, {"params", std::move(params)}}.dump() +
           '\n';
}

class IpcFixture : public ::testing::Test {
  protected:
    void SetUp() override {
        if (const char *value = std::getenv("XDG_RUNTIME_DIR")) {
            previous_runtime = value;
        }
        ASSERT_EQ(setenv("XDG_RUNTIME_DIR", runtime.path().c_str(), 1), 0);
        ASSERT_NE(loop, nullptr);
        auto created = make_server("wayland-11");
        ASSERT_TRUE(created) << created.error();
        server = std::move(*created);
    }

    void TearDown() override {
        for (const auto &[fd, unread] : clients) {
            close(fd);
        }
        server.reset();
        if (loop) {
            wl_event_loop_destroy(loop);
        }
        if (previous_runtime) {
            EXPECT_EQ(setenv("XDG_RUNTIME_DIR", previous_runtime->c_str(), 1), 0);
        } else {
            EXPECT_EQ(unsetenv("XDG_RUNTIME_DIR"), 0);
        }
    }

    auto make_server(std::string_view display, IpcServer::DeferredHandler deferred = {})
        -> std::expected<std::unique_ptr<IpcServer>, std::string> {
        return IpcServer::create(
            loop, display,
            [this](std::string_view method, const IpcJson &params) -> IpcResult {
                ++calls;
                if (method == "query.windows") {
                    return IpcJson{{"windows", std::string(ipc::record_limit, 'x')}};
                }
                if (method == "action.exit") {
                    return IpcJson{{"accepted", true}, {"changed", true}};
                }
                if (method == "action.workspace_select") {
                    server->event("workspace.changed", {{"workspace_id", params["workspace_id"]}});
                }
                return IpcJson{{"method", method}, {"params", params}};
            },
            [this] { ++exits; }, std::move(deferred));
    }

    int connect_to(std::string_view path = {}) {
        const auto address = ipc::address(path.empty() ? server->path() : path);
        if (!address) {
            ADD_FAILURE() << address.error();
            return -1;
        }
        const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (fd < 0 ||
            connect(fd, reinterpret_cast<const sockaddr *>(&*address), sizeof(*address))) {
            ADD_FAILURE() << "Connect to test socket, errno " << errno;
            if (fd >= 0) {
                close(fd);
            }
            return -1;
        }
        clients.emplace(fd, std::string{});
        return fd;
    }

    void send_all(int fd, std::string_view bytes) {
        for (int rounds = 0; !bytes.empty() && rounds < 200; ++rounds) {
            const auto sent = send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (sent > 0) {
                bytes.remove_prefix(static_cast<std::size_t>(sent));
            } else if (sent < 0) {
                ASSERT_EQ(errno, EAGAIN);
                ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
            } else {
                FAIL() << "Test socket made no send progress";
            }
        }
        ASSERT_TRUE(bytes.empty());
    }

    IpcJson receive(int fd) {
        auto &wire = clients.at(fd);
        for (int rounds = 0; rounds < 400; ++rounds) {
            if (auto newline = wire.find('\n'); newline != std::string::npos) {
                auto response =
                    IpcJson::parse(std::string_view(wire).substr(0, newline), nullptr, false);
                wire.erase(0, newline + 1);
                return response;
            }
            EXPECT_EQ(wl_event_loop_dispatch(loop, 1), 0);
            std::array<char, 8192> bytes;
            const auto size = recv(fd, bytes.data(), bytes.size(), 0);
            if (size > 0) {
                wire.append(bytes.data(), static_cast<std::size_t>(size));
            } else if (size == 0 || errno != EAGAIN) {
                break;
            }
        }
        ADD_FAILURE() << "IPC record was not returned";
        return IpcJson::object();
    }

    test::Directory runtime;
    std::optional<std::string> previous_runtime;
    wl_event_loop *loop = wl_event_loop_create();
    std::unique_ptr<IpcServer> server;
    std::map<int, std::string> clients;
    int calls = 0;
    int exits = 0;
};

TEST_F(IpcFixture, PrivateSocketNamesSeparateInstancesAndCleanUp) {
    struct stat directory{};
    ASSERT_EQ(stat((runtime.path() / "seaside").c_str(), &directory), 0);
    EXPECT_EQ(directory.st_mode & 0777, 0700);
    struct stat endpoint{};
    ASSERT_EQ(stat(server->path().c_str(), &endpoint), 0);
    EXPECT_EQ(endpoint.st_mode & 0777, 0600);
    EXPECT_FALSE(make_server("wayland-11"));
    auto other = make_server("wayland-12");
    ASSERT_TRUE(other) << other.error();
    const auto other_path = (*other)->path();
    EXPECT_NE(server->path(), other_path);
    const int fd = connect_to(other_path);
    ASSERT_GE(fd, 0);
    send_all(fd, request(1));
    EXPECT_EQ(receive(fd)["ok"], true);
    other->reset();
    EXPECT_FALSE(std::filesystem::exists(other_path));
    EXPECT_FALSE(std::filesystem::exists(other_path + ".lock"));
    EXPECT_TRUE(std::filesystem::exists(server->path()));
}

TEST_F(IpcFixture, RemovesStaleSocketsAndRejectsUnsafeDirectories) {
    const auto path = ipc::runtime_path("wayland-stale");
    ASSERT_TRUE(path);
    const auto address = ipc::address(*path);
    ASSERT_TRUE(address);
    const int stale = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    ASSERT_GE(stale, 0);
    EXPECT_EQ(bind(stale, reinterpret_cast<const sockaddr *>(&*address), sizeof(*address)), 0);
    EXPECT_EQ(close(stale), 0);
    ASSERT_TRUE(std::filesystem::exists(*path));
    auto service = make_server("wayland-stale");
    ASSERT_TRUE(service) << service.error();
    ASSERT_EQ(chmod((runtime.path() / "seaside").c_str(), 0755), 0);
    EXPECT_FALSE(make_server("wayland-unsafe"));
    ASSERT_EQ(chmod((runtime.path() / "seaside").c_str(), 0700), 0);
}

TEST_F(IpcFixture, ReassemblesSplitAndCoalescedRecordsAndRejectsInflightDuplicateIds) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    const auto first = request(10);
    send_all(fd, std::string_view(first).substr(0, 10));
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    EXPECT_EQ(calls, 0);
    send_all(fd, first.substr(10) + request(10) + request(11));
    EXPECT_EQ(receive(fd)["ok"], true);
    EXPECT_EQ(receive(fd)["error"]["code"], "invalid_request");
    EXPECT_EQ(receive(fd)["id"], 11);
    EXPECT_EQ(calls, 2);
    send_all(fd, request(10));
    EXPECT_EQ(receive(fd)["ok"], true);
}

TEST_F(IpcFixture, BufferedDuplicateCannotRepeatActionAcrossSlicesButNewRequestCanReuseId) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    const auto action = request(1, "action.workspace_select", {{"workspace_id", 2}});
    // The fifth request is beyond the dispatch budget. The sixth has already
    // started in the same recv; only the seventh starts after the first reply.
    send_all(fd, action + request(2) + request(3) + request(4) + action + action.substr(0, 10));
    EXPECT_EQ(receive(fd)["id"], 1);
    send_all(fd, action.substr(10) + action);
    for (int id = 2; id <= 4; ++id) {
        EXPECT_EQ(receive(fd)["id"], id);
    }
    for (int i = 0; i < 2; ++i) {
        auto duplicate = receive(fd);
        EXPECT_EQ(duplicate["id"], 1);
        EXPECT_EQ(duplicate["error"]["code"], "invalid_request");
    }
    EXPECT_EQ(receive(fd)["ok"], true);
    EXPECT_EQ(calls, 5);
}

TEST_F(IpcFixture, ReadsRequestsWhileLargeReplyIsOnlyPartlyWritten) {
    int handled = 0;
    const std::string payload(128 * 1024, 'x');
    server->on_automation(
        [&](int peer, std::string_view, const IpcJson &) -> IpcResult {
            const int size = 4096;
            EXPECT_EQ(setsockopt(peer, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)), 0);
            ++handled;
            return IpcJson(payload);
        },
        {});
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    const auto action = request(1, "automation.status");
    send_all(fd, action);
    int waiting = 0;
    for (int round = 0; !waiting && round < 10; ++round) {
        ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
        ASSERT_EQ(ioctl(fd, FIONREAD, &waiting), 0);
    }
    ASSERT_GT(waiting, 0);
    ASSERT_LT(static_cast<std::size_t>(waiting), payload.size());
    send_all(fd, action + request(2));
    // Leave the send buffer full until the independent action has executed.
    for (int round = 0; !calls && round < 10; ++round) {
        ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
    }
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(receive(fd)["result"], payload);
    EXPECT_EQ(receive(fd)["error"]["code"], "invalid_request");
    EXPECT_EQ(receive(fd)["id"], 2);
    EXPECT_EQ(handled, 1);
}

TEST_F(IpcFixture, RejectsBadEnvelopesArgumentsAndAbsentMethods) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(fd, "{\"id\":5,\"params\":}\n"
                 "{\"v\":1,\"id\":6,\"method\":\"query.status\",\"params\":{\"x\":1,\"x\":2}}\n"
                 "{\"v\":1,\"id\":7,\"id\":8,\"method\":\"query.status\",\"params\":{}}\n"
                 "{\"v\":1,\"id\":9007199254740992,\"method\":\"query.status\",\"params\":{}}\n"
                 "{\"v\":2,\"id\":9,\"method\":\"query.status\",\"params\":{}}\n" +
                     request(10, "action.exec", {{"shell", "true"}}) +
                     request(11, "action.window_resize", {{"direction", "east"}}) +
                     request(12, "action.workspace_select", {{"workspace_id", true}}) +
                     request(13, "action.workspace_select", {{"workspace_id", 2147483648ULL}}) +
                     request(14, "action.window_resize", {{"delta", 2}}) +
                     request(15, "query.status", {{"unknown", 1}}));
    for (const auto &[id, code] :
         std::array<std::pair<IpcJson, const char *>, 11>{{{5, "invalid_request"},
                                                           {6, "invalid_request"},
                                                           {nullptr, "invalid_request"},
                                                           {nullptr, "invalid_request"},
                                                           {9, "unsupported_version"},
                                                           {10, "unknown_method"},
                                                           {11, "invalid_args"},
                                                           {12, "invalid_args"},
                                                           {13, "invalid_args"},
                                                           {14, "invalid_args"},
                                                           {15, "invalid_args"}}}) {
        auto response = receive(fd);
        EXPECT_EQ(response["id"], id);
        EXPECT_EQ(response["error"]["code"], code);
    }
    EXPECT_EQ(calls, 0);
}

TEST_F(IpcFixture, ValidatesWorkspaceLaunchAndBackgroundMoveArguments) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    const auto invalid = {
        request(1, "action.launch_workspace", {{"workspace_id", 2}, {"argv", IpcJson::array()}}),
        request(2, "action.launch_workspace", {{"workspace_id", 2}, {"argv", {"", "-v"}}}),
        request(3, "action.launch_workspace", {{"workspace_id", 2}, {"argv", {"foot", 1}}}),
        request(4, "action.launch_workspace",
                {{"workspace_id", 2}, {"argv", {std::string("foo\0bar", 7)}}}),
        request(5, "action.window_move_background", {{"workspace_id", 2}}),
        request(6, "action.window_focus"),
        request(7, "action.window_focus", {{"window_id", "42"}}),
    };
    for (const auto &command : invalid) {
        send_all(fd, command);
        EXPECT_EQ(receive(fd)["error"]["code"], "invalid_args");
    }
    EXPECT_EQ(calls, 0);
}

TEST_F(IpcFixture, RejectsRawNulByteOrderMarkAndInvalidUtf8) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    auto nul = request(1);
    nul.insert(nul.size() - 1, "\0ignored", 8);
    send_all(fd, nul + "\xef\xbb\xbf" + request(2) +
                     "{\"id\":3,\"v\":1,\"method\":\"\xff\",\"params\":{}}\n");
    for (int id = 1; id <= 3; ++id) {
        auto response = receive(fd);
        EXPECT_EQ(response["id"], id);
        EXPECT_EQ(response["error"]["code"], "invalid_request");
    }
    EXPECT_EQ(calls, 0);
}

TEST_F(IpcFixture, RejectsExcessNestingAndOversizedRecordsWithBoundedReplies) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    const auto deep =
        "{\"id\":1,\"v\":1,\"method\":\"query.status\",\"params\":{\"x\":" + std::string(16, '[') +
        "0" + std::string(16, ']') + "}}\n";
    send_all(fd, deep);
    const auto nested = receive(fd);
    EXPECT_EQ(nested["id"], 1);
    EXPECT_EQ(nested["error"]["code"], "invalid_request");
    auto maximum = request(2);
    maximum.insert(maximum.size() - 1, ipc::request_limit - maximum.size(), ' ');
    send_all(fd, maximum);
    EXPECT_EQ(receive(fd)["ok"], true);
    send_all(fd, request(3, "query.windows"));
    EXPECT_EQ(receive(fd)["error"]["code"], "response_too_large");
    auto oversized = request(4);
    oversized.resize(ipc::request_limit - 1, ' ');
    oversized[oversized.find('\n')] = ' ';
    send_all(fd, oversized);
    send_all(fd, " ");
    const auto response = receive(fd);
    EXPECT_EQ(response["id"], 4);
    EXPECT_EQ(response["error"]["code"], "invalid_request");
    char byte;
    EXPECT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    EXPECT_EQ(recv(fd, &byte, 1, 0), 0);
}

TEST_F(IpcFixture, CoalescedBurstYieldsToOtherLoopWorkAndDrainsInOrder) {
    struct Probe {
        int handled = 0;
        int seen_by_idle = 0;
    } probe;
    server->on_automation(
        [&](int, std::string_view, const IpcJson &) -> IpcResult {
            if (++probe.handled == 1) {
                EXPECT_NE(wl_event_loop_add_idle(
                              loop,
                              [](void *data) {
                                  auto &probe = *static_cast<Probe *>(data);
                                  probe.seen_by_idle = probe.handled;
                              },
                              &probe),
                          nullptr);
            }
            return IpcJson::object();
        },
        {});
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    std::string burst;
    for (int id = 1; id <= 24; ++id) {
        burst += request(id, "automation.status");
    }
    send_all(fd, burst + R"({"id":25)");
    ASSERT_EQ(shutdown(fd, SHUT_WR), 0);
    for (int id = 1; id <= 24; ++id) {
        EXPECT_EQ(receive(fd)["id"], id);
    }
    auto tail = receive(fd);
    EXPECT_EQ(tail["id"], 25);
    EXPECT_EQ(tail["error"]["code"], "invalid_request");
    EXPECT_GE(probe.seen_by_idle, 1);
    EXPECT_LE(probe.seen_by_idle, 4);
    EXPECT_EQ(probe.handled, 24);
}

TEST_F(IpcFixture, ExpensiveRequestsYieldTheLoopWithinAShortSlice) {
    // Each request costs 150 us. A turn may start one more request after
    // 200 us of work, so no turn serves more than two of them.
    int handled = 0;
    server->on_automation(
        [&](int, std::string_view, const IpcJson &) -> IpcResult {
            const auto start = std::chrono::steady_clock::now();
            while (std::chrono::steady_clock::now() - start < std::chrono::microseconds(150)) {
            }
            ++handled;
            return IpcJson::object();
        },
        {});
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    std::string burst;
    for (int id = 1; id <= 12; ++id) {
        burst += request(id, "automation.status");
    }
    send_all(fd, burst);
    int most = 0;
    for (int turns = 0; handled < 12 && turns < 200; ++turns) {
        const int before = handled;
        ASSERT_EQ(wl_event_loop_dispatch(loop, 5), 0);
        most = std::max(most, handled - before);
    }
    EXPECT_EQ(handled, 12);
    EXPECT_GE(most, 1);
    EXPECT_LE(most, 2);
    for (int id = 1; id <= 12; ++id) {
        EXPECT_EQ(receive(fd)["id"], id);
    }
}

TEST_F(IpcFixture, BufferedPeersYieldBetweenContinuations) {
    struct Probe {
        std::map<int, int> handled;
        std::map<int, int> at_marker;
        bool scheduled = false;
    } probe;
    server->on_automation(
        [&](int peer, std::string_view, const IpcJson &) -> IpcResult {
            ++probe.handled[peer];
            // Make unrelated work ready from inside a continuation, while
            // both peers still have complete records pending in userspace.
            if (!probe.scheduled && probe.handled[peer] == 5) {
                probe.scheduled = true;
                EXPECT_NE(wl_event_loop_add_idle(
                              loop,
                              [](void *data) {
                                  auto &probe = *static_cast<Probe *>(data);
                                  probe.at_marker = probe.handled;
                              },
                              &probe),
                          nullptr);
            }
            return IpcJson::object();
        },
        {});
    const int first = connect_to();
    const int second = connect_to();
    ASSERT_GE(first, 0);
    ASSERT_GE(second, 0);
    std::string burst;
    for (int id = 1; id <= 24; ++id) {
        burst += request(id, "automation.status");
    }
    send_all(first, burst);
    send_all(second, burst);
    for (int id = 1; id <= 24; ++id) {
        EXPECT_EQ(receive(first)["id"], id);
        EXPECT_EQ(receive(second)["id"], id);
    }
    ASSERT_EQ(probe.at_marker.size(), 2);
    for (const auto &[peer, count] : probe.at_marker) {
        EXPECT_GE(count, 1);
        EXPECT_LE(count, 8);
    }
}

TEST_F(IpcFixture, QueuesSubscriptionReplyBeforeEventsAndTracksSnapshotWatermark) {
    server->event("workspace.changed", {{"workspace_id", 1}});
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(fd, request(1, "events.subscribe") +
                     request(2, "action.workspace_select", {{"workspace_id", 2}}) + request(3));
    auto subscribed = receive(fd);
    EXPECT_EQ(subscribed["id"], 1);
    EXPECT_EQ(subscribed["seq"], 1);
    EXPECT_EQ(subscribed["result"]["subscribed"], true);
    auto event = receive(fd);
    EXPECT_EQ(event["event"], "workspace.changed");
    EXPECT_EQ(event["seq"], 2);
    EXPECT_EQ(event["data"]["workspace_id"], 2);
    EXPECT_EQ(receive(fd)["id"], 2);
    EXPECT_EQ(receive(fd)["seq"], 2);
}

TEST_F(IpcFixture, ListenersHearOnlyTheEventsTheyChose) {
    const auto subscribe = [this](int fd, std::uint64_t id, IpcJson params) {
        send_all(fd, request(id, "events.subscribe", std::move(params)));
        return receive(fd);
    };
    const int some = connect_to();
    const int all = connect_to();
    ASSERT_GE(some, 0);
    ASSERT_GE(all, 0);
    const auto reply =
        subscribe(some, 1, {{"events", {"window.focused", "output.changed", "window.focused"}}});
    EXPECT_EQ(reply["result"], (IpcJson{{"subscribed", true}}));
    ASSERT_EQ(subscribe(all, 1, IpcJson::object())["ok"], true);

    // Skipped events still count, so a listener sees gaps in seq.
    server->event("workspace.changed", {{"workspace_id", 1}});
    server->event("window.focused", {{"window_id", 7}});
    server->event("window.changed", {{"window_id", 7}});
    server->event("output.changed", {{"output_id", 1}});
    for (const auto &[name, seq] : {std::pair{"window.focused", 2}, {"output.changed", 4}}) {
        const auto event = receive(some);
        EXPECT_EQ(event["event"], name);
        EXPECT_EQ(event["seq"], seq);
    }
    for (int seq = 1; seq <= 4; ++seq) {
        EXPECT_EQ(receive(all)["seq"], seq);
    }

    // The latest choice replaces the earlier one. A rejected one changes nothing.
    EXPECT_EQ(subscribe(some, 2, {{"events", {"window.changed"}}})["ok"], true);
    EXPECT_EQ(subscribe(some, 3, {{"events", {"window.focussed"}}})["ok"], false);
    server->event("window.focused", {{"window_id", 8}});
    server->event("window.changed", {{"window_id", 8}});
    EXPECT_EQ(receive(some)["event"], "window.changed");
    EXPECT_EQ(subscribe(some, 4, IpcJson::object())["ok"], true);
    server->event("window.focused", {{"window_id", 9}});
    EXPECT_EQ(receive(some)["data"]["window_id"], 9);
}

TEST_F(IpcFixture, OnlyListenersThatWantAnEventPayForIt) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(fd, request(1, "events.subscribe", {{"events", {"window.focused"}}}));
    ASSERT_EQ(receive(fd)["ok"], true);
    // Neither a burst that would fill its queue nor an event too large to send
    // disconnects a listener that skips them.
    for (int count = 0; count < 1000; ++count) {
        server->event("workspace.changed", {{"workspace_id", 3}});
    }
    server->event("config.error", {{"message", std::string(ipc::record_limit, 'x')}});
    server->event("window.focused", {{"window_id", 7}});
    EXPECT_EQ(receive(fd)["seq"], 1002);
    // It also stays connected with nothing left to send and nothing more to say.
    ASSERT_EQ(shutdown(fd, SHUT_WR), 0);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
    server->event("window.focused", {{"window_id", 8}});
    EXPECT_EQ(receive(fd)["seq"], 1003);
}

TEST_F(IpcFixture, HalfClosedSubscriberReceivesLaterEventsAfterQuietPeriod) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(fd, request(1, "events.subscribe"));
    ASSERT_EQ(shutdown(fd, SHUT_WR), 0);
    ASSERT_EQ(receive(fd)["result"]["subscribed"], true);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
    pollfd events{.fd = wl_event_loop_get_fd(loop), .events = POLLIN, .revents = 0};
    EXPECT_EQ(poll(&events, 1, 5), 0);
    server->event("workspace.changed", {{"workspace_id", 2}});
    EXPECT_EQ(receive(fd)["event"], "workspace.changed");
    clients.erase(fd);
    ASSERT_EQ(close(fd), 0);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
    EXPECT_EQ(poll(&events, 1, 5), 0);
}

TEST_F(IpcFixture, DeferredReplyKeepsIdUntilFlushAndUsesCompletionWatermark) {
    std::vector<IpcServer::Completion> pending;
    auto deferred = make_server("wayland-12",
                                [&](std::string_view, const IpcJson &,
                                    IpcServer::Completion finish) -> std::optional<IpcResult> {
                                    pending.push_back(std::move(finish));
                                    return std::nullopt;
                                });
    ASSERT_TRUE(deferred);
    server = std::move(*deferred);
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(fd,
             request(1, "events.subscribe") + request(2, "trace.export") + request(2) + request(3));
    EXPECT_EQ(receive(fd)["id"], 1);
    EXPECT_EQ(receive(fd)["error"]["code"], "invalid_request");
    EXPECT_EQ(receive(fd)["id"], 3);
    ASSERT_EQ(pending.size(), 1);
    server->event("workspace.changed", {{"workspace_id", 2}});
    pending[0](IpcJson{{"path", "/state/trace.jsonl"}});
    EXPECT_EQ(receive(fd)["event"], "workspace.changed");
    const auto completion = receive(fd);
    EXPECT_EQ(completion["id"], 2);
    EXPECT_EQ(completion["seq"], 1);
    EXPECT_EQ(completion["result"]["path"], "/state/trace.jsonl");
    send_all(fd, request(2, "trace.export"));
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    ASSERT_EQ(pending.size(), 2);
    pending[0](IpcJson{{"path", "/state/stale.jsonl"}});
    pending[1](std::unexpected(IpcError{"internal_error", "export did not finish"}));
    EXPECT_EQ(receive(fd)["error"]["message"], "export did not finish");
}

TEST(IpcProtocol, ListedParametersMatchWhatRequestsAccept) {
    const auto accepted = [](std::string_view method, IpcJson params) {
        return !ipc::validate_request(ipc::parse_record(request(1, method, std::move(params))));
    };
    for (const auto method : ipc::method_names()) {
        SCOPED_TRACE(method);
        const auto parameters = ipc::method_parameters(method);
        EXPECT_EQ(accepted(method, IpcJson::object()),
                  std::ranges::none_of(parameters, &ipc::ParameterInfo::required));
        EXPECT_FALSE(accepted(method, {{"unlisted", 1}}));
    }
    EXPECT_TRUE(ipc::method_parameters("query.absent").empty());
}

TEST(IpcProtocol, VersionListsEverythingAClientCanUse) {
    const auto info = ipc::version_info("2.3.0", "abc123");
    EXPECT_EQ(info["version"], "2.3.0");
    EXPECT_EQ(info["revision"], "abc123");
    EXPECT_EQ(info["protocol"], 1);
    EXPECT_EQ(info["methods"].size(), ipc::method_names().size());
    EXPECT_EQ(info["events"].size(), ipc::event_names().size());
    const auto lists = [&](const char *kind, std::string_view name) {
        return std::ranges::contains(info[kind], IpcJson(name));
    };
    EXPECT_TRUE(lists("methods", "query.version") && lists("methods", "events.subscribe"));
    EXPECT_TRUE(lists("events", "window.mapped") && !lists("events", "window.maped"));
    EXPECT_FALSE(ipc::validate_request(ipc::parse_record(request(1, "query.version"))));
}

TEST(IpcProtocol, EventChoicesNameTheMistake) {
    const auto check = [](IpcJson events) {
        return ipc::validate_request(
            ipc::parse_record(request(1, "events.subscribe", {{"events", std::move(events)}})));
    };
    for (const auto name : ipc::event_names()) {
        EXPECT_FALSE(check({name})) << name;
    }
    EXPECT_FALSE(check(ipc::event_names()));
    for (const auto &wrong :
         {IpcJson::array(), IpcJson(nullptr), IpcJson("window.mapped"), IpcJson(7),
          IpcJson::array({"window.mapped", 7}), IpcJson::object({{"window.mapped", true}})}) {
        const auto error = check(wrong);
        ASSERT_TRUE(error) << wrong;
        EXPECT_EQ(error->code, "invalid_args");
        EXPECT_NE(error->message.find("at least one event name"), std::string::npos);
    }
    for (const auto *unknown : {"window.maped", "window", "", "*", "Window.mapped"}) {
        const auto error = check({"window.mapped", unknown});
        ASSERT_TRUE(error) << unknown;
        EXPECT_EQ(error->code, "invalid_args");
        EXPECT_TRUE(error->message.starts_with("Unknown event " + IpcJson(unknown).dump()))
            << error->message;
        EXPECT_NE(error->message.find("window.mapped, window.unmapped"), std::string::npos);
    }
}

TEST(IpcProtocol, AdaptiveSyncSettingAcceptsModesAndToggle) {
    for (const auto *mode : {"off", "fullscreen", "always", "toggle"}) {
        SCOPED_TRACE(mode);
        const auto edit =
            ipc::decode_setting_edit({{"setting", "render.adaptive_sync"}, {"value", mode}});
        ASSERT_TRUE(edit);
        EXPECT_EQ(edit->setting, Setting::adaptive_sync);
        EXPECT_EQ(std::get<AdaptiveSyncEdit>(edit->value).action,
                  parse_adaptive_sync_action(mode).value());
    }
    for (const auto &value : {IpcJson("on"), IpcJson(true), IpcJson(1), IpcJson(nullptr)}) {
        SCOPED_TRACE(value.dump());
        const auto edit =
            ipc::decode_setting_edit({{"setting", "render.adaptive_sync"}, {"value", value}});
        ASSERT_FALSE(edit);
        EXPECT_EQ(edit.error().code, "invalid_args");
    }
}

TEST(IpcSettings, CursorAcceptsANameAndASizeOrAuto) {
    const auto decode = [](const char *setting, const IpcJson &value) {
        return ipc::decode_setting_edit({{"setting", setting}, {"value", value}});
    };
    const auto theme = decode("cursor.theme", "Bibata Modern");
    ASSERT_TRUE(theme);
    EXPECT_EQ(theme->setting, Setting::cursor_theme);
    EXPECT_EQ(std::get<std::string>(theme->value), "Bibata Modern");
    const auto size = decode("cursor.size", 32U);
    ASSERT_TRUE(size);
    EXPECT_EQ(size->setting, Setting::cursor_size);
    EXPECT_EQ(std::get<int>(size->value), 32);
    const auto automatic = decode("cursor.size", "auto");
    ASSERT_TRUE(automatic);
    EXPECT_EQ(std::get<std::string>(automatic->value), "auto");
    EXPECT_FALSE(decode("cursor.theme", 3));
    for (const auto &value : {IpcJson(7U), IpcJson(129U), IpcJson("32"), IpcJson(nullptr)}) {
        EXPECT_FALSE(decode("cursor.size", value)) << value.dump();
    }
}

TEST(IpcSettings, TearingModeAcceptsOnlyTheThreeModes) {
    for (const auto *mode : {"off", "client", "always", "toggle"}) {
        const auto edit =
            ipc::decode_setting_edit({{"setting", "render.tearing"}, {"value", mode}});
        ASSERT_TRUE(edit) << mode;
        EXPECT_EQ(edit->setting, Setting::tearing);
        EXPECT_EQ(std::get<std::string>(edit->value), mode);
    }
    for (const IpcJson &value :
         {IpcJson("on"), IpcJson(true), IpcJson(nullptr), IpcJson("Toggle")}) {
        const auto edit =
            ipc::decode_setting_edit({{"setting", "render.tearing"}, {"value", value}});
        ASSERT_FALSE(edit) << value;
        EXPECT_EQ(edit.error().code, "invalid_args");
    }
    EXPECT_FALSE(ipc::validate_request(
        ipc::parse_record(R"({"v":1,"id":1,"method":"query.tearing","params":{}})")));
}

TEST(IpcSettings, FloatFixedSizeAcceptsOnlyABoolean) {
    const auto decode = [](const IpcJson &value) {
        return ipc::decode_setting_edit({{"setting", "window.float_fixed_size"}, {"value", value}});
    };
    const auto edit = decode(false);
    ASSERT_TRUE(edit);
    EXPECT_EQ(edit->setting, Setting::float_fixed_size);
    EXPECT_FALSE(std::get<bool>(edit->value));
    for (const auto &value : {IpcJson("false"), IpcJson("toggle"), IpcJson(0), IpcJson(nullptr)}) {
        EXPECT_FALSE(decode(value)) << value.dump();
    }
}

TEST(IpcSettings, OverlaysOverFullscreenAcceptsOnlyABoolean) {
    const auto decode = [](const IpcJson &value) {
        return ipc::decode_setting_edit(
            {{"setting", "render.overlays_over_fullscreen"}, {"value", value}});
    };
    const auto edit = decode(true);
    ASSERT_TRUE(edit);
    EXPECT_EQ(edit->setting, Setting::overlays_over_fullscreen);
    EXPECT_TRUE(std::get<bool>(edit->value));
    for (const auto &value : {IpcJson("true"), IpcJson("toggle"), IpcJson(1), IpcJson(nullptr)}) {
        EXPECT_FALSE(decode(value)) << value.dump();
    }
}

TEST_F(IpcFixture, SettingsUpdatesValidateTypesAndWaitForTheCommitEvent) {
    IpcServer::Completion completion;
    auto deferred = make_server("wayland-12",
                                [&](std::string_view method, const IpcJson &params,
                                    IpcServer::Completion finish) -> std::optional<IpcResult> {
                                    EXPECT_EQ(method, "action.settings_update");
                                    const auto edit = ipc::decode_setting_edit(params);
                                    EXPECT_TRUE(edit);
                                    if (edit) {
                                        EXPECT_EQ(edit->setting, Setting::night_light_enabled);
                                        EXPECT_EQ(edit->revision, 7);
                                        EXPECT_EQ(std::get<NightLightAction>(edit->value),
                                                  NightLightAction::toggle);
                                    }
                                    completion = std::move(finish);
                                    return std::nullopt;
                                });
    ASSERT_TRUE(deferred);
    server = std::move(*deferred);
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(
        fd,
        request(1, "events.subscribe") +
            request(2, "action.settings_update",
                    {{"setting", "idle.display_off_after_minutes"}, {"value", true}}) +
            request(3, "action.settings_update",
                    {{"setting", "night_light.enabled"}, {"value", "toggle"}, {"revision", 7}}));
    EXPECT_EQ(receive(fd)["id"], 1);
    EXPECT_EQ(receive(fd)["error"]["code"], "invalid_args");
    ASSERT_TRUE(completion);
    server->event("settings.changed", {{"revision", 8}});
    completion(IpcJson{{"accepted", true}, {"revision", 8}});
    EXPECT_EQ(receive(fd)["event"], "settings.changed");
    EXPECT_EQ(receive(fd)["result"]["revision"], 8);
}

TEST_F(IpcFixture, AutomationRequestsAreValidatedAndScopedToTheirConnectionLifetime) {
    std::vector<int> owners;
    std::vector<int> closed;
    struct ResetAutomation {
        IpcServer &server;
        ~ResetAutomation() { server.on_automation({}, {}); }
    } reset{*server};
    server->on_automation(
        [&](int peer, std::string_view method, const IpcJson &params) -> IpcResult {
            owners.push_back(peer);
            return IpcJson{{"method", method}, {"params", params}};
        },
        [&](int peer) { closed.push_back(peer); });
    const int first = connect_to();
    const int second = connect_to();
    ASSERT_GE(first, 0);
    ASSERT_GE(second, 0);
    send_all(first, request(1, "automation.open", {{"window_id", 17}}) +
                        request(2, "automation.click",
                                {{"frame_id", 8}, {"x", 2.5}, {"y", 3}, {"button", 272}}) +
                        request(3, "automation.key", {{"keycode", 30}, {"pressed", true}}));
    EXPECT_EQ(receive(first)["result"]["method"], "automation.open");
    EXPECT_EQ(receive(first)["result"]["params"]["button"], 272);
    EXPECT_EQ(receive(first)["error"]["code"], "invalid_args");
    send_all(second, request(1, "automation.status"));
    EXPECT_EQ(receive(second)["result"]["method"], "automation.status");
    // Only a move can be relative.
    IpcJson turn{{"frame_id", 8}, {"x", -500}, {"y", 0}, {"relative", true}};
    send_all(second, request(2, "automation.move", turn));
    EXPECT_EQ(receive(second)["result"]["params"], turn);
    turn["button"] = 272;
    send_all(second, request(3, "automation.click", turn));
    EXPECT_EQ(receive(second)["error"]["code"], "invalid_args");
    turn.erase("button");
    turn["relative"] = 1;
    send_all(second, request(4, "automation.move", turn));
    EXPECT_EQ(receive(second)["error"]["code"], "invalid_args");
    turn = {{"frame_id", 8}, {"x", 0}, {"y", -100000}, {"relative", true}};
    send_all(second, request(5, "automation.move", turn));
    EXPECT_EQ(receive(second)["result"]["params"], turn);
    turn["y"] = -100000.5;
    send_all(second, request(6, "automation.move", turn));
    EXPECT_EQ(receive(second)["error"]["code"], "invalid_args");
    ASSERT_EQ(owners.size(), 5U);
    EXPECT_EQ(owners[0], owners[1]);
    EXPECT_NE(owners[0], owners[2]);
    close(first);
    clients.erase(first);
    for (unsigned i = 0; i < 10 && closed.empty(); ++i) {
        ASSERT_EQ(wl_event_loop_dispatch(loop, 1), 0);
    }
    ASSERT_EQ(closed.size(), 1U);
    EXPECT_EQ(closed[0], owners[0]);
}

TEST_F(IpcFixture, BusyAutomationHoldsItsPeerInOrderAndEventuallyFails) {
    struct ResetAutomation {
        IpcServer &server;
        ~ResetAutomation() { server.on_automation({}, {}); }
    } reset{*server};
    int refusals = 3;
    std::vector<std::string> handled;
    server->on_automation(
        [&](int, std::string_view method, const IpcJson &) -> IpcResult {
            if (method == "automation.key" && refusals) {
                --refusals;
                return std::unexpected(IpcError{std::string(ipc_busy), "Later"});
            }
            handled.emplace_back(method);
            return IpcJson::object();
        },
        {});
    const int fd = connect_to();
    const int other = connect_to();
    ASSERT_GE(fd, 0);
    ASSERT_GE(other, 0);
    const IpcJson key{{"frame_id", 8}, {"keycode", 30}, {"pressed", false}};
    send_all(fd, request(1, "automation.key", key) + request(2, "automation.status"));
    EXPECT_EQ(receive(fd)["result"], IpcJson::object());
    EXPECT_EQ(receive(fd)["id"], 2);
    EXPECT_EQ(handled, (std::vector<std::string>{"automation.key", "automation.status"}));

    // Nobody else waits, and the peer does not wait forever.
    refusals = std::numeric_limits<int>::max();
    const auto start = std::chrono::steady_clock::now();
    send_all(fd, request(3, "automation.key", key) + request(4, "automation.key", key) +
                     request(5, "automation.status"));
    send_all(other, request(1, "automation.status"));
    EXPECT_EQ(receive(other)["id"], 1);
    EXPECT_LT(std::chrono::steady_clock::now() - start, std::chrono::seconds(1));
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(2100)) {
        ASSERT_EQ(wl_event_loop_dispatch(loop, 10), 0);
    }
    EXPECT_EQ(receive(fd)["error"]["code"], "busy");
    EXPECT_EQ(receive(fd)["error"]["code"], "busy");
    EXPECT_EQ(receive(fd)["id"], 5);
}

TEST_F(IpcFixture, DeferredPipelineStaysBoundedWithoutDisconnectingOrStarvingOtherPeers) {
    std::vector<IpcServer::Completion> pending;
    auto deferred = make_server("wayland-12",
                                [&](std::string_view, const IpcJson &,
                                    IpcServer::Completion finish) -> std::optional<IpcResult> {
                                    pending.push_back(std::move(finish));
                                    return std::nullopt;
                                });
    ASSERT_TRUE(deferred);
    server = std::move(*deferred);
    const int fd = connect_to();
    const int other = connect_to();
    ASSERT_GE(fd, 0);
    ASSERT_GE(other, 0);
    std::string burst;
    for (std::uint64_t id = 1; id <= 33; ++id) {
        burst += request(id, "trace.export");
    }
    send_all(fd, burst);
    send_all(other, request(99));
    EXPECT_EQ(receive(other)["id"], 99);
    // All input fits in one recv, but there are no writable replies and
    // the client sends no more data. Buffered work must wake itself.
    for (int round = 0; pending.size() < 32 && round < 100; ++round) {
        ASSERT_EQ(wl_event_loop_dispatch(loop, 5), 0);
    }
    ASSERT_EQ(pending.size(), 32);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 5), 0);
    ASSERT_EQ(pending.size(), 32);
    ASSERT_EQ(shutdown(fd, SHUT_WR), 0);
    pending[0](IpcJson{{"path", "/state/first.jsonl"}});
    EXPECT_EQ(receive(fd)["id"], 1);
    ASSERT_EQ(pending.size(), 33);
    pending[32](IpcJson{{"path", "/state/last.jsonl"}});
    EXPECT_EQ(receive(fd)["id"], 33);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    pending[1](IpcJson{{"path", "/state/half-closed.jsonl"}});
    EXPECT_EQ(receive(fd)["id"], 2);
    clients.erase(fd);
    ASSERT_EQ(close(fd), 0);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    pending[2](IpcJson{{"path", "/state/disconnected.jsonl"}});
    server.reset();
    pending[3](IpcJson{{"path", "/state/stopped.jsonl"}});
}

TEST_F(IpcFixture, DisconnectsSlowSubscribersAndAllowsRecoveryOnAnotherConnection) {
    const int many = connect_to();
    const int large = connect_to();
    const int healthy = connect_to();
    ASSERT_GE(many, 0);
    ASSERT_GE(large, 0);
    ASSERT_GE(healthy, 0);
    send_all(many, request(1, "events.subscribe"));
    EXPECT_EQ(receive(many)["ok"], true);
    for (int count = 0; count <= 256; ++count) {
        server->event("workspace.changed", {{"workspace_id", 3}});
    }
    char byte;
    EXPECT_EQ(recv(many, &byte, 1, 0), 0);
    send_all(large, request(1, "events.subscribe"));
    EXPECT_EQ(receive(large)["seq"], 257);
    for (int count = 0; count < 2; ++count) {
        server->event("config.error", {{"message", std::string(600 * 1024, 'x')}});
    }
    EXPECT_EQ(recv(large, &byte, 1, 0), 0);
    send_all(healthy, request(1));
    EXPECT_EQ(receive(healthy)["seq"], 259);
}

TEST_F(IpcFixture, FlushesExitAcknowledgementBeforeRequestingShutdown) {
    const int fd = connect_to();
    ASSERT_GE(fd, 0);
    send_all(fd, request(1, "action.exit"));
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    ASSERT_EQ(wl_event_loop_dispatch(loop, 0), 0);
    EXPECT_EQ(exits, 0);
    const auto response = receive(fd);
    EXPECT_EQ(response["result"]["accepted"], true);
    EXPECT_EQ(exits, 1);
}

TEST_F(IpcFixture, LockedSessionRefusesEveryMethodThatIsNotOnItsShortList) {
    const std::map<std::string_view, IpcJson> samples{{"direction", "left"},
                                                      {"workspace_id", 1},
                                                      {"output_id", "out-1"},
                                                      {"window_id", 1},
                                                      {"enabled", true},
                                                      {"frame_id", 1},
                                                      {"x", 1.0},
                                                      {"y", 1.0},
                                                      {"button", 272},
                                                      {"pressed", true},
                                                      {"keycode", 30},
                                                      {"axis", "vertical"},
                                                      {"steps", 1},
                                                      {"argv", {"true"}},
                                                      {"setting", "clipboard.history"},
                                                      {"value", true}};
    int deferred = 0, automation = 0;
    auto created = make_server("wayland-12", [&](std::string_view, const IpcJson &, auto) {
        ++deferred;
        return IpcResult{IpcJson{{"accepted", true}}};
    });
    ASSERT_TRUE(created) << created.error();
    server = std::move(*created);
    server->on_automation(
        [&](int, std::string_view, const IpcJson &) {
            ++automation;
            return IpcResult{IpcJson::object()};
        },
        [](int) {});
    const int client = connect_to();
    std::uint64_t id = 0;
    const auto ask = [&](std::string_view method) {
        IpcJson params = IpcJson::object();
        for (const auto &parameter : ipc::method_parameters(method)) {
            if (parameter.required) {
                params[parameter.name] = samples.at(parameter.name);
            }
        }
        send_all(client, request(++id, method, params));
        return receive(client);
    };

    // The samples are good: without the lock, no method complains about them.
    for (const auto method : ipc::method_names()) {
        if (method != "action.exit" && method != "query.windows") {
            const auto answer = ask(method);
            EXPECT_TRUE(answer["ok"]) << method << answer.dump();
        }
    }
    EXPECT_GT(std::exchange(deferred, 0), 0);
    EXPECT_GT(std::exchange(automation, 0), 0);
    calls = 0;

    server->set_locked(true);
    for (const auto method : ipc::method_names()) {
        const auto answer = ask(method);
        const bool works = method == "query.version" || method == "query.status" ||
                           method == "query.colors" || method == "events.subscribe";
        EXPECT_EQ(answer["ok"], works) << method;
        if (!works) {
            EXPECT_EQ(answer["error"]["code"], "locked") << method;
        }
    }
    EXPECT_EQ(calls, 3) << "Only the three allowed queries reached the session";
    EXPECT_EQ(deferred, 0);
    EXPECT_EQ(automation, 0);
    EXPECT_EQ(exits, 0);

    server->set_locked(false);
    EXPECT_TRUE(ask("query.focus")["ok"]);
}

TEST_F(IpcFixture, LockedSessionHoldsEventsAboutWindows) {
    const int client = connect_to();
    send_all(client, request(1, "events.subscribe"));
    ASSERT_TRUE(receive(client)["ok"]);
    server->set_locked(true);
    server->event("window.mapped", {{"title", "private"}});
    server->event("window.metadata_changed", {{"title", "private"}});
    server->event("window.focused", {{"window_id", 1}});
    server->event("workspace.changed", {{"workspace_id", 1}});
    server->event("session.lock_changed", {{"locked", true}});
    EXPECT_EQ(receive(client)["event"], "session.lock_changed");
    server->set_locked(false);
    server->event("window.focused", {{"window_id", 2}});
    const auto next = receive(client);
    EXPECT_EQ(next["event"], "window.focused");
    EXPECT_EQ(next["data"]["window_id"], 2);
}

} // namespace
} // namespace seaside
