#include "config.hpp"
#include "session_browser.hpp"

#include <iostream>
#include <nlohmann/json.hpp>

int main(int argc, char **argv) try {
    if (argc > 2 && std::string_view(argv[1]) == "--browser-query")
        return seaside::report_browser_information({argv + 2, argv + argc});
    if (argc != 3)
        return 1;
    const seaside::ConfigStore store;
    for (std::string command; std::getline(std::cin, command);) {
        const auto text = store.read(argv[1]);
        if (!text || !*text)
            return 1;
        const auto config = seaside::parse_config(**text);
        if (!config) {
            std::cout << nlohmann::json{{"error", config.error().field}} << std::endl;
            continue;
        }
        const auto [status, files] =
            seaside::apply_default_applications(store, argv[2], config->applications);
        auto effective = nlohmann::json::object();
        for (std::size_t i = 0; i < seaside::browser_mime_types.size(); ++i) {
            const auto &app = status.effective[i];
            effective[seaside::browser_mime_types[i]] = app ? nlohmann::json(*app) : nullptr;
        }
        auto open_with = nlohmann::json::object();
        for (const auto &file : files)
            open_with[file.type] = {
                {"requested", file.requested},
                {"state", file.state},
                {"message", file.message},
                {"effective", file.effective ? nlohmann::json(*file.effective) : nullptr}};
        std::cout << nlohmann::json{{"requested", status.requested},
                                    {"state", status.state},
                                    {"message", status.message},
                                    {"effective", std::move(effective)},
                                    {"open_with", std::move(open_with)}}
                  << std::endl;
    }
} catch (const std::exception &error) {
    std::cerr << "browser preferences fixture: " << error.what() << '\n';
    return 1;
}
