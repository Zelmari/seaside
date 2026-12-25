#ifndef SEASIDE_IPC_PROTOCOL_HPP
#define SEASIDE_IPC_PROTOCOL_HPP

#include "config_edit.hpp"
#include "ipc.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <sys/un.h>
#include <vector>

namespace seaside::ipc {

inline constexpr std::size_t request_limit = 64 * 1024;
inline constexpr std::size_t record_limit = 1024 * 1024;
inline constexpr std::uint64_t id_limit = 9007199254740991;

struct ParsedRecord {
    IpcJson object;
    std::optional<std::uint64_t> id;
    std::string_view error;
};

struct ParameterInfo {
    std::string_view name;
    bool required;
};

// Everything a client can call or hear. docs/ipc.md describes each of them.
std::span<const std::string_view> method_names() noexcept;
std::span<const std::string_view> event_names() noexcept;
std::vector<ParameterInfo> method_parameters(std::string_view method);
// The query.version result. Clients use it to find out what they can rely on.
IpcJson version_info(std::string_view version, std::string_view revision);

ParsedRecord parse_record(std::string_view record);
std::optional<IpcError> validate_request(const ParsedRecord &record);
std::expected<SettingEdit, IpcError> decode_setting_edit(const IpcJson &params);
// The chosen events, one bit each in the order of event_names(). Without a
// list this is all of them.
std::expected<std::uint64_t, IpcError> decode_event_choice(const IpcJson &params);
// An empty result means serialization would exceed the record limit.
std::optional<std::string> serialize(const IpcJson &object);

std::expected<std::string, std::string> runtime_path(std::string_view display);
std::expected<sockaddr_un, std::string> address(std::string_view path);

} // namespace seaside::ipc
#endif
