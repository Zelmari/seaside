#include "session_commands.hpp"
#include "test_directory.hpp"
#include "test_loop.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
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
#include <thread>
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
    using Clock = BackgroundCommand::Clock;

    std::size_t starts() const {
        std::ifstream input(log);
        return static_cast<std::size_t>(
            std::count(std::istreambuf_iterator<char>(input), {}, '\n'));
    }
    // Reaps and updates like the session's timer until the condition holds.
    template <class Condition>
    bool update_until(BackgroundCommand &command, bool wanted, Clock::time_point now,
                      Condition condition) {
        for (const auto end = Clock::now() + 5s; Clock::now() < end;) {
            command.update(wanted, commands, now);
            commands.reap();
            if (condition())
                return true;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    }

    const std::string log = (directory.path() / "starts").string();
    const std::string stopped = (directory.path() / "stopped").string();
    SessionCommands commands{loop, "wayland-7", "/socket"};
};

TEST_F(BackgroundCommandTest, RunsOnceWhileWantedAndEndsWithItsChildren) {
    // The shell waits for its own child, like the clipboard history does.
    BackgroundCommand command("trap 'echo >> \"" + stopped +
                              "\"; exit' TERM; sleep 60 & echo $! >> '" + log + "'; wait");
    const auto now = Clock::now();
    command.update(false, commands, now);
    EXPECT_EQ(starts(), 0U);
    ASSERT_TRUE(update_until(command, true, now, [&] { return starts() == 1; }));
    for (int i = 0; i < 20; ++i)
        command.update(true, commands, now + 1h);
    EXPECT_EQ(starts(), 1U);
    pid_t grandchild = 0;
    std::ifstream(log) >> grandchild;
    ASSERT_GT(grandchild, 0);

    ASSERT_TRUE(
        update_until(command, false, now, [&] { return std::filesystem::exists(stopped); }));
    ASSERT_TRUE(update_until(command, false, now, [&] {
        std::ifstream stat("/proc/" + std::to_string(grandchild) + "/stat");
        std::string id, name, state;
        return !(stat >> id >> name >> state) || state == "Z";
    }));
    // Turning it off is not a failure, so it can start again at once.
    EXPECT_TRUE(update_until(command, true, now, [&] { return starts() == 2; }));
    ASSERT_TRUE(update_until(command, false, now, [&] {
        std::ifstream input(stopped);
        return std::count(std::istreambuf_iterator<char>(input), {}, '\n') == 2;
    }));
}

TEST_F(BackgroundCommandTest, StartsAgainAfterADelayWhenItEndsByItself) {
    BackgroundCommand command("echo >> '" + log + "'");
    const auto now = Clock::now();
    ASSERT_TRUE(update_until(command, true, now, [&] { return starts() == 1; }));
    EXPECT_FALSE([&] {
        for (int i = 0; i < 40; ++i) {
            commands.reap();
            command.update(true, commands, now + BackgroundCommand::retry_delay - 1ms);
            std::this_thread::sleep_for(5ms);
        }
        return starts() > 1;
    }());
    EXPECT_TRUE(update_until(command, true, now + 2 * BackgroundCommand::retry_delay,
                             [&] { return starts() == 2; }));
}

TEST(Autostart, RunsEachCommandOnceAtTheFirstTrigger) {
    Autostart autostart({"first", "second"});
    std::vector<std::string> launched;
    const auto launch = [&](const std::string &command) { launched.push_back(command); };
    const auto start = Autostart::Clock::now();
    EXPECT_FALSE(autostart.due(start + 1h));
    autostart.ready(start);
    EXPECT_FALSE(autostart.due(start + 9s));
    // The portal names were claimed before the fallback deadline.
    autostart.run(launch);
    EXPECT_EQ(launched, (std::vector<std::string>{"first", "second"}));
    // A later activation failure, the old deadline or a second ready start nothing.
    EXPECT_FALSE(autostart.due(start + Autostart::delay));
    autostart.run(launch);
    autostart.ready(start + 20s);
    EXPECT_FALSE(autostart.due(start + 1h));
    EXPECT_EQ(launched.size(), 2U);
}

TEST(Autostart, FallsBackTenSecondsAfterTheSessionIsReady) {
    Autostart autostart({"late"});
    const auto start = Autostart::Clock::now();
    autostart.ready(start);
    EXPECT_FALSE(autostart.due(start + 10s - 1ms));
    EXPECT_TRUE(autostart.due(start + 10s));
    unsigned runs = 0;
    autostart.run([&](const std::string &) { ++runs; });
    EXPECT_EQ(runs, 1U);
    EXPECT_FALSE(autostart.due(start + 11s));
}

TEST(Autostart, AnEmptyListNeverArms) {
    Autostart autostart;
    const auto start = Autostart::Clock::now();
    autostart.ready(start);
    EXPECT_FALSE(autostart.due(start + 1h));
}

TEST_F(SessionCommandsTest, AutostartLaunchesRealCommandsOnce) {
    const auto log = directory.path() / "runs";
    Autostart autostart({"echo \"$SEASIDE_SOCKET $WAYLAND_DISPLAY\" >> '" + log.string() + "'"});
    SessionCommands commands(loop, "wayland-3", "/run/user/1000/seaside-3.sock");
    std::vector<pid_t> children;
    const auto launch = [&](const std::string &command) {
        const auto pid = commands.launch(command, ColorScheme::dark);
        ASSERT_TRUE(pid);
        children.push_back(*pid);
    };
    const auto start = Autostart::Clock::now();
    autostart.ready(start);
    autostart.run(launch);
    autostart.run(launch);
    if (autostart.due(start + 10s)) {
        autostart.run(launch);
    }
    ASSERT_EQ(children.size(), 1U);
    ASSERT_TRUE(loop.run_until([&] { return !commands.running(children.front()); }));
    std::ifstream input(log);
    std::stringstream runs;
    runs << input.rdbuf();
    EXPECT_EQ(runs.str(), "/run/user/1000/seaside-3.sock wayland-3\n");
}
} // namespace
