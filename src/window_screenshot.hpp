#ifndef SEASIDE_WINDOW_SCREENSHOT_HPP
#define SEASIDE_WINDOW_SCREENSHOT_HPP

#include <cstdint>
#include <expected>
#include <functional>
#include <string>

namespace seaside {

std::expected<void, std::string>
save_window_screenshot(const std::string &display, const std::string &identifier,
                       std::uint32_t width, std::uint32_t height, const std::string &output,
                       const std::function<std::expected<void, std::string>()> &verify);

} // namespace seaside
#endif
