#include "ipc_protocol.hpp"

#include <algorithm>
#include <fstream>
#include <gtest/gtest.h>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// Compares docs/ipc.md with the tables the socket itself uses, so that the page
// cannot fall behind.
namespace {

namespace ipc = seaside::ipc;
using seaside::IpcJson;
using Parameters = std::map<std::string, std::string>;

// What the page says under one "### `name`" heading. The text before the first
// one has an empty name.
struct Entry {
    std::string name;
    std::vector<std::string> examples;
    Parameters parameters;
};

// The name in "PREFIX`name`SUFFIX", if the line starts like that.
std::optional<std::string> quoted_name(std::string_view line, std::string_view prefix,
                                       std::string_view suffix) {
    if (!line.starts_with(prefix)) {
        return {};
    }
    line.remove_prefix(prefix.size());
    const auto end = line.find('`');
    if (end == std::string_view::npos || !line.substr(end + 1).starts_with(suffix)) {
        return {};
    }
    return std::string(line.substr(0, end));
}

std::vector<Entry> read_page() {
    std::ifstream file(SEASIDE_SOURCE_ROOT "/docs/ipc.md");
    std::vector<Entry> entries(1);
    bool in_code = false, in_example = false, in_parameters = false;
    for (std::string line; std::getline(file, line);) {
        if (line.starts_with("```")) {
            in_code = !in_code;
            in_example = in_code && line == "```json";
            if (in_example) {
                entries.back().examples.emplace_back();
            }
        } else if (in_example) {
            entries.back().examples.back() += line + '\n';
        } else if (in_code) {
            continue;
        } else if (const auto name = quoted_name(line, "### `", "")) {
            entries.push_back({.name = *name, .examples = {}, .parameters = {}});
        } else if (line.starts_with("## ") || line.starts_with("### ")) {
            entries.emplace_back();
        } else if (line == "| Parameter | Required | Value |") {
            in_parameters = true;
        } else if (!line.starts_with('|')) {
            in_parameters = false;
        } else if (in_parameters) {
            for (const std::string_view required : {"yes", "no"}) {
                if (const auto parameter =
                        quoted_name(line, "| `", " | " + std::string(required) + " |")) {
                    entries.back().parameters.emplace(*parameter, required);
                }
            }
        }
    }
    return entries;
}

class IpcDocsTest : public testing::Test {
  protected:
    void SetUp() override {
        RecordProperty("part", "6");
        RecordProperty("requirement", "spec-10");
        ASSERT_GT(page_.size(), 1) << "Could not read docs/ipc.md";
    }

    // Examples of one entry for which wanted() holds.
    static auto count_examples(const Entry &entry, const auto &wanted) {
        return std::ranges::count_if(entry.examples, [&](const std::string &text) {
            const auto example = IpcJson::parse(text, nullptr, false);
            return example.is_object() && wanted(example);
        });
    }

    const Entry *find(std::string_view name) const {
        const auto entry = std::ranges::find(page_, name, &Entry::name);
        return entry == page_.end() ? nullptr : &*entry;
    }

    const std::vector<Entry> page_ = read_page();
};

TEST_F(IpcDocsTest, EveryMethodAndEventHasOneEntry) {
    std::map<std::string, int, std::less<>> headings;
    for (const auto &entry : page_) {
        if (!entry.name.empty()) {
            ++headings[entry.name];
        }
    }
    for (const auto names : {ipc::method_names(), ipc::event_names()}) {
        for (const auto name : names) {
            const auto heading = headings.find(name);
            EXPECT_EQ(heading == headings.end() ? 0 : heading->second, 1)
                << "Entries for " << name << " in docs/ipc.md";
            if (heading != headings.end()) {
                headings.erase(heading);
            }
        }
    }
    for (const auto &[name, count] : headings) {
        ADD_FAILURE() << "docs/ipc.md describes " << name << ", which does not exist";
    }
}

TEST_F(IpcDocsTest, ParametersMatchTheMethods) {
    for (const auto name : ipc::method_names()) {
        const auto *entry = find(name);
        if (!entry) {
            continue;
        }
        Parameters expected;
        for (const auto &parameter : ipc::method_parameters(name)) {
            expected.emplace(parameter.name, parameter.required ? "yes" : "no");
        }
        EXPECT_EQ(entry->parameters, expected) << "Parameter table of " << name;
    }
    for (const auto name : ipc::event_names()) {
        if (const auto *entry = find(name)) {
            EXPECT_TRUE(entry->parameters.empty()) << name << " is an event";
        }
    }
}

TEST_F(IpcDocsTest, RequestExamplesAreAccepted) {
    for (const auto &entry : page_) {
        for (const auto &example : entry.examples) {
            const auto record = ipc::parse_record(example);
            EXPECT_TRUE(record.error.empty()) << record.error << " in " << example;
            if (record.object.is_object() && record.object.contains("method")) {
                const auto error = ipc::validate_request(record);
                EXPECT_FALSE(error) << error->message << " in " << example;
            }
        }
    }
}

TEST_F(IpcDocsTest, EveryMethodAndEventHasExamples) {
    for (const auto name : ipc::method_names()) {
        if (const auto *entry = find(name)) {
            EXPECT_GT(count_examples(*entry,
                                     [&](const IpcJson &example) {
                                         return example.value("method", "") == name;
                                     }),
                      0)
                << "Request example of " << name;
            EXPECT_GT(count_examples(*entry,
                                     [](const IpcJson &example) {
                                         return example.value("ok", false) &&
                                                example.contains("result");
                                     }),
                      0)
                << "Reply example of " << name;
        }
    }
    for (const auto name : ipc::event_names()) {
        if (const auto *entry = find(name)) {
            EXPECT_GT(count_examples(*entry,
                                     [&](const IpcJson &example) {
                                         return example.value("event", "") == name &&
                                                example.contains("data");
                                     }),
                      0)
                << "Example of " << name;
        }
    }
}

} // namespace
