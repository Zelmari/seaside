#include "file_limit.hpp"
#include "session_commands.hpp"
#include "test_directory.hpp"
#include "test_loop.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <gtest/gtest.h>
#include <iterator>
#include <map>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
using seaside::Autostart;
using seaside::BackgroundCommand;
using seaside::ColorScheme;
using seaside::SessionCommands;

class SessionCommandsTest : public testing::Test {
  protected:
    void SetUp() override {
        RecordProperty("part", "3");
        // Values a parent desktop may leave behind. Children must see Seaside's.
        using Variable = std::pair<const char *, const char *>;
        for (const auto &[name, value] :
             std::initializer_list<Variable>{{"WAYLAND_DISPLAY", "wayland-stale"},
                                             {"WAYLAND_SOCKET", "9"},
                                             {"SEASIDE_SOCKET", "/stale.sock"},
                                             {"DISPLAY", ":99"},
                                             {"XAUTHORITY", "/stale"},
                                             {"SEASIDE_COMMANDS_TEST_INHERITED", "kept"}}) {
            ASSERT_EQ(setenv(name, value, 1), 0);
        }
    }

    void TearDown() override {
        for (const char *name : {"WAYLAND_DISPLAY", "WAYLAND_SOCKET", "SEASIDE_SOCKET", "DISPLAY",
                                 "XAUTHORITY", "SEASIDE_COMMANDS_TEST_INHERITED"}) {
            unsetenv(name);
        }
    }

    // Launch one command and wait for it, returning its environment.
    std::map<std::string, std::string> child_environment(SessionCommands &commands) {
        const auto path = directory.path() / "environment";
        bool ended = false;
        const auto pid = commands.launch("env > '" + path.string() + "'", ColorScheme::dark,
                                         [&] { ended = true; });
        EXPECT_TRUE(pid) << (pid ? 0 : pid.error());
        EXPECT_TRUE(loop.run_until([&] { return ended; }));
        std::map<std::string, std::string> variables;
        std::ifstream input(path);
        for (std::string line; std::getline(input, line);) {
            if (const auto split = line.find('='); split != std::string::npos) {
                variables[line.substr(0, split)] = line.substr(split + 1);
            }
        }
        return variables;
    }

    seaside::test::Directory directory;
    seaside::test::Loop loop;
};

TEST_F(SessionCommandsTest, CommandsReceiveTheSessionDisplayAndControlSocket) {
    SessionCommands commands(loop, "wayland-7", "/run/user/1000/seaside-7.sock");
    const auto variables = child_environment(commands);
    EXPECT_EQ(variables.at("WAYLAND_DISPLAY"), "wayland-7");
    EXPECT_EQ(variables.at("SEASIDE_SOCKET"), "/run/user/1000/seaside-7.sock");
    EXPECT_EQ(variables.at("XDG_CURRENT_DESKTOP"), "Seaside");
    EXPECT_EQ(variables.at("XDG_SESSION_TYPE"), "wayland");
    EXPECT_EQ(variables.at("SEASIDE_COMMANDS_TEST_INHERITED"), "kept");
    // Without X11, a parent's display must not leak into the session.
    EXPECT_FALSE(variables.contains("WAYLAND_SOCKET"));
    EXPECT_FALSE(variables.contains("DISPLAY"));
    EXPECT_FALSE(variables.contains("XAUTHORITY"));
}

TEST_F(SessionCommandsTest, CommandsReceiveTheCurrentCursor) {
    ASSERT_EQ(unsetenv("XCURSOR_THEME"), 0);
    ASSERT_EQ(setenv("XCURSOR_SIZE", "99", 1), 0);
    SessionCommands commands(loop, "wayland-7", "/socket");
    ASSERT_EQ(unsetenv("XCURSOR_SIZE"), 0);
    commands.set_cursor("Seaside", 24);
    auto variables = child_environment(commands);
    EXPECT_EQ(variables.at("XCURSOR_THEME"), "Seaside");
    EXPECT_EQ(variables.at("XCURSOR_SIZE"), "24");
    commands.set_cursor("Adwaita", 48);
    variables = child_environment(commands);
    EXPECT_EQ(variables.at("XCURSOR_THEME"), "Adwaita");
    EXPECT_EQ(variables.at("XCURSOR_SIZE"), "48");
    EXPECT_EQ(variables.at("WAYLAND_DISPLAY"), "wayland-7");
    EXPECT_EQ(variables.at("SEASIDE_COMMANDS_TEST_INHERITED"), "kept");
}

TEST_F(SessionCommandsTest, CommandsReceiveTheX11DisplayWhenAvailable) {
    SessionCommands commands(loop, "wayland-7", "/run/user/1000/seaside-7.sock", ":4",
                             "/run/user/1000/seaside-xauth");
    const auto variables = child_environment(commands);
    EXPECT_EQ(variables.at("WAYLAND_DISPLAY"), "wayland-7");
    EXPECT_EQ(variables.at("DISPLAY"), ":4");
    EXPECT_EQ(variables.at("XAUTHORITY"), "/run/user/1000/seaside-xauth");
}

TEST_F(SessionCommandsTest, CommandsDoNotInheritSessionDescriptors) {
    const int leaked = open("/dev/null", O_RDONLY);
    ASSERT_GE(leaked, 3);
    SessionCommands commands(loop, "wayland-7", "/socket");
    const auto marker = directory.path() / "descriptor";
    bool ended = false;
    const auto pid = commands.launch("test -e /proc/self/fd/" + std::to_string(leaked) +
                                         " || touch '" + marker.string() + "'",
                                     ColorScheme::dark, [&] { ended = true; });
    ASSERT_TRUE(pid);
    ASSERT_TRUE(loop.run_until([&] { return ended; }));
    close(leaked);
    EXPECT_TRUE(std::filesystem::exists(marker));
}

TEST_F(SessionCommandsTest, CommandsKeepTheUsualLimitForOpenFiles) {
    rlimit before{};
    ASSERT_EQ(getrlimit(RLIMIT_NOFILE, &before), 0);
    ASSERT_GT(before.rlim_max, 200u);
    auto usual = before;
    usual.rlim_cur = 200;
    ASSERT_EQ(setrlimit(RLIMIT_NOFILE, &usual), 0);
    seaside::raise_file_limit();
    SessionCommands commands(loop, "wayland-7", "/socket");
    const auto path = directory.path() / "limit";
    bool ended = false;
    ASSERT_TRUE(commands.launch("ulimit -Sn > '" + path.string() + "'; ulimit -Hn >> '" +
                                    path.string() + "'",
                                ColorScheme::dark, [&] { ended = true; }));
    EXPECT_TRUE(loop.run_until([&] { return ended; }));
    rlimit now{};
    EXPECT_EQ(getrlimit(RLIMIT_NOFILE, &now), 0);
    EXPECT_EQ(setrlimit(RLIMIT_NOFILE, &before), 0);
    EXPECT_EQ(now.rlim_cur, before.rlim_max);
    std::ifstream input(path);
    std::string soft, hard;
    input >> soft >> hard;
    EXPECT_EQ(soft, "200");
    EXPECT_NE(hard, "200");
}

TEST_F(SessionCommandsTest, FinishedCommandsLeaveNoZombieAndNoDescriptor) {
    const auto descriptors = [] {
        return std::distance(std::filesystem::directory_iterator("/proc/self/fd"), {});
    };
    SessionCommands commands(loop, "wayland-7", "/socket");
    const auto before = descriptors();
    const auto running = commands.launch("exec sleep 600", ColorScheme::dark);
    ASSERT_TRUE(running);
    const auto one_running = descriptors();
    std::vector<pid_t> finished;
    int ended = 0;
    for (const char *command : {"exit 0", "exit 3", "kill -9 $$", "sleep 0.1", "exit 0"}) {
        const auto pid = commands.launch(command, ColorScheme::dark, [&] { ++ended; });
        ASSERT_TRUE(pid);
        finished.push_back(*pid);
    }
    ASSERT_TRUE(loop.run_until([&] { return ended == 5; }));
    for (const auto pid : finished) {
        EXPECT_FALSE(commands.running(pid));
        EXPECT_EQ(waitpid(pid, nullptr, WNOHANG), -1);
        EXPECT_EQ(errno, ECHILD);
    }
    EXPECT_TRUE(commands.running(*running));
    EXPECT_EQ(descriptors(), one_running);
    EXPECT_EQ(loop.wakeups(100ms), 0);

    commands.terminate(*running);
    ASSERT_TRUE(loop.run_until([&] { return !commands.running(*running); }));
    EXPECT_EQ(descriptors(), before);
}

TEST_F(SessionCommandsTest, TheEndOfACommandCanStartAnother) {
    SessionCommands commands(loop, "wayland-7", "/socket");
    int ended = 0;
    const std::function<void()> again = [&] {
        if (++ended < 3) {
            ASSERT_TRUE(commands.launch("exit 0", ColorScheme::dark, again));
        }
    };
    ASSERT_TRUE(commands.launch("exit 0", ColorScheme::dark, again));
    EXPECT_TRUE(loop.run_until([&] { return ended == 3; }));
}

class BackgroundCommandTest : public SessionCommandsTest {
  protected:
    using Clock = std::chrono::steady_clock;

    static std::ptrdiff_t lines(const std::string &path) {
        std::ifstream input(path);
        return std::count(std::istreambuf_iterator<char>(input), {}, '\n');
    }
    // A shell that waits for its own child, like the clipboard history does.
    std::string waiting() const {
        return "trap 'echo >> \"" + stopped + "\"; exit' TERM; sleep 600 & echo $! >> '" + log +
               "'; wait";
    }
    // Files change without an event on the loop, so look again at short intervals.
    template <class Condition> bool wait_for(Condition condition) {
        for (const auto end = Clock::now() + 20s; Clock::now() < end;) {
            if (condition()) {
                return true;
            }
            wl_event_loop_dispatch(loop, 5);
        }
        return false;
    }

    const std::string log = (directory.path() / "starts").string();
    const std::string stopped = (directory.path() / "stopped").string();
    SessionCommands commands{loop, "wayland-7", "/socket"};
};

TEST_F(BackgroundCommandTest, RunsOnceWhileWantedAndEndsWithItsChildren) {
    BackgroundCommand command(loop, commands, waiting());
    command.set_wanted(false);
    EXPECT_EQ(loop.wakeups(50ms), 0);
    EXPECT_EQ(lines(log), 0);
    command.set_wanted(true);
    ASSERT_TRUE(wait_for([&] { return lines(log) == 1; }));
    command.set_wanted(true);
    EXPECT_EQ(loop.wakeups(100ms), 0);
    EXPECT_EQ(lines(log), 1);
    pid_t grandchild = 0;
    std::ifstream(log) >> grandchild;
    ASSERT_GT(grandchild, 0);

    command.set_wanted(false);
    ASSERT_TRUE(wait_for([&] { return lines(stopped) == 1; }));
    ASSERT_TRUE(wait_for([&] {
        std::ifstream stat("/proc/" + std::to_string(grandchild) + "/stat");
        std::string id, name, state;
        return !(stat >> id >> name >> state) || state == "Z";
    }));
    EXPECT_EQ(lines(log), 1);
}

TEST_F(BackgroundCommandTest, TurningItOffAndOnStartsItAgainAtOnce) {
    BackgroundCommand command(loop, commands, waiting(), 1h);
    command.set_wanted(true);
    ASSERT_TRUE(wait_for([&] { return lines(log) == 1; }));
    // The first one is still ending when it is wanted again.
    command.set_wanted(false);
    command.set_wanted(true);
    ASSERT_TRUE(wait_for([&] { return lines(log) == 2; }));
    EXPECT_EQ(lines(stopped), 1);
    command.set_wanted(false);
    ASSERT_TRUE(wait_for([&] { return lines(stopped) == 2; }));
}

TEST_F(BackgroundCommandTest, StartsAgainAfterLongerAndLongerDelaysWhenItEndsByItself) {
    BackgroundCommand command(loop, commands, "date +%s%N >> '" + log + "'", 300ms);
    command.set_wanted(true);
    ASSERT_TRUE(wait_for([&] { return lines(log) == 3; }));
    command.set_wanted(false);
    std::ifstream input(log);
    std::int64_t first = 0, second = 0, third = 0;
    input >> first >> second >> third;
    EXPECT_GE(second - first, 295'000'000);
    EXPECT_GE(third - second, 595'000'000);
}

TEST_F(BackgroundCommandTest, StaysOffWhenTurnedOffWhileWaitingToStartAgain) {
    BackgroundCommand command(loop, commands, "echo >> '" + log + "'; exit 1", 100ms);
    command.set_wanted(true);
    ASSERT_TRUE(wait_for([&] { return lines(log) == 1; }));
    command.set_wanted(false);
    ASSERT_TRUE(wait_for([&] { return lines(log) == 1 && loop.wakeups(300ms) == 0; }));
    EXPECT_EQ(lines(log), 1);
}

class AutostartTest : public testing::Test {
  protected:
    using Clock = std::chrono::steady_clock;

    Autostart autostart(std::vector<std::string> commands, std::chrono::milliseconds delay) {
        return {loop, std::move(commands),
                [this](const std::string &command) {
                    launched.push_back(command);
                    last = Clock::now();
                },
                delay};
    }

    seaside::test::Loop loop;
    std::vector<std::string> launched;
    Clock::time_point last;
};

TEST_F(AutostartTest, RunsEachCommandOnceAtTheFirstTrigger) {
    auto commands = autostart({"first", "second"}, 50ms);
    commands.ready();
    EXPECT_TRUE(launched.empty());
    // The portal names were claimed before the fallback deadline.
    commands.run();
    EXPECT_EQ(launched, (std::vector<std::string>{"first", "second"}));
    // A later activation failure, the old deadline or a second ready start nothing.
    commands.run();
    commands.ready();
    EXPECT_EQ(loop.wakeups(150ms), 0);
    EXPECT_EQ(launched.size(), 2U);
}

TEST_F(AutostartTest, FallsBackToADelayAfterTheSessionIsReady) {
    EXPECT_EQ(Autostart::default_delay, 10s);
    auto commands = autostart({"late"}, 100ms);
    EXPECT_EQ(loop.wakeups(150ms), 0);
    const auto start = Clock::now();
    commands.ready();
    ASSERT_TRUE(loop.run_until([&] { return !launched.empty(); }));
    EXPECT_GE(last - start, 99ms);
    EXPECT_EQ(loop.wakeups(150ms), 0);
    EXPECT_EQ(launched.size(), 1U);
}

TEST_F(AutostartTest, StartsNothingWhenEmptyOrCancelled) {
    auto empty = autostart({}, 1ms);
    empty.ready();
    auto cancelled = autostart({"never"}, 1ms);
    cancelled.ready();
    cancelled.cancel();
    EXPECT_EQ(loop.wakeups(100ms), 0);
    cancelled.run();
    EXPECT_TRUE(launched.empty());
}

TEST_F(SessionCommandsTest, AutostartLaunchesRealCommandsOnce) {
    const auto log = directory.path() / "runs";
    SessionCommands commands(loop, "wayland-3", "/run/user/1000/seaside-3.sock");
    std::vector<pid_t> children;
    Autostart autostart(loop,
                        {"echo \"$SEASIDE_SOCKET $WAYLAND_DISPLAY\" >> '" + log.string() + "'"},
                        [&](const std::string &command) {
                            const auto pid = commands.launch(command, ColorScheme::dark);
                            ASSERT_TRUE(pid);
                            children.push_back(*pid);
                        });
    autostart.ready();
    autostart.run();
    autostart.run();
    ASSERT_EQ(children.size(), 1U);
    ASSERT_TRUE(loop.run_until([&] { return !commands.running(children.front()); }));
    std::ifstream input(log);
    std::stringstream runs;
    runs << input.rdbuf();
    EXPECT_EQ(runs.str(), "/run/user/1000/seaside-3.sock wayland-3\n");
}
} // namespace
