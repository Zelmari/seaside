#include "session_commands.hpp"
#include "test_directory.hpp"

#include <chrono>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <gtest/gtest.h>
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
        const auto pid = commands.launch("env > '" + path.string() + "'", ColorScheme::dark);
        EXPECT_TRUE(pid) << (pid ? 0 : pid.error());
        int status = 0;
        EXPECT_EQ(pid ? waitpid(*pid, &status, 0) : -1, pid.value_or(0));
        EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        commands.reap();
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
};

TEST_F(SessionCommandsTest, CommandsReceiveTheSessionDisplayAndControlSocket) {
    SessionCommands commands("wayland-7", "/run/user/1000/seaside-7.sock");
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
    SessionCommands commands("wayland-7", "/socket");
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
    SessionCommands commands("wayland-7", "/run/user/1000/seaside-7.sock", ":4",
                             "/run/user/1000/seaside-xauth");
    const auto variables = child_environment(commands);
    EXPECT_EQ(variables.at("WAYLAND_DISPLAY"), "wayland-7");
    EXPECT_EQ(variables.at("DISPLAY"), ":4");
    EXPECT_EQ(variables.at("XAUTHORITY"), "/run/user/1000/seaside-xauth");
}

TEST_F(SessionCommandsTest, CommandsDoNotInheritSessionDescriptors) {
    const int leaked = open("/dev/null", O_RDONLY);
    ASSERT_GE(leaked, 3);
    SessionCommands commands("wayland-7", "/socket");
    const auto marker = directory.path() / "descriptor";
    const auto pid = commands.launch("test -e /proc/self/fd/" + std::to_string(leaked) +
                                         " || touch '" + marker.string() + "'",
                                     ColorScheme::dark);
    ASSERT_TRUE(pid);
    int status = 0;
    ASSERT_EQ(waitpid(*pid, &status, 0), *pid);
    close(leaked);
    EXPECT_TRUE(std::filesystem::exists(marker));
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
    SessionCommands commands("wayland-3", "/run/user/1000/seaside-3.sock");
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
    int status = 0;
    ASSERT_EQ(waitpid(children.front(), &status, 0), children.front());
    std::ifstream input(log);
    std::stringstream runs;
    runs << input.rdbuf();
    EXPECT_EQ(runs.str(), "/run/user/1000/seaside-3.sock wayland-3\n");
}
} // namespace
