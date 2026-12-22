#pragma once

#include <algorithm>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace seaside {

// Replace the cursor variables in a prepared child environment. Returns how
// many entries were added at its front because a variable was missing.
inline std::size_t set_cursor_variables(std::vector<std::string> &environment,
                                        std::string_view theme, int size) {
    std::size_t added = 0;
    for (const auto &[name, value] : {std::pair{std::string("XCURSOR_THEME="), std::string(theme)},
                                      {"XCURSOR_SIZE=", std::to_string(size)}}) {
        const auto entry = std::ranges::find_if(
            environment, [&](const std::string &item) { return item.starts_with(name); });
        if (entry != environment.end()) {
            *entry = name + value;
        } else {
            environment.insert(environment.begin(), name + value);
            ++added;
        }
    }
    return added;
}

} // namespace seaside
